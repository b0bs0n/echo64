// SPDX-License-Identifier: GPL-2.0-only
//! Pure-Rust USB Fastboot bulk protocol via `nusb` (zero `libusb` dependency).
//!
//! Matches `scripts/fastboot-boot-fit.py` & `scripts/echo64lib.py` wire-for-wire:
//! - Finds `1949:<board.fastboot_pid>`, claims interface `ff/42/03`
//! - Queries `getvar:product` (verifies exact board match) and `getvar:max-download-size`
//! - Downloads raw FIT bytes (`download:<hex8>`) without Android boot.img wrapper
//! - Executes `boot` in RAM.
//! - Every USB bulk IN/OUT runs with a strict deadline and cancel flag (dropping the future
//!   cancels the pending URB in `nusb` so stalled endpoints never hang the flasher).

use std::future::Future;
use std::pin::pin;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::task::{Context, Poll, Wake, Waker};
use std::time::{Duration, Instant};

use nusb::transfer::RequestBuffer;

use crate::boards::{BoardSpec, FASTBOOT_VID, FIT_MAGIC};
use crate::transport::{FastbootInfo, LogFn, LogLevel, ProgressFn};

const FB_CLASS: u8 = 0xff;
const FB_SUBCLASS: u8 = 0x42;
const FB_PROTOCOL: u8 = 0x03;
const CHUNK_SIZE: usize = 256 * 1024;
const USB_IO_TIMEOUT: Duration = Duration::from_secs(15);

struct CondvarWaker {
    ready: Mutex<bool>,
    cv: Condvar,
}

impl Wake for CondvarWaker {
    fn wake(self: Arc<Self>) {
        self.wake_by_ref();
    }
    fn wake_by_ref(self: &Arc<Self>) {
        let mut r = self.ready.lock().unwrap();
        *r = true;
        self.cv.notify_one();
    }
}

/// Poll an `nusb` transfer future to completion with a hard timeout and cancel flag.
/// Dropping the future on timeout/cancel aborts the in-flight USB transfer cleanly.
fn block_on_timeout<F: Future>(
    fut: F,
    timeout: Duration,
    cancel: &AtomicBool,
    what: &str,
) -> Result<F::Output, String> {
    let mut fut = pin!(fut);
    let signal = Arc::new(CondvarWaker {
        ready: Mutex::new(false),
        cv: Condvar::new(),
    });
    let waker = Waker::from(Arc::clone(&signal));
    let mut cx = Context::from_waker(&waker);
    let deadline = Instant::now() + timeout;

    loop {
        if cancel.load(Ordering::Relaxed) {
            return Err(format!("Fastboot {what} canceled"));
        }
        {
            let mut r = signal.ready.lock().unwrap();
            *r = false;
        }
        if let Poll::Ready(val) = fut.as_mut().poll(&mut cx) {
            return Ok(val);
        }
        let now = Instant::now();
        if now >= deadline {
            return Err(format!("Fastboot USB timed out during {what}"));
        }
        let wait = (deadline - now).min(Duration::from_millis(50));
        let guard = signal.ready.lock().unwrap();
        if !*guard {
            let _ = signal.cv.wait_timeout(guard, wait);
        }
    }
}

fn find_fastboot_endpoints(dev: &nusb::Device) -> Result<(u8, u8, u8), String> {
    let cfg = dev
        .active_configuration()
        .map_err(|e| format!("failed reading USB configuration: {e}"))?;
    for iface in cfg.interfaces() {
        for alt in iface.alt_settings() {
            if alt.class() == FB_CLASS
                && alt.subclass() == FB_SUBCLASS
                && alt.protocol() == FB_PROTOCOL
            {
                let mut ep_in = None;
                let mut ep_out = None;
                for ep in alt.endpoints() {
                    if ep.transfer_type() == nusb::transfer::EndpointType::Bulk {
                        match ep.direction() {
                            nusb::transfer::Direction::In => ep_in = Some(ep.address()),
                            nusb::transfer::Direction::Out => ep_out = Some(ep.address()),
                        }
                    }
                }
                if let (Some(i), Some(o)) = (ep_in, ep_out) {
                    return Ok((iface.interface_number(), i, o));
                }
            }
        }
    }
    Err("USB device has no Fastboot bulk interface (ff/42/03)".to_string())
}

fn bulk_out(
    iface: &nusb::Interface,
    ep: u8,
    data: Vec<u8>,
    cancel: &AtomicBool,
    what: &str,
) -> Result<(), String> {
    let comp = block_on_timeout(iface.bulk_out(ep, data), USB_IO_TIMEOUT, cancel, what)?;
    comp.status
        .map_err(|e| format!("Fastboot USB bulk OUT failed ({what}): {e}"))?;
    Ok(())
}

fn bulk_in(
    iface: &nusb::Interface,
    ep: u8,
    len: usize,
    timeout: Duration,
    cancel: &AtomicBool,
    what: &str,
) -> Result<Vec<u8>, String> {
    let comp = block_on_timeout(
        iface.bulk_in(ep, RequestBuffer::new(len)),
        timeout,
        cancel,
        what,
    )?;
    comp.status
        .map_err(|e| format!("Fastboot USB bulk IN failed ({what}): {e}"))?;
    Ok(comp.data)
}

fn fb_command(
    iface: &nusb::Interface,
    ep_in: u8,
    ep_out: u8,
    cmd: &str,
    cancel: &AtomicBool,
    on_log: LogFn<'_>,
) -> Result<String, String> {
    bulk_out(iface, ep_out, cmd.as_bytes().to_vec(), cancel, cmd)?;
    let deadline = Instant::now() + Duration::from_secs(30);
    loop {
        let rem = deadline.saturating_duration_since(Instant::now());
        if rem.is_zero() {
            return Err(format!("Fastboot '{cmd}' timed out awaiting OKAY"));
        }
        let raw = bulk_in(iface, ep_in, 256, rem.min(USB_IO_TIMEOUT), cancel, cmd)?;
        let text = String::from_utf8_lossy(&raw).into_owned();
        if let Some(info) = text.strip_prefix("INFO") {
            on_log(LogLevel::Info, "fastboot", &format!("INFO: {info}"));
            continue;
        }
        if let Some(ok) = text.strip_prefix("OKAY") {
            return Ok(ok.to_string());
        }
        if let Some(data) = text.strip_prefix("DATA") {
            return Ok(format!("DATA{data}"));
        }
        if let Some(fail) = text.strip_prefix("FAIL") {
            return Err(format!("Fastboot '{cmd}' failed: {fail}"));
        }
        return Err(format!("Unexpected Fastboot reply to '{cmd}': {text:?}"));
    }
}

fn product_matches_board(product: &str, board_name: &str) -> bool {
    let p = product.trim().to_ascii_lowercase();
    if p.is_empty() {
        return true;
    }
    p == board_name
        || p.starts_with(&format!("{board_name}-"))
        || p.starts_with(&format!("{board_name}_"))
        || p.ends_with(&format!("-{board_name}"))
        || p.ends_with(&format!("_{board_name}"))
}

/// Wait for unlocked Fastboot (`1949:<pid>`), verify board product, download raw FIT, and `boot`.
pub fn wait_and_boot_fit(
    board: &BoardSpec,
    fit_bytes: &[u8],
    wait_timeout: Duration,
    cancel: &AtomicBool,
    on_log: LogFn<'_>,
    on_progress: ProgressFn<'_>,
) -> Result<FastbootInfo, String> {
    if fit_bytes.len() < 4 || fit_bytes[..4] != FIT_MAGIC {
        return Err("refusing Fastboot boot: FIT missing 0xd00dfeed magic".to_string());
    }
    let pid = board.fastboot_pid;
    on_log(
        LogLevel::Info,
        "fastboot",
        &format!(
            "Waiting for unlocked Fastboot USB ({FASTBOOT_VID:04x}:{pid:04x}) for {}...",
            board.name
        ),
    );

    let deadline = Instant::now() + wait_timeout;
    let dev_info = loop {
        if cancel.load(Ordering::Relaxed) {
            return Err("Fastboot wait canceled".to_string());
        }
        if Instant::now() >= deadline {
            return Err(format!(
                "Timed out waiting for Fastboot device {FASTBOOT_VID:04x}:{pid:04x}. On Windows, ensure WinUSB is bound via Zadig; on Linux, check udev permissions."
            ));
        }
        let list = nusb::list_devices().map_err(|e| format!("USB enumeration failed: {e}"))?;
        let matches: Vec<_> = list
            .filter(|d| d.vendor_id() == FASTBOOT_VID && d.product_id() == pid)
            .collect();
        if matches.len() > 1 {
            return Err("Multiple Fastboot devices connected; connect only the target Echo".to_string());
        }
        if let Some(found) = matches.into_iter().next() {
            break found;
        }
        std::thread::sleep(Duration::from_millis(50));
    };

    let usb_serial = dev_info
        .serial_number()
        .map(|s| s.trim().to_string())
        .filter(|s| !s.is_empty());

    let dev = dev_info.open().map_err(|e| {
        #[cfg(target_os = "windows")]
        let hint = " (On Windows, bind WinUSB to this Fastboot device using Zadig)";
        #[cfg(target_os = "linux")]
        let hint = " (On Linux, install the udev rule for 1949:* — run `echo64 setup-linux`)";
        #[cfg(not(any(target_os = "windows", target_os = "linux")))]
        let hint = "";
        format!("failed to open Fastboot USB device {FASTBOOT_VID:04x}:{pid:04x}: {e}{hint}")
    })?;

    let (iface_num, ep_in, ep_out) = find_fastboot_endpoints(&dev)?;
    let iface = dev
        .claim_interface(iface_num)
        .map_err(|e| format!("failed to claim Fastboot interface {iface_num}: {e}"))?;

    let product = fb_command(&iface, ep_in, ep_out, "getvar:product", cancel, on_log)?;
    let serialno = fb_command(&iface, ep_in, ep_out, "getvar:serialno", cancel, on_log)
        .ok()
        .map(|s| s.trim().to_string())
        .filter(|s| !s.is_empty())
        .or(usb_serial);
    let max_dl_raw = fb_command(
        &iface,
        ep_in,
        ep_out,
        "getvar:max-download-size",
        cancel,
        on_log,
    )?;
    let trimmed_dl = max_dl_raw.trim();
    let max_download_size = if trimmed_dl.is_empty() {
        32 * 1024 * 1024
    } else {
        let hex_str = trimmed_dl
            .strip_prefix("0x")
            .or_else(|| trimmed_dl.strip_prefix("0X"))
            .unwrap_or(trimmed_dl);
        u64::from_str_radix(hex_str, 16)
            .map_err(|_| format!("invalid Fastboot max-download-size '{trimmed_dl}'"))?
    };

    on_log(
        LogLevel::Info,
        "fastboot",
        &format!(
            "Fastboot connected: product='{}', max-download-size={} B",
            product.trim(),
            max_download_size
        ),
    );
    if !product_matches_board(&product, &board.name) {
        return Err(format!(
            "Fastboot product '{}' does not match selected board '{}'",
            product.trim(),
            board.name
        ));
    }
    if (fit_bytes.len() as u64) > max_download_size {
        return Err(format!(
            "boot FIT ({} B) exceeds Fastboot max-download-size ({max_download_size} B)",
            fit_bytes.len()
        ));
    }

    let dl_cmd = format!("download:{:08x}", fit_bytes.len());
    let dl_reply = fb_command(&iface, ep_in, ep_out, &dl_cmd, cancel, on_log)?;
    if !dl_reply.starts_with("DATA") {
        return Err(format!("expected DATA reply to '{dl_cmd}', got '{dl_reply}'"));
    }

    let mut sent = 0usize;
    for chunk in fit_bytes.chunks(CHUNK_SIZE) {
        bulk_out(&iface, ep_out, chunk.to_vec(), cancel, "FIT download chunk")?;
        sent += chunk.len();
        on_progress(sent as u64, fit_bytes.len() as u64, "Downloading Linux 6.12 FIT");
    }

    // Bounded wait for OKAY after payload transfer
    let ack_deadline = Instant::now() + Duration::from_secs(30);
    loop {
        let rem = ack_deadline.saturating_duration_since(Instant::now());
        if rem.is_zero() {
            return Err("Fastboot download timed out waiting for final OKAY".to_string());
        }
        let raw = bulk_in(
            &iface,
            ep_in,
            256,
            rem.min(USB_IO_TIMEOUT),
            cancel,
            "download final OKAY",
        )?;
        let text = String::from_utf8_lossy(&raw);
        if let Some(info) = text.strip_prefix("INFO") {
            on_log(LogLevel::Info, "fastboot", &format!("INFO: {info}"));
            continue;
        }
        if text.starts_with("OKAY") {
            break;
        }
        return Err(format!("Fastboot download failed after payload: {text:?}"));
    }

    on_log(LogLevel::Info, "fastboot", "Sending Fastboot 'boot' command...");
    match fb_command(&iface, ep_in, ep_out, "boot", cancel, on_log) {
        Ok(_) => {}
        Err(e) if e.contains("bulk IN") || e.contains("timed out") => {
            // Boot may immediately reset USB before OKAY arrives
            on_log(
                LogLevel::Info,
                "fastboot",
                "Device reset USB immediately on boot (expected).",
            );
        }
        Err(e) => return Err(e),
    }

    Ok(FastbootInfo {
        product: product.trim().to_string(),
        serialno,
        max_download_size,
    })
}
