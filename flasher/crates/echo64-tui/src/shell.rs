// SPDX-License-Identifier: GPL-2.0-only
//! Interactive RAM rescue shell bridge (raw USB CDC-ACM passthrough via `crossterm`)
//! and cross-platform console clipboard copy helper.

use std::io::{self, Write};
use std::process::{Command, Stdio};
use std::time::Duration;

use crossterm::event::{self, Event, KeyCode, KeyEvent, KeyEventKind, KeyModifiers};
use echo64_core::runner::ConnectedDevice;

/// Returns true when the user pressed `Ctrl-]` (standard telnet/screen escape) to exit the shell.
pub fn is_shell_escape(key: KeyEvent) -> bool {
    key.modifiers.contains(KeyModifiers::CONTROL) && matches!(key.code, KeyCode::Char(']'))
}

/// Translate a `crossterm` key event into raw bytes for the Echo's `/dev/ttyGS0` shell.
pub fn key_event_to_serial_bytes(key: KeyEvent) -> Option<Vec<u8>> {
    if key.modifiers.contains(KeyModifiers::CONTROL) {
        if let KeyCode::Char(c) = key.code {
            let lower = c.to_ascii_lowercase();
            if lower.is_ascii_lowercase() {
                return Some(vec![(lower as u8) - b'a' + 1]);
            }
            match c {
                ' ' | '@' => return Some(vec![0x00]),
                '[' => return Some(vec![0x1b]),
                '\\' => return Some(vec![0x1c]),
                '^' => return Some(vec![0x1e]),
                '_' => return Some(vec![0x1f]),
                _ => {}
            }
        }
    }
    match key.code {
        KeyCode::Enter => Some(vec![b'\r']),
        KeyCode::Backspace => Some(vec![0x7f]),
        KeyCode::Tab => Some(vec![b'\t']),
        KeyCode::BackTab => Some(b"\x1b[Z".to_vec()),
        KeyCode::Esc => Some(vec![0x1b]),
        KeyCode::Up => Some(b"\x1b[A".to_vec()),
        KeyCode::Down => Some(b"\x1b[B".to_vec()),
        KeyCode::Right => Some(b"\x1b[C".to_vec()),
        KeyCode::Left => Some(b"\x1b[D".to_vec()),
        KeyCode::Home => Some(b"\x1b[H".to_vec()),
        KeyCode::End => Some(b"\x1b[F".to_vec()),
        KeyCode::Delete => Some(b"\x1b[3~".to_vec()),
        KeyCode::PageUp => Some(b"\x1b[5~".to_vec()),
        KeyCode::PageDown => Some(b"\x1b[6~".to_vec()),
        KeyCode::Char(c) => {
            let mut buf = [0u8; 4];
            let s = c.encode_utf8(&mut buf);
            Some(s.as_bytes().to_vec())
        }
        _ => None,
    }
}

/// Run an interactive shell session bridged directly to the Echo's `/dev/ttyGS0` console.
/// Expects raw mode to be active and mouse capture disabled so normal terminal text selection works.
pub fn run_interactive_rescue_shell(conn: &mut ConnectedDevice) -> Result<(), String> {
    let mut stdout = io::stdout();
    let ser_tag = conn.serial.as_deref().unwrap_or("unknown");
    let _ = write!(
        stdout,
        "\r\n\
         === echo64 RAM Rescue Shell ({}, serial={ser_tag}) ===\r\n\
         Bare Linux 6.12 initramfs in RAM — zero flash writes.\r\n\
         Useful commands:\r\n\
           ls -l /dev/ubi0_*   |   cat /proc/mtd   |   dmesg | tail -n 40\r\n\
           mkdir -p /mnt/data && mount -t ubifs ubi0:userdata /mnt/data\r\n\
         Mouse selection is active (drag & copy normally). Press Ctrl-] to return.\r\n\
         -------------------------------------------------------------------------\r\n",
        conn.session.label()
    );
    let _ = stdout.flush();

    let mut poll_input = |timeout: Duration| -> Result<Option<Vec<u8>>, ()> {
        match event::poll(timeout) {
            Ok(true) => match event::read() {
                Ok(Event::Key(key)) if key.kind == KeyEventKind::Press => {
                    if is_shell_escape(key) {
                        Err(())
                    } else {
                        Ok(key_event_to_serial_bytes(key))
                    }
                }
                _ => Ok(None),
            },
            _ => Ok(None),
        }
    };

    let res = conn.session.run_interactive_shell(&mut poll_input, &mut stdout);
    let _ = write!(stdout, "\r\n[Detached from RAM rescue shell]\r\n");
    let _ = stdout.flush();
    res
}

fn pipe_to_cmd(program: &str, args: &[&str], text: &str) -> bool {
    let Ok(mut child) = Command::new(program)
        .args(args)
        .stdin(Stdio::piped())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()
    else {
        return false;
    };
    if let Some(mut stdin) = child.stdin.take() {
        if stdin.write_all(text.as_bytes()).is_err() {
            let _ = child.wait();
            return false;
        }
    }
    child.wait().map(|s| s.success()).unwrap_or(false)
}

fn encode_base64(input: &[u8]) -> String {
    const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(input.len().div_ceil(3) * 4);
    for chunk in input.chunks(3) {
        let b0 = chunk[0] as u32;
        let b1 = *chunk.get(1).unwrap_or(&0) as u32;
        let b2 = *chunk.get(2).unwrap_or(&0) as u32;
        let n = (b0 << 16) | (b1 << 8) | b2;
        out.push(TABLE[((n >> 18) & 0x3f) as usize] as char);
        out.push(TABLE[((n >> 12) & 0x3f) as usize] as char);
        out.push(if chunk.len() > 1 { TABLE[((n >> 6) & 0x3f) as usize] as char } else { '=' });
        out.push(if chunk.len() > 2 { TABLE[(n & 0x3f) as usize] as char } else { '=' });
    }
    out
}

/// Copy `text` to the system clipboard (macOS `pbcopy`, Linux `wl-copy`/`xclip`/`xsel`,
/// Windows `clip`, or terminal OSC 52 fallback).
pub fn copy_to_clipboard(text: &str) -> Result<&'static str, String> {
    #[cfg(target_os = "macos")]
    if pipe_to_cmd("pbcopy", &[], text) {
        return Ok("pbcopy");
    }

    #[cfg(target_os = "linux")]
    {
        if pipe_to_cmd("wl-copy", &[], text) {
            return Ok("wl-copy");
        }
        if pipe_to_cmd("xclip", &["-selection", "clipboard"], text) {
            return Ok("xclip");
        }
        if pipe_to_cmd("xsel", &["--clipboard", "--input"], text) {
            return Ok("xsel");
        }
    }

    #[cfg(target_os = "windows")]
    if pipe_to_cmd("clip", &[], text) {
        return Ok("clip");
    }

    // Fallback: OSC 52 clipboard escape sequence (supported by Ghostty, iTerm2, Kitty, Alacritty, WezTerm, Windows Terminal)
    let b64 = encode_base64(text.as_bytes());
    let mut stdout = io::stdout();
    write!(stdout, "\x1b]52;c;{b64}\x07").map_err(|e| format!("clipboard OSC 52 write failed: {e}"))?;
    let _ = stdout.flush();
    Ok("OSC 52")
}

#[cfg(test)]
mod tests {
    use super::*;

    fn kp(code: KeyCode, modifiers: KeyModifiers) -> KeyEvent {
        KeyEvent {
            code,
            modifiers,
            kind: KeyEventKind::Press,
            state: crossterm::event::KeyEventState::NONE,
        }
    }

    #[test]
    fn serial_key_translation_and_escape_detection() {
        assert!(is_shell_escape(kp(KeyCode::Char(']'), KeyModifiers::CONTROL)));
        assert!(!is_shell_escape(kp(KeyCode::Char('c'), KeyModifiers::CONTROL)));
        assert_eq!(key_event_to_serial_bytes(kp(KeyCode::Char('c'), KeyModifiers::CONTROL)), Some(vec![0x03]));
        assert_eq!(key_event_to_serial_bytes(kp(KeyCode::Char('d'), KeyModifiers::CONTROL)), Some(vec![0x04]));
        assert_eq!(key_event_to_serial_bytes(kp(KeyCode::Enter, KeyModifiers::NONE)), Some(vec![b'\r']));
        assert_eq!(key_event_to_serial_bytes(kp(KeyCode::Up, KeyModifiers::NONE)), Some(b"\x1b[A".to_vec()));
        assert_eq!(encode_base64(b"echo64"), "ZWNobzY0");
    }
}
