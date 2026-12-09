// SPDX-License-Identifier: GPL-2.0-only
//! Hardware transports: native BL2 (serialport), Fastboot (nusb), Linux USB Gadget (serialport),
//! plus a lean deterministic mock transport for unit and integration tests.

pub mod bl2;
pub mod fastboot;
pub mod gadget;
pub mod mock;

use std::io::Write;
use std::path::Path;
use std::sync::atomic::AtomicBool;
use std::time::Duration;

use serialport::{DataBits, FlowControl, Parity, SerialPort, SerialPortType, StopBits};

use crate::boards::BoardSpec;

pub(crate) fn find_usb_serial_ports(ids: &[(u16, u16)]) -> Vec<String> {
    let Ok(ports) = serialport::available_ports() else {
        return Vec::new();
    };
    ports
        .into_iter()
        .filter_map(|p| match p.port_type {
            SerialPortType::UsbPort(info)
                if ids.iter().any(|&(v, pid)| info.vid == v && info.pid == pid) =>
            {
                #[cfg(target_os = "macos")]
                if !p.port_name.starts_with("/dev/cu.") {
                    return None;
                }
                Some(p.port_name)
            }
            _ => None,
        })
        .collect()
}

pub(crate) fn open_serial_port(name: &str, baud: u32) -> serialport::Result<Box<dyn SerialPort>> {
    serialport::new(name, baud)
        .data_bits(DataBits::Eight)
        .parity(Parity::None)
        .stop_bits(StopBits::One)
        .flow_control(FlowControl::None)
        .timeout(Duration::from_millis(100))
        .open()
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LogLevel {
    Info,
    Warn,
    Error,
}

pub type LogFn<'a> = &'a mut dyn FnMut(LogLevel, &str, &str);
pub type ProgressFn<'a> = &'a mut dyn FnMut(u64, u64, &str);

#[derive(Debug, Clone)]
pub struct FastbootInfo {
    pub product: String,
    pub serialno: Option<String>,
    pub max_download_size: u64,
}

#[derive(Debug, Clone)]
pub struct ExecResult {
    pub rc: i32,
    pub stdout: String,
}

#[derive(Debug, Clone)]
pub struct DetachedWriteResult {
    pub rc: Option<i32>,
    pub timed_out: bool,
    pub done_path: String,
    pub log_path: String,
}

pub trait GadgetSession: Send {
    fn label(&self) -> &str;
    fn exec(&mut self, cmd: &str, timeout: Duration) -> Result<ExecResult, String>;

    fn checked(&mut self, cmd: &str, desc: &str, timeout: Duration) -> Result<String, String> {
        let res = self.exec(cmd, timeout)?;
        if res.rc != 0 {
            return Err(format!(
                "{desc} failed (rc={}): {}",
                res.rc,
                res.stdout.trim()
            ));
        }
        Ok(res.stdout)
    }

    fn push_bytes(
        &mut self,
        remote_path: &str,
        data: &[u8],
        expected_sha256: &str,
        cancel: &AtomicBool,
        on_progress: ProgressFn<'_>,
    ) -> Result<String, String>;

    fn pull_volume(
        &mut self,
        dev: &str,
        size: u64,
        sink: &mut dyn Write,
        cancel: &AtomicBool,
        on_progress: ProgressFn<'_>,
    ) -> Result<(String, u64), String>;

    fn update_volume_detached(
        &mut self,
        dev: &str,
        stage_path: &str,
        timeout: Duration,
        cancel: &AtomicBool,
    ) -> Result<DetachedWriteResult, String>;

    fn poll_detached_write(
        &mut self,
        done_path: &str,
        log_path: &str,
        timeout: Duration,
        cancel: &AtomicBool,
    ) -> Result<DetachedWriteResult, String>;

    fn cleanup_detached_write(&mut self, done_path: &str, log_path: &str) -> Result<(), String>;

    /// Bridge interactive terminal I/O directly to the Echo's USB console (`/dev/ttyGS0`).
    /// `poll_input` returns `Ok(Some(bytes))` to transmit, `Ok(None)` when idle, or `Err(())` to exit.
    fn run_interactive_shell(
        &mut self,
        poll_input: &mut dyn FnMut(Duration) -> Result<Option<Vec<u8>>, ()>,
        output: &mut dyn Write,
    ) -> Result<(), String>;
}

pub trait DeviceTransport: Send {
    fn bl2_upload(
        &mut self,
        board: &BoardSpec,
        ram_uboot: &[u8],
        wait_timeout: Duration,
        cancel: &AtomicBool,
        on_log: LogFn<'_>,
        on_progress: ProgressFn<'_>,
    ) -> Result<(), String>;

    fn fastboot_boot_fit(
        &mut self,
        board: &BoardSpec,
        fit_bytes: &[u8],
        wait_timeout: Duration,
        cancel: &AtomicBool,
        on_log: LogFn<'_>,
        on_progress: ProgressFn<'_>,
    ) -> Result<FastbootInfo, String>;

    fn connect_gadget(
        &mut self,
        board: &BoardSpec,
        wait_timeout: Duration,
        explicit_port: Option<&Path>,
        cancel: &AtomicBool,
        on_log: LogFn<'_>,
    ) -> Result<Box<dyn GadgetSession>, String>;
}

/// Real hardware USB/Serial transport (macOS, Linux, Windows).
#[derive(Debug, Default)]
pub struct NativeTransport;

impl DeviceTransport for NativeTransport {
    fn bl2_upload(
        &mut self,
        board: &BoardSpec,
        ram_uboot: &[u8],
        wait_timeout: Duration,
        cancel: &AtomicBool,
        on_log: LogFn<'_>,
        on_progress: ProgressFn<'_>,
    ) -> Result<(), String> {
        bl2::listen_and_upload(board, ram_uboot, wait_timeout, cancel, on_log, on_progress)
    }

    fn fastboot_boot_fit(
        &mut self,
        board: &BoardSpec,
        fit_bytes: &[u8],
        wait_timeout: Duration,
        cancel: &AtomicBool,
        on_log: LogFn<'_>,
        on_progress: ProgressFn<'_>,
    ) -> Result<FastbootInfo, String> {
        fastboot::wait_and_boot_fit(board, fit_bytes, wait_timeout, cancel, on_log, on_progress)
    }

    fn connect_gadget(
        &mut self,
        _board: &BoardSpec,
        wait_timeout: Duration,
        explicit_port: Option<&Path>,
        cancel: &AtomicBool,
        on_log: LogFn<'_>,
    ) -> Result<Box<dyn GadgetSession>, String> {
        let sess = gadget::wait_and_connect(wait_timeout, explicit_port, cancel, on_log)?;
        Ok(Box::new(sess))
    }
}
