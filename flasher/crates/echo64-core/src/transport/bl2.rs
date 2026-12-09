// SPDX-License-Identifier: GPL-2.0-only
//! Native MT8519 BL2 USB RAM-upload protocol (`0e8d:2000`, 921600 8N1).
//!
//! Uses `serialport` (`default-features = false`, zero `libudev`) with a 5 ms polling loop
//! to reliably catch the ~500 ms BL2 window on macOS/Linux/Windows.
//!
//! Implements Opus P0-3 + real-hardware `cannoli` finding:
//! - Sets `DTR=false, RTS=true`
//! - Drains any stale RX bytes BEFORE sending `0xA0`
//! - Skips in-flight `0x01` BL2 heartbeat bytes (emitted every 200 ms) while awaiting `0x5F`.

use std::io::ErrorKind;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant};

use serialport::SerialPort;

use crate::boards::{BoardSpec, BL2_USB_ID, FIT_MAGIC};
use crate::transport::{find_usb_serial_ports, open_serial_port, LogFn, LogLevel, ProgressFn};

pub const BL2_MAX_IMAGE: usize = 2 * 1024 * 1024;
pub const BL2_LOAD_ADDR: u32 = 0x0020_0000;
pub const BL2_BLOCK_SIZE: usize = 8192;

/// 16-bit XOR checksum of little-endian 16-bit words (odd trailing byte zero-padded), BE16 output.
#[allow(clippy::chunks_exact_to_as_chunks)]
pub fn bl2_checksum16(data: &[u8]) -> [u8; 2] {
    let mut acc = 0u16;
    let mut chunks = data.chunks_exact(2);
    for c in &mut chunks {
        acc ^= u16::from_le_bytes([c[0], c[1]]);
    }
    if let Some(&b) = chunks.remainder().first() {
        acc ^= b as u16;
    }
    acc.to_be_bytes()
}

fn read_exact_timeout(
    port: &mut dyn SerialPort,
    len: usize,
    timeout: Duration,
    cancel: &AtomicBool,
    what: &str,
) -> Result<Vec<u8>, String> {
    let deadline = Instant::now() + timeout;
    let mut out = Vec::with_capacity(len);
    let mut buf = [0u8; 64];
    while out.len() < len {
        if cancel.load(Ordering::Relaxed) {
            return Err("BL2 upload canceled".to_string());
        }
        if Instant::now() >= deadline {
            return Err(format!("BL2 timed out waiting for {what}"));
        }
        let need = (len - out.len()).min(buf.len());
        match port.read(&mut buf[..need]) {
            Ok(0) => {}
            Ok(n) => out.extend_from_slice(&buf[..n]),
            Err(e) if e.kind() == ErrorKind::TimedOut || e.kind() == ErrorKind::WouldBlock => {}
            Err(e) => return Err(format!("BL2 read error during {what}: {e}")),
        }
    }
    Ok(out)
}

fn expect_bytes(
    port: &mut dyn SerialPort,
    wanted: &[u8],
    timeout: Duration,
    cancel: &AtomicBool,
    what: &str,
) -> Result<(), String> {
    let got = read_exact_timeout(port, wanted.len(), timeout, cancel, what)?;
    if got != wanted {
        return Err(format!(
            "BL2 response mismatch during {what}: got 0x{}, expected 0x{}; no further command sent",
            hex::encode(&got),
            hex::encode(wanted)
        ));
    }
    Ok(())
}

fn echo_bytes(
    port: &mut dyn SerialPort,
    value: &[u8],
    timeout: Duration,
    cancel: &AtomicBool,
    what: &str,
) -> Result<(), String> {
    port.write_all(value)
        .map_err(|e| format!("BL2 write failed during {what}: {e}"))?;
    let _ = port.flush();
    expect_bytes(port, value, timeout, cancel, what)
}

/// Drain any stale RX bytes currently buffered on the port (non-blocking / short-timeout loop).
fn drain_rx(port: &mut dyn SerialPort) {
    let prev = port.timeout();
    let _ = port.set_timeout(Duration::from_millis(5));
    let mut scratch = [0u8; 64];
    for _ in 0..8 {
        match port.read(&mut scratch) {
            Ok(0) => break,
            Ok(_) => continue,
            Err(_) => break,
        }
    }
    let _ = port.set_timeout(prev);
}

/// Perform the BL2 handshake (`A0/0A/50/05`), `0xD7` RAM upload, XOR-16 verify, and `0xD5` jump
/// on an already-opened serial stream.
pub fn upload_on_port(
    port: &mut dyn SerialPort,
    port_label: &str,
    image: &[u8],
    cancel: &AtomicBool,
    on_log: LogFn<'_>,
    on_progress: ProgressFn<'_>,
) -> Result<(), String> {
    if image.is_empty() || image.len() > BL2_MAX_IMAGE {
        return Err(format!(
            "invalid BL2 FIT size {} B (must be 1..{BL2_MAX_IMAGE})",
            image.len()
        ));
    }
    if image.len() < 4 || image[..4] != FIT_MAGIC {
        return Err("refusing BL2 upload: image lacks FIT magic 0xd00dfeed".to_string());
    }

    let io_timeout = Duration::from_secs(10);
    on_log(
        LogLevel::Info,
        "bl2",
        &format!("Opened {port_label}; setting DTR=0, RTS=1 and draining RX..."),
    );
    let _ = port.write_data_terminal_ready(false);
    let _ = port.write_request_to_send(true);
    drain_rx(port);

    // 1. Handshake byte 0xA0 -> 0x5F (skipping any in-flight 0x01 heartbeat bytes!)
    on_log(LogLevel::Info, "bl2", "Sending MT8519 BL2 handshake (A0/0A/50/05)...");
    port.write_all(&[0xa0])
        .map_err(|e| format!("BL2 write 0xA0 failed: {e}"))?;
    let _ = port.flush();
    let a0_deadline = Instant::now() + Duration::from_secs(3);
    loop {
        if cancel.load(Ordering::Relaxed) {
            return Err("BL2 upload canceled".to_string());
        }
        if Instant::now() >= a0_deadline {
            return Err("BL2 timed out waiting for 0x5F handshake reply".to_string());
        }
        let b = read_exact_timeout(port, 1, Duration::from_millis(500), cancel, "handshake 0xA0")?[0];
        if b == 0x5f {
            break;
        }
        if b == 0x01 {
            // In-flight BL2 200 ms heartbeat byte; keep reading until 0x5F arrives.
            continue;
        }
        return Err(format!(
            "BL2 response mismatch during handshake 0xA0: got 0x{b:02x}, expected 0x5f"
        ));
    }

    for &byte in &[0x0au8, 0x50, 0x05] {
        port.write_all(&[byte])
            .map_err(|e| format!("BL2 write 0x{byte:02x} failed: {e}"))?;
        let _ = port.flush();
        expect_bytes(
            port,
            &[byte ^ 0xff],
            io_timeout,
            cancel,
            &format!("handshake 0x{byte:02x}"),
        )?;
    }

    // 2. 0xD7 RAM upload header
    on_log(
        LogLevel::Info,
        "bl2",
        &format!(
            "Handshake OK! Uploading {} B to RAM @ 0x{BL2_LOAD_ADDR:08x}...",
            image.len()
        ),
    );
    echo_bytes(port, &[0xd7], io_timeout, cancel, "cmd 0xD7")?;
    for word in [BL2_LOAD_ADDR, image.len() as u32, 0u32] {
        echo_bytes(
            port,
            &word.to_be_bytes(),
            io_timeout,
            cancel,
            &format!("0xD7 param 0x{word:x}"),
        )?;
    }
    expect_bytes(port, &[0x00, 0x00], io_timeout, cancel, "0xD7 header ack")?;

    // 3. Stream payload in 8 KiB blocks
    let mut sent = 0usize;
    for chunk in image.chunks(BL2_BLOCK_SIZE) {
        if cancel.load(Ordering::Relaxed) {
            return Err("BL2 upload canceled".to_string());
        }
        port.write_all(chunk)
            .map_err(|e| format!("BL2 payload write failed at {sent} B: {e}"))?;
        sent += chunk.len();
        on_progress(sent as u64, image.len() as u64, "Uploading RAM U-Boot (BL2)");
    }
    let _ = port.flush();

    let csum = bl2_checksum16(image);
    on_log(
        LogLevel::Info,
        "bl2",
        &format!(
            "Streamed {sent} B; verifying XOR-16 checksum (0x{})...",
            hex::encode(csum)
        ),
    );
    expect_bytes(port, &csum, io_timeout, cancel, "XOR-16 checksum")?;
    expect_bytes(port, &[0x00, 0x00], io_timeout, cancel, "0xD7 finish ack")?;

    // 4. 0xD5 jump to RAM U-Boot
    on_log(LogLevel::Info, "bl2", "Checksum OK. Jumping to RAM U-Boot (0xD5)...");
    echo_bytes(port, &[0xd5], io_timeout, cancel, "cmd 0xD5")?;
    echo_bytes(
        port,
        &[0xff, 0xff, 0xff, 0xff],
        io_timeout,
        cancel,
        "0xD5 target",
    )?;
    // BL2 jumps immediately; port disconnect right before/after final 0x0000 is expected.
    match expect_bytes(port, &[0x00, 0x00], Duration::from_secs(2), cancel, "0xD5 jump ack") {
        Ok(()) => {}
        Err(e) if e.contains("read error") || e.contains("timed out") => {
            on_log(
                LogLevel::Info,
                "bl2",
                "BL2 USB port detached immediately after 0xD5 jump (expected).",
            );
        }
        Err(e) => return Err(e),
    }

    on_log(
        LogLevel::Info,
        "bl2",
        "RAM fastboot U-Boot is now running (zero flash written).",
    );
    Ok(())
}

/// Poll at 5 ms intervals for `0e8d:2000` (`MT65xx Preloader`) and immediately upload `ram_uboot`.
pub fn listen_and_upload(
    _board: &BoardSpec,
    ram_uboot: &[u8],
    wait_timeout: Duration,
    cancel: &AtomicBool,
    on_log: LogFn<'_>,
    on_progress: ProgressFn<'_>,
) -> Result<(), String> {
    on_log(
        LogLevel::Info,
        "bl2",
        "Listening for MT8519 BL2 (0e8d:2000) — power-cycle your Echo now...",
    );
    let deadline = Instant::now() + wait_timeout;
    let (mut port, label) = loop {
        if cancel.load(Ordering::Relaxed) {
            return Err("BL2 listen canceled".to_string());
        }
        if Instant::now() >= deadline {
            return Err(
                "No MT8519 BL2 port (0e8d:2000) appeared. Unplug power for 5 seconds, connect USB, and plug power back in."
                    .to_string(),
            );
        }
        let ports = find_usb_serial_ports(&[BL2_USB_ID]);
        if ports.len() > 1 {
            return Err("Multiple MT8519 BL2 ports detected; connect only the target Echo".to_string());
        }
        if let Some(name) = ports.into_iter().next() {
            if let Ok(p) = open_serial_port(&name, 921_600) {
                break (p, name);
            }
        }
        std::thread::sleep(Duration::from_millis(5));
    };

    upload_on_port(port.as_mut(), &label, ram_uboot, cancel, on_log, on_progress)
}
