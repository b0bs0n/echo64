// SPDX-License-Identifier: GPL-2.0-only
//! Wi-Fi (`wpa_supplicant.conf`), SSH (`authorized_keys` + Ed25519 keygen), and secret redaction.

use std::collections::HashSet;
use std::fs;
use std::path::Path;

use base64::Engine as _;
use rand::rngs::OsRng;
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use ssh_key::{Algorithm, LineEnding, PrivateKey};

use crate::boards::BoardName;
use crate::ubi::sh_quote;

/// How Wi-Fi credentials are provided during installation.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "snake_case")]
pub enum WifiSeedMode {
    /// Reuse saved Wi-Fi from a previous TECHO5, echo64, or stock OS installation on `/data`.
    ReuseExisting,
    /// Write a newly configured SSID / passphrase / country onto `/data`.
    #[default]
    ConfigureNew,
}

impl WifiSeedMode {
    pub fn as_str(self) -> &'static str {
        match self {
            WifiSeedMode::ReuseExisting => "reuse_existing",
            WifiSeedMode::ConfigureNew => "configure_new",
        }
    }
}

/// How SSH authorized keys are provided during installation.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "snake_case")]
pub enum SshSeedMode {
    /// Reuse existing `authorized_keys` from a previous TECHO5 or echo64 installation on `/data`.
    ReuseExisting,
    /// Write a newly generated or imported local public key onto `/data`.
    #[default]
    ConfigureNew,
}

impl SshSeedMode {
    pub fn as_str(self) -> &'static str {
        match self {
            SshSeedMode::ReuseExisting => "reuse_existing",
            SshSeedMode::ConfigureNew => "configure_new",
        }
    }
}

/// Detected source of saved Wi-Fi credentials on `ubi0:userdata`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WifiSourceKind {
    /// `/data/techo5-linux/wpa_supplicant.conf` (previous TECHO5 or echo64).
    Techo5WpaSupplicant,
    /// `/data/techo5-linux/wifi.conf` (previous TECHO5 `wifi-set`).
    Techo5WifiConf,
    /// `/data/wpa_supplicant.conf` (legacy echo64 flasher path).
    LegacyEcho64Wpa,
    /// `/data/misc/{apexdata/com.android.wifi,wifi}/WifiConfigStore.xml` (stock OS).
    StockWifiConfigStoreXml,
    /// `/data/misc/wifi/wpa_supplicant.conf` (stock OS).
    StockWpaSupplicant,
}

impl WifiSourceKind {
    pub fn label(self) -> &'static str {
        match self {
            WifiSourceKind::Techo5WpaSupplicant => "previous TECHO5 / echo64",
            WifiSourceKind::Techo5WifiConf => "previous TECHO5 (wifi.conf)",
            WifiSourceKind::LegacyEcho64Wpa => "previous echo64",
            WifiSourceKind::StockWifiConfigStoreXml => "stock OS (WifiConfigStore.xml)",
            WifiSourceKind::StockWpaSupplicant => "stock OS (wpa_supplicant.conf)",
        }
    }

    fn from_tag(tag: &str) -> Option<Self> {
        match tag {
            "techo5_wpa" => Some(Self::Techo5WpaSupplicant),
            "techo5_wifi_conf" => Some(Self::Techo5WifiConf),
            "legacy_echo64_wpa" => Some(Self::LegacyEcho64Wpa),
            "stock_xml" => Some(Self::StockWifiConfigStoreXml),
            "stock_wpa" => Some(Self::StockWpaSupplicant),
            _ => None,
        }
    }
}

/// Detected source of existing SSH `authorized_keys` on `ubi0:userdata`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SshSourceKind {
    /// `/data/cannoli64/authorized_keys` (early echo64 / cannoli64).
    Echo64Legacy,
    /// `/data/techo5-linux/authorized_keys` (previous echo64 or TECHO5).
    Techo5Linux,
    /// `/data/misc/echolocal/ssh/authorized_keys` (previous TECHO5 daemon state).
    Techo5Echolocal,
    /// `/data/ssh/authorized_keys` (legacy echo64 flasher path).
    LegacyFlasher,
}

impl SshSourceKind {
    pub fn label(self) -> &'static str {
        match self {
            SshSourceKind::Echo64Legacy => "previous echo64 (/data/cannoli64)",
            SshSourceKind::Techo5Linux => "previous TECHO5 / echo64",
            SshSourceKind::Techo5Echolocal => "previous TECHO5 (/data/misc/echolocal/ssh)",
            SshSourceKind::LegacyFlasher => "previous echo64 (/data/ssh)",
        }
    }

    fn from_tag(tag: &str) -> Option<Self> {
        match tag {
            "echo64_legacy" => Some(Self::Echo64Legacy),
            "techo5_linux" => Some(Self::Techo5Linux),
            "techo5_echolocal" => Some(Self::Techo5Echolocal),
            "legacy_flasher" => Some(Self::LegacyFlasher),
            _ => None,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DetectedWifi {
    pub source: WifiSourceKind,
    /// Path relative to `/mnt/data` (always starts with `/mnt/data/`).
    pub device_path: String,
    /// Decoded human-readable SSIDs (passphrases are never read by the host).
    pub ssids: Vec<String>,
    pub network_count: usize,
}

impl DetectedWifi {
    pub fn summary(&self) -> String {
        let names = if self.ssids.is_empty() {
            format!("{} network(s)", self.network_count)
        } else if self.ssids.len() == 1 {
            format!("\"{}\"", self.ssids[0])
        } else {
            format!("\"{}\" (+{} more)", self.ssids[0], self.ssids.len() - 1)
        };
        format!("{names} from {}", self.source.label())
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DetectedSsh {
    pub source: SshSourceKind,
    /// Path relative to `/mnt/data` (always starts with `/mnt/data/`).
    pub device_path: String,
    pub key_count: usize,
    pub key_summaries: Vec<String>,
    pub authorized_keys_text: String,
}

impl DetectedSsh {
    pub fn summary(&self) -> String {
        let suffix = if let Some(first) = self.key_summaries.first() {
            if self.key_count == 1 {
                format!(" ({first})")
            } else {
                format!(" ({first}, +{} more)", self.key_count - 1)
            }
        } else {
            String::new()
        };
        format!("{} key(s){} from {}", self.key_count, suffix, self.source.label())
    }
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ExistingCredentials {
    pub userdata_mounted: bool,
    pub wifi: Option<DetectedWifi>,
    pub ssh: Option<DetectedSsh>,
    pub has_dropbear_host_key: bool,
    pub techo5_name: Option<String>,
    pub hostname: Option<String>,
    pub has_esphome_key: bool,
}

/// Sanitize a human-friendly device name into an RFC-1123 lowercase hostname label (`1..=63` chars).
pub fn sanitize_hostname(raw: &str) -> String {
    let mut out = String::new();
    let mut prev_dash = false;
    for ch in raw.trim().chars() {
        let low = ch.to_ascii_lowercase();
        if low.is_ascii_alphanumeric() {
            out.push(low);
            prev_dash = false;
        } else if !prev_dash && !out.is_empty() {
            out.push('-');
            prev_dash = true;
        }
        if out.len() >= 63 {
            break;
        }
    }
    while out.ends_with('-') {
        out.pop();
    }
    out
}

/// Validate a Linux hostname label (`1..=63` lowercase ASCII `[a-z0-9-]`, no leading/trailing `-`).
pub fn validate_hostname(raw: &str) -> Result<String, String> {
    let clean = raw.trim().to_ascii_lowercase();
    if clean.is_empty() || clean.len() > 63 {
        return Err("Hostname must be 1–63 characters".to_string());
    }
    if clean.starts_with('-')
        || clean.ends_with('-')
        || !clean.bytes().all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'-')
    {
        return Err("Hostname may only contain letters, digits, and interior hyphens (e.g. kitchen-dot)".to_string());
    }
    Ok(clean)
}

/// Validate a TECHO5 display name (written to `/data/misc/echolocal/name`).
pub fn validate_techo5_name(raw: &str) -> Result<String, String> {
    let clean = raw.trim();
    if clean.is_empty() || clean.len() > 64 {
        return Err("TECHO5 device name must be 1–64 characters".to_string());
    }
    if clean.bytes().any(|b| b < 0x20 || b == 0x7f) {
        return Err("TECHO5 device name cannot contain control characters".to_string());
    }
    Ok(clean.to_string())
}

/// Generate a fresh 32-byte random ESPHome / Home Assistant Noise encryption key (44-char base64).
pub fn generate_esphome_key() -> String {
    use rand::RngCore;
    let mut key = [0u8; 32];
    loop {
        OsRng.fill_bytes(&mut key);
        if key.iter().any(|&b| b != 0) {
            break;
        }
    }
    base64::engine::general_purpose::STANDARD.encode(key)
}

/// Validate a 32-byte base64 ESPHome / Home Assistant Noise encryption key (non-zero).
pub fn validate_esphome_key(raw: &str) -> Result<String, String> {
    let clean = raw.trim();
    let decoded = base64::engine::general_purpose::STANDARD
        .decode(clean)
        .map_err(|_| "ESPHome encryption key must be valid base64 (32 bytes / 44 chars)".to_string())?;
    if decoded.len() != 32 {
        return Err(format!(
            "ESPHome encryption key must decode to 32 bytes (got {} bytes)",
            decoded.len()
        ));
    }
    if decoded.iter().all(|&b| b == 0) {
        return Err("ESPHome encryption key cannot be all zeros".to_string());
    }
    Ok(base64::engine::general_purpose::STANDARD.encode(decoded))
}

const VALID_SSH_KEY_TYPES: &[&str] = &[
    "ssh-ed25519",
    "ssh-rsa",
    "ecdsa-sha2-nistp256",
    "ecdsa-sha2-nistp384",
    "ecdsa-sha2-nistp521",
    "sk-ssh-ed25519@openssh.com",
    "sk-ecdsa-sha2-nistp256@openssh.com",
];

/// Build a safe `wpa_supplicant.conf` for `/data/techo5-linux/wpa_supplicant.conf`.
/// Accepts either an 8..=63 ASCII passphrase or a 64-char hex raw WPA PSK.
pub fn build_wpa_supplicant_conf(ssid: &str, psk: &str, country: &str) -> Result<String, String> {
    let ssid = ssid.trim();
    if ssid.is_empty() || ssid.len() > 32 {
        return Err("Wi-Fi SSID must be 1–32 characters".to_string());
    }
    if ssid.bytes().any(|b| b < 0x20 || b == 0x7f) {
        return Err("Wi-Fi SSID cannot contain control characters".to_string());
    }

    let cc = country.trim().to_ascii_uppercase();
    if cc.len() != 2 || !cc.bytes().all(|b| b.is_ascii_uppercase()) {
        return Err("Wi-Fi country code must be 2 ASCII letters (e.g. US, DE, GB)".to_string());
    }

    let is_raw_hex_psk = psk.len() == 64 && psk.bytes().all(|b| b.is_ascii_hexdigit());
    let psk_line = if is_raw_hex_psk {
        format!("    psk={psk}")
    } else {
        if psk.len() < 8 || psk.len() > 63 {
            return Err("Wi-Fi password must be 8–63 characters (or 64 hex chars)".to_string());
        }
        if psk.bytes().any(|b| b < 0x20 || b == 0x7f) {
            return Err("Wi-Fi password cannot contain control characters".to_string());
        }
        format!("    psk=\"{}\"", escape_wpa_quoted(psk))
    };

    Ok(format!(
        "ctrl_interface=/var/run/wpa_supplicant\n\
         update_config=1\n\
         country={cc}\n\n\
         network={{\n\
         \x20   ssid=\"{}\"\n\
         {psk_line}\n\
         \x20   key_mgmt=WPA-PSK\n\
         }}\n",
        escape_wpa_quoted(ssid)
    ))
}

fn escape_wpa_quoted(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for ch in s.chars() {
        if ch == '\\' || ch == '"' {
            out.push('\\');
        }
        out.push(ch);
    }
    out
}

/// Validate one or more OpenSSH public key lines, checking wire-format keytype prefix.
pub fn validate_authorized_keys(text: &str) -> Result<usize, String> {
    let mut count = 0usize;
    for (idx, raw_line) in text.lines().enumerate() {
        let line = raw_line.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        if line.contains("PRIVATE KEY") {
            return Err(
                "that looks like a private key — paste or select a PUBLIC key (.pub) instead"
                    .to_string(),
            );
        }
        let mut parts = line.split_whitespace();
        let key_type = parts
            .next()
            .ok_or_else(|| format!("line {}: empty SSH key", idx + 1))?;
        let key_b64 = parts
            .next()
            .ok_or_else(|| format!("line {}: missing base64 key payload", idx + 1))?;
        if !VALID_SSH_KEY_TYPES.contains(&key_type) {
            return Err(format!("line {}: unsupported SSH key type '{key_type}'", idx + 1));
        }
        let blob = base64::engine::general_purpose::STANDARD
            .decode(key_b64)
            .map_err(|_| format!("line {}: invalid base64 in SSH key", idx + 1))?;
        if blob.len() < 4 {
            return Err(format!("line {}: truncated SSH key blob", idx + 1));
        }
        let type_len = u32::from_be_bytes([blob[0], blob[1], blob[2], blob[3]]) as usize;
        if 4 + type_len > blob.len() || &blob[4..4 + type_len] != key_type.as_bytes() {
            return Err(format!(
                "line {}: SSH key wire-format header does not match '{key_type}'",
                idx + 1
            ));
        }
        count += 1;
    }
    if count == 0 {
        return Err("at least one SSH public key is required".to_string());
    }
    Ok(count)
}

#[derive(Debug, Clone)]
pub struct GeneratedSshKeypair {
    pub private_key_path: std::path::PathBuf,
    pub public_key_path: std::path::PathBuf,
    pub public_key_line: String,
    pub fingerprint_sha256: String,
}

/// Generate a fresh OpenSSH Ed25519 keypair into `keys_dir` (`0600` on Unix).
pub fn generate_ed25519_keypair(
    keys_dir: &Path,
    board: BoardName,
) -> Result<GeneratedSshKeypair, String> {
    fs::create_dir_all(keys_dir).map_err(|e| format!("cannot create keys dir: {e}"))?;

    let comment = format!("echo64-{}", board.as_str());
    let mut private_key = PrivateKey::random(&mut OsRng, Algorithm::Ed25519)
        .map_err(|e| format!("Ed25519 keygen failed: {e}"))?;
    private_key.set_comment(comment);

    let priv_pem = private_key
        .to_openssh(LineEnding::LF)
        .map_err(|e| format!("OpenSSH private key encode failed: {e}"))?;
    let pub_line = private_key
        .public_key()
        .to_openssh()
        .map_err(|e| format!("OpenSSH public key encode failed: {e}"))?;

    // Standard SHA256:<base64-no-pad> fingerprint
    let pub_blob = private_key
        .public_key()
        .to_bytes()
        .map_err(|e| format!("public key wire encode failed: {e}"))?;
    let fp_b64 = base64::engine::general_purpose::STANDARD_NO_PAD.encode(Sha256::digest(&pub_blob));
    let fingerprint_sha256 = format!("SHA256:{fp_b64}");

    let priv_path = keys_dir.join(format!("echo64-{}-id_ed25519", board.as_str()));
    let pub_path = keys_dir.join(format!("echo64-{}-id_ed25519.pub", board.as_str()));

    fs::write(&priv_path, priv_pem.as_bytes())
        .map_err(|e| format!("failed to write {}: {e}", priv_path.display()))?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        fs::set_permissions(&priv_path, fs::Permissions::from_mode(0o600))
            .map_err(|e| format!("failed to chmod 0600 {}: {e}", priv_path.display()))?;
    }
    fs::write(&pub_path, format!("{pub_line}\n"))
        .map_err(|e| format!("failed to write {}: {e}", pub_path.display()))?;

    Ok(GeneratedSshKeypair {
        private_key_path: priv_path,
        public_key_path: pub_path,
        public_key_line: pub_line,
        fingerprint_sha256,
    })
}

/// Redacts sensitive strings (Wi-Fi passphrases, private keys) from logs.
#[derive(Default, Clone)]
pub struct SecretRedactor {
    secrets: HashSet<String>,
}

impl std::fmt::Debug for SecretRedactor {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("SecretRedactor { .. }")
    }
}

impl SecretRedactor {
    pub fn register(&mut self, secret: &str) {
        let trimmed = secret.trim();
        if trimmed.len() >= 6 {
            self.secrets.insert(trimmed.to_string());
        }
    }

    pub fn redact(&self, input: &str) -> String {
        let mut out = input.to_string();
        if out.contains("BEGIN OPENSSH PRIVATE KEY") || out.contains("BEGIN PRIVATE KEY") {
            return "[REDACTED PRIVATE KEY]".to_string();
        }
        for s in &self.secrets {
            if out.contains(s.as_str()) {
                out = out.replace(s.as_str(), "[REDACTED]");
            }
        }
        // Also scrub inline `psk=<value>` tokens up to delimiter boundaries
        let mut search_from = 0;
        while let Some(rel) = out[search_from..].find("psk=") {
            let val_start = search_from + rel + 4;
            let rest = &out[val_start..];
            let val_len = if rest.starts_with('"') {
                // Scrub quoted value up to unescaped closing quote or newline
                let mut i = 1;
                let bytes = rest.as_bytes();
                while i < bytes.len() {
                    if bytes[i] == b'\\' && i + 1 < bytes.len() {
                        i += 2;
                        continue;
                    }
                    if bytes[i] == b'"' {
                        i += 1;
                        break;
                    }
                    if bytes[i] == b'\n' {
                        break;
                    }
                    i += 1;
                }
                i
            } else {
                rest.find(|c: char| c.is_whitespace() || c == ';' || c == ',')
                    .unwrap_or(rest.len())
            };
            out.replace_range(val_start..val_start + val_len, "[REDACTED]");
            search_from = val_start + "[REDACTED]".len();
        }
        out
    }
}

/// Decode a `wpa_supplicant` or Android `WifiConfigStore.xml` SSID token for display
/// (handles quoted `"MyNet"` with `\"`/`\\`/`\xHH` escapes and even-length hex SSIDs).
pub fn decode_wpa_ssid(raw: &str) -> String {
    let trimmed = raw.trim();
    if trimmed.len() >= 2 && trimmed.starts_with('"') && trimmed.ends_with('"') {
        let inner = &trimmed[1..trimmed.len() - 1];
        let bytes = inner.as_bytes();
        let mut out = Vec::with_capacity(bytes.len());
        let mut i = 0;
        while i < bytes.len() {
            if bytes[i] == b'\\' && i + 1 < bytes.len() {
                match bytes[i + 1] {
                    b'\\' => {
                        out.push(b'\\');
                        i += 2;
                        continue;
                    }
                    b'"' => {
                        out.push(b'"');
                        i += 2;
                        continue;
                    }
                    b'x' if i + 3 < bytes.len() => {
                        if let Ok(hex_str) = std::str::from_utf8(&bytes[i + 2..i + 4]) {
                            if let Ok(val) = u8::from_str_radix(hex_str, 16) {
                                out.push(val);
                                i += 4;
                                continue;
                            }
                        }
                    }
                    _ => {}
                }
            }
            out.push(bytes[i]);
            i += 1;
        }
        return String::from_utf8_lossy(&out).into_owned();
    }
    if trimmed.len() >= 2
        && trimmed.len() <= 64
        && trimmed.len() % 2 == 0
        && trimmed.bytes().all(|b| b.is_ascii_hexdigit())
    {
        if let Ok(decoded) = hex::decode(trimmed) {
            return String::from_utf8_lossy(&decoded).into_owned();
        }
    }
    trimmed.to_string()
}

fn summarize_ssh_key_line(line: &str) -> Option<String> {
    let trimmed = line.trim();
    if trimmed.is_empty() || trimmed.starts_with('#') {
        return None;
    }
    let mut parts = trimmed.split_whitespace();
    let ktype = parts.next()?;
    let _blob = parts.next()?;
    let comment = parts.collect::<Vec<_>>().join(" ");
    let short_type = ktype.strip_prefix("ssh-").unwrap_or(ktype);
    if comment.is_empty() {
        Some(short_type.to_string())
    } else {
        Some(format!("{short_type} {comment}"))
    }
}

/// Build the POSIX/BusyBox shell script that inspects a mounted userdata root for existing
/// Wi-Fi and SSH credentials. Never prints Wi-Fi passphrases or PSKs.
pub fn build_probe_credentials_body(root: &str) -> String {
    let qroot = sh_quote(root);
    format!(
        r#"ROOT={qroot}
wpa_ssids() {{
  [ -r "$1" ] || return 0
  awk '
    function trim(s) {{ sub(/^[ \t\r]+/, "", s); sub(/[ \t\r]+$/, "", s); return s }}
    /^[ \t]*network[ \t]*=/ {{ inb=1; ssid=""; has_psk=0; km=""; next }}
    inb && /^[ \t]*}}/ {{
      if (ssid != "" && (has_psk || km ~ /NONE/ || km ~ /OWE/)) print ssid
      inb=0; next
    }}
    inb && /^[ \t]*ssid[ \t]*=/ {{ s=$0; sub(/^[ \t]*ssid[ \t]*=/, "", s); ssid=trim(s) }}
    inb && /^[ \t]*psk[ \t]*=/ {{ s=$0; sub(/^[ \t]*psk[ \t]*=/, "", s); if (trim(s) != "") has_psk=1 }}
    inb && /^[ \t]*key_mgmt[ \t]*=/ {{ s=$0; sub(/^[ \t]*key_mgmt[ \t]*=/, "", s); km=trim(s) }}
  ' "$1" 2>/dev/null
}}
xml_ssids() {{
  [ -r "$1" ] || return 0
  awk '
    function unent(s) {{
      gsub(/&quot;/, "\"", s); gsub(/&apos;/, "\047", s)
      gsub(/&lt;/, "<", s); gsub(/&gt;/, ">", s)
      gsub(/&amp;/, "\\&", s)
      return s
    }}
    function strval(s) {{ sub(/^[^>]*>/, "", s); sub(/<\/string>.*$/, "", s); return unent(s) }}
    {{
      line = $0
      gsub(/></, ">\n<", line)
      n = split(line, els, "\n")
      for (i = 1; i <= n; i++) {{
        el = els[i]
        if (el ~ /<Network>/) {{ inrec=1; ssid=""; has_key=0; kind="" }}
        else if (inrec && el ~ /<string name="SSID">/) {{ ssid = strval(el) }}
        else if (inrec && el ~ /<string name="PreSharedKey">/) {{ if (strval(el) != "") has_key=1 }}
        else if (inrec && el ~ /<string name="ConfigKey">/) {{
          kind = strval(el); sub(/^.*"/, "", kind)
        }}
        else if (el ~ /<\/Network>/) {{
          if (inrec && ssid != "" && (has_key || kind == "NONE" || kind == "OWE")) print ssid
          inrec=0
        }}
      }}
    }}
  ' "$1" 2>/dev/null
}}
wificonf_ssid() {{
  [ -r "$1" ] || return 0
  awk '
    function trim(s) {{ sub(/^[ \t\r]+/, "", s); sub(/[ \t\r]+$/, "", s); return s }}
    /^[ \t]*ssid=/ {{ s=$0; sub(/^[ \t]*ssid=/, "", s); ssid=trim(s) }}
    /^[ \t]*psk=/ {{ s=$0; sub(/^[ \t]*psk=/, "", s); psk=trim(s) }}
    END {{ if (ssid != "" && psk != "") print ssid }}
  ' "$1" 2>/dev/null
}}
emit_wifi() {{
  echo "WIFI_SRC=$1|$2"
  printf '%s\n' "$3" | while IFS= read -r _s; do
    [ -n "$_s" ] && echo "WIFI_SSID=$_s"
  done
}}
WPA_T5="$ROOT/techo5-linux/wpa_supplicant.conf"
WC_T5="$ROOT/techo5-linux/wifi.conf"
S_WPA="$(wpa_ssids "$WPA_T5")"
S_WC="$(wificonf_ssid "$WC_T5")"
WIFI_FOUND=0
if [ -n "$S_WC" ] && {{ [ -z "$S_WPA" ] || [ "$WC_T5" -nt "$WPA_T5" ]; }}; then
  emit_wifi techo5_wifi_conf "$WC_T5" "$S_WC"
  WIFI_FOUND=1
elif [ -n "$S_WPA" ]; then
  emit_wifi techo5_wpa "$WPA_T5" "$S_WPA"
  WIFI_FOUND=1
elif [ -n "$S_WC" ]; then
  emit_wifi techo5_wifi_conf "$WC_T5" "$S_WC"
  WIFI_FOUND=1
fi
if [ "$WIFI_FOUND" = "0" ]; then
  S_LEG="$(wpa_ssids "$ROOT/wpa_supplicant.conf")"
  if [ -n "$S_LEG" ]; then
    emit_wifi legacy_echo64_wpa "$ROOT/wpa_supplicant.conf" "$S_LEG"
    WIFI_FOUND=1
  fi
fi
if [ "$WIFI_FOUND" = "0" ]; then
  for _x in "$ROOT/misc/apexdata/com.android.wifi/WifiConfigStore.xml" "$ROOT/misc/wifi/WifiConfigStore.xml"; do
    S_XML="$(xml_ssids "$_x")"
    if [ -n "$S_XML" ]; then
      emit_wifi stock_xml "$_x" "$S_XML"
      WIFI_FOUND=1
      break
    fi
  done
fi
if [ "$WIFI_FOUND" = "0" ]; then
  S_STK="$(wpa_ssids "$ROOT/misc/wifi/wpa_supplicant.conf")"
  if [ -n "$S_STK" ]; then
    emit_wifi stock_wpa "$ROOT/misc/wifi/wpa_supplicant.conf" "$S_STK"
  fi
fi
for _pair in \
  "echo64_legacy|$ROOT/cannoli64/authorized_keys" \
  "techo5_linux|$ROOT/techo5-linux/authorized_keys" \
  "techo5_echolocal|$ROOT/misc/echolocal/ssh/authorized_keys" \
  "legacy_flasher|$ROOT/ssh/authorized_keys"; do
  _tag="${{_pair%%|*}}"
  _path="${{_pair#*|}}"
  if [ -s "$_path" ] && grep -q '^[[:space:]]*[^#[:space:]]' "$_path" 2>/dev/null; then
    echo "SSH_CAND=$_tag|$_path"
    echo "SSH_KEYS_BEGIN"
    cat "$_path"
    echo ""
    echo "SSH_KEYS_END"
  fi
done
if [ -s "$ROOT/techo5-linux/dropbear/dropbear_ed25519_host_key" ]; then
  echo "HOSTKEY=1"
fi
_nm="$(head -n 1 "$ROOT/misc/echolocal/name" 2>/dev/null | tr -d '\r\n')"
[ -z "$_nm" ] || echo "TECHO5_NAME=$_nm"
_hn="$(head -n 1 "$ROOT/techo5-linux/hostname" 2>/dev/null | tr -d '\r\n')"
[ -z "$_hn" ] || echo "HOSTNAME=$_hn"
# Report only whether a 32-byte base64 key exists; the key itself never leaves the device
if head -n 1 "$ROOT/misc/echolocal/psk" 2>/dev/null | tr -d ' \t\r\n' | grep -Eq '^[A-Za-z0-9+/]{{43}}=?$'; then
  echo "HAS_ESPHOME_KEY=1"
fi"#
    )
}

/// Read-only probe command for the stage-1 initramfs USB console.
/// Mounts `ubi0:userdata` read-only at `/mnt/data`, inspects existing credentials without ever
/// emitting Wi-Fi passphrases, and unmounts `/mnt/data` before returning.
pub fn build_probe_credentials_script() -> String {
    let body = build_probe_credentials_body("/mnt/data");
    format!(
        r#"mkdir -p /mnt/data
_DID_MOUNT=0
if ! grep -q ' /mnt/data ' /proc/mounts 2>/dev/null; then
  if mount -t ubifs -o ro ubi0:userdata /mnt/data 2>/dev/null; then
    _DID_MOUNT=1
  else
    echo "USERDATA_OK=0"
    exit 0
  fi
fi
echo "USERDATA_OK=1"
{body}
if [ "$_DID_MOUNT" = "1" ]; then
  umount /mnt/data 2>/dev/null || true
fi"#
    )
}

/// Parse stdout from `build_probe_credentials_script()` or `build_probe_credentials_body()`.
pub fn parse_probe_credentials_output(stdout: &str) -> ExistingCredentials {
    let mut creds = ExistingCredentials::default();
    let mut wifi_meta: Option<(WifiSourceKind, String)> = None;
    let mut wifi_ssids: Vec<String> = Vec::new();
    let mut wifi_count = 0usize;

    let mut cur_ssh_cand: Option<(SshSourceKind, String)> = None;
    let mut in_ssh_keys = false;
    let mut cur_ssh_lines: Vec<String> = Vec::new();
    let mut ssh_candidates: Vec<(SshSourceKind, String, String)> = Vec::new();

    for raw_line in stdout.lines() {
        let line = raw_line.trim_end_matches('\r');
        if in_ssh_keys {
            if line == "SSH_KEYS_END" {
                in_ssh_keys = false;
                if let Some((kind, path)) = cur_ssh_cand.take() {
                    ssh_candidates.push((kind, path, cur_ssh_lines.join("\n")));
                }
                cur_ssh_lines.clear();
            } else {
                cur_ssh_lines.push(line.to_string());
            }
            continue;
        }

        if line == "USERDATA_OK=1" {
            creds.userdata_mounted = true;
        } else if line == "USERDATA_OK=0" {
            creds.userdata_mounted = false;
        } else if line == "HOSTKEY=1" {
            creds.has_dropbear_host_key = true;
        } else if let Some(nm) = line.strip_prefix("TECHO5_NAME=") {
            if let Ok(valid) = validate_techo5_name(nm) {
                creds.techo5_name = Some(valid);
            }
        } else if let Some(hn) = line.strip_prefix("HOSTNAME=") {
            if let Ok(valid) = validate_hostname(hn) {
                creds.hostname = Some(valid);
            }
        } else if line == "HAS_ESPHOME_KEY=1" {
            creds.has_esphome_key = true;
        } else if let Some(rest) = line.strip_prefix("WIFI_SRC=") {
            if let Some((tag, path)) = rest.split_once('|') {
                if let Some(kind) = WifiSourceKind::from_tag(tag) {
                    wifi_meta = Some((kind, path.to_string()));
                }
            }
        } else if let Some(raw_ssid) = line.strip_prefix("WIFI_SSID=") {
            let decoded = decode_wpa_ssid(raw_ssid);
            wifi_count += 1;
            if !decoded.is_empty() && !wifi_ssids.iter().any(|s| s == &decoded) {
                wifi_ssids.push(decoded);
            }
        } else if let Some(rest) = line.strip_prefix("SSH_CAND=") {
            if let Some((tag, path)) = rest.split_once('|') {
                cur_ssh_cand = SshSourceKind::from_tag(tag).map(|k| (k, path.to_string()));
            }
        } else if line == "SSH_KEYS_BEGIN" && cur_ssh_cand.is_some() {
            in_ssh_keys = true;
            cur_ssh_lines.clear();
        }
    }

    if let Some((source, device_path)) = wifi_meta {
        if wifi_count > 0 {
            creds.wifi = Some(DetectedWifi {
                source,
                device_path,
                ssids: wifi_ssids,
                network_count: wifi_count,
            });
        }
    }

    for (source, device_path, raw_keys) in ssh_candidates {
        if let Ok(key_count) = validate_authorized_keys(&raw_keys) {
            let valid_lines: Vec<String> = raw_keys
                .lines()
                .map(str::trim)
                .filter(|l| !l.is_empty() && !l.starts_with('#'))
                .map(str::to_string)
                .collect();
            let key_summaries: Vec<String> = valid_lines
                .iter()
                .filter_map(|l| summarize_ssh_key_line(l))
                .collect();
            creds.ssh = Some(DetectedSsh {
                source,
                device_path,
                key_count,
                key_summaries,
                authorized_keys_text: format!("{}\n", valid_lines.join("\n")),
            });
            break;
        }
    }

    creds
}

fn validate_userdata_subpath(root: &str, path: &str) -> Result<(), String> {
    let prefix = format!("{}/", root.trim_end_matches('/'));
    if !path.starts_with(&prefix) || path.contains("..") || path.bytes().any(|b| b < 0x20 || b == 0x7f) {
        return Err(format!("unsafe userdata path '{path}'"));
    }
    Ok(())
}

fn normalize_optional_country(country: Option<&str>) -> Result<Option<String>, String> {
    let Some(raw) = country.map(str::trim).filter(|s| !s.is_empty()) else {
        return Ok(None);
    };
    let cc = raw.to_ascii_uppercase();
    if cc.len() != 2 || !cc.bytes().all(|b| b.is_ascii_uppercase()) {
        return Err("Wi-Fi country code must be 2 ASCII letters (e.g. US, DE, GB)".to_string());
    }
    Ok(Some(cc))
}

/// Build an on-device POSIX/BusyBox script that imports or preserves saved Wi-Fi credentials
/// into `<root>/techo5-linux/wpa_supplicant.conf` (mode `0600`) without transmitting secrets.
pub fn build_wifi_import_script_for(
    root: &str,
    source: WifiSourceKind,
    source_path: &str,
    country: Option<&str>,
) -> Result<String, String> {
    validate_userdata_subpath(root, source_path)?;
    let cc = normalize_optional_country(country)?;
    let dest = format!("{}/techo5-linux/wpa_supplicant.conf", root.trim_end_matches('/'));
    let qdir = sh_quote(&format!("{}/techo5-linux", root.trim_end_matches('/')));
    let qsrc = sh_quote(source_path);
    let qdest = sh_quote(&dest);
    let qtmp = sh_quote(&format!("{dest}.tmp"));
    let qcc = sh_quote(cc.as_deref().unwrap_or(""));

    match source {
        WifiSourceKind::Techo5WpaSupplicant => Ok(format!(
            "mkdir -p -m 0700 {qdir}\n\
             [ -s {qdest} ] && grep -q '^[[:space:]]*network[[:space:]]*={{' {qdest}\n\
             chmod 600 {qdest}"
        )),
        WifiSourceKind::LegacyEcho64Wpa => Ok(format!(
            "mkdir -p -m 0700 {qdir}\n\
             umask 077\n\
             cp {qsrc} {qtmp}\n\
             grep -q '^[[:space:]]*network[[:space:]]*={{' {qtmp}\n\
             chmod 600 {qtmp} && mv -f {qtmp} {qdest}"
        )),
        WifiSourceKind::Techo5WifiConf => Ok(format!(
            r#"mkdir -p -m 0700 {qdir}
umask 077
awk -v cc={qcc} '
  function trim(s) {{ sub(/^[ \t\r]+/, "", s); sub(/[ \t\r]+$/, "", s); return s }}
  /^[ \t]*ssid=/ {{ s=$0; sub(/^[ \t]*ssid=/, "", s); ssid=trim(s) }}
  /^[ \t]*psk=/ {{ s=$0; sub(/^[ \t]*psk=/, "", s); psk=trim(s) }}
  END {{
    if (ssid == "" || psk == "") exit 1
    if (ssid ~ /[\001-\037\177]/ || psk ~ /[\001-\037\177]/) exit 1
    print "ctrl_interface=/var/run/wpa_supplicant"
    print "update_config=1"
    if (cc != "") print "country=" cc
    print ""
    print "network={{"
    print "\tssid=" ssid
    print "\tscan_ssid=1"
    print "\tpsk=" psk
    print "}}"
  }}
' {qsrc} > {qtmp}
grep -q '^network={{' {qtmp}
chmod 600 {qtmp} && mv -f {qtmp} {qdest}"#
        )),
        WifiSourceKind::StockWifiConfigStoreXml => Ok(format!(
            r#"mkdir -p -m 0700 {qdir}
umask 077
awk -v cc={qcc} '
  function unent(s) {{
    gsub(/&quot;/, "\"", s); gsub(/&apos;/, "\047", s)
    gsub(/&lt;/, "<", s); gsub(/&gt;/, ">", s)
    gsub(/&amp;/, "\\&", s)
    return s
  }}
  function strval(s) {{ sub(/^[^>]*>/, "", s); sub(/<\/string>.*$/, "", s); return unent(s) }}
  function fmt_wpa_val(s, is_psk,   inner) {{
    if (s ~ /[\001-\037\177]/) return ""
    if (substr(s, 1, 1) == "\"" && substr(s, length(s), 1) == "\"" && length(s) >= 2) {{
      inner = substr(s, 2, length(s) - 2)
      gsub(/\\/, "\\\\", inner)
      gsub(/"/, "\\\"", inner)
      return "\"" inner "\""
    }}
    if (is_psk) {{
      if (length(s) == 64 && s ~ /^[0-9a-fA-F]+$/) return s
      return ""
    }}
    if (s ~ /^([0-9a-fA-F][0-9a-fA-F])+$/ && length(s) <= 64) return s
    return ""
  }}
  BEGIN {{
    print "ctrl_interface=/var/run/wpa_supplicant"
    print "update_config=1"
    if (cc != "") print "country=" cc
    print ""
    emitted = 0
  }}
  {{
    line = $0
    gsub(/></, ">\n<", line)
    n = split(line, els, "\n")
    for (i = 1; i <= n; i++) {{
      el = els[i]
      if (el ~ /<Network>/) {{ inrec=1; ssid=""; key=""; kind="" }}
      else if (inrec && el ~ /<string name="SSID">/) {{ ssid = strval(el) }}
      else if (inrec && el ~ /<string name="PreSharedKey">/) {{ key = strval(el) }}
      else if (inrec && el ~ /<string name="ConfigKey">/) {{
        kind = strval(el); sub(/^.*"/, "", kind)
      }}
      else if (el ~ /<\/Network>/) {{
        if (inrec && ssid != "") {{
          fssid = fmt_wpa_val(ssid, 0)
          if (fssid != "") {{
            if (key != "") {{
              fpsk = fmt_wpa_val(key, 1)
              if (fpsk != "") {{
                print "network={{"
                print "\tssid=" fssid
                print "\tscan_ssid=1"
                print "\tpsk=" fpsk
                print "}}"
                emitted++
              }}
            }} else if (kind == "NONE" || kind == "OWE") {{
              print "network={{"
              print "\tssid=" fssid
              print "\tscan_ssid=1"
              print "\tkey_mgmt=NONE"
              print "}}"
              emitted++
            }}
          }}
        }}
        inrec = 0
      }}
    }}
  }}
  END {{ if (emitted < 1) exit 1 }}
' {qsrc} > {qtmp}
grep -q '^network={{' {qtmp}
chmod 600 {qtmp} && mv -f {qtmp} {qdest}"#
        )),
        WifiSourceKind::StockWpaSupplicant => Ok(format!(
            r#"mkdir -p -m 0700 {qdir}
umask 077
awk -v cc={qcc} '
  function trim(s) {{ sub(/^[ \t\r]+/, "", s); sub(/[ \t\r]+$/, "", s); return s }}
  function ok_ssid(s) {{
    if (s ~ /[\001-\037\177]/) return 0
    if (substr(s, 1, 1) == "\"" && substr(s, length(s), 1) == "\"" && length(s) >= 2) return 1
    if (s ~ /^([0-9a-fA-F][0-9a-fA-F])+$/ && length(s) <= 64) return 1
    return 0
  }}
  function ok_psk(s) {{
    if (s ~ /[\001-\037\177]/) return 0
    if (substr(s, 1, 1) == "\"" && substr(s, length(s), 1) == "\"" && length(s) >= 2) return 1
    if (length(s) == 64 && s ~ /^[0-9a-fA-F]+$/) return 1
    return 0
  }}
  !inb && /^[ \t]*country[ \t]*=/ {{
    if (cc == "") {{
      c=$0; sub(/^[ \t]*country[ \t]*=/, "", c); c=trim(c)
      if (c ~ /^[A-Za-z][A-Za-z]$/) file_cc=toupper(c)
    }}
  }}
  /^[ \t]*network[ \t]*=/ {{ inb=1; ssid=""; psk=""; km=""; next }}
  inb && /^[ \t]*}}/ {{
    if (ok_ssid(ssid)) {{
      if (ok_psk(psk)) {{
        cnt++
        out_ssid[cnt]=ssid; out_psk[cnt]=psk; out_open[cnt]=0
      }} else if (psk == "" && (km ~ /NONE/ || km ~ /OWE/)) {{
        cnt++
        out_ssid[cnt]=ssid; out_psk[cnt]=""; out_open[cnt]=1
      }}
    }}
    inb=0; next
  }}
  inb && /^[ \t]*ssid[ \t]*=/ {{ s=$0; sub(/^[ \t]*ssid[ \t]*=/, "", s); ssid=trim(s) }}
  inb && /^[ \t]*psk[ \t]*=/ {{ s=$0; sub(/^[ \t]*psk[ \t]*=/, "", s); psk=trim(s) }}
  inb && /^[ \t]*key_mgmt[ \t]*=/ {{ s=$0; sub(/^[ \t]*key_mgmt[ \t]*=/, "", s); km=trim(s) }}
  END {{
    if (cnt < 1) exit 1
    use_cc = (cc != "") ? cc : file_cc
    print "ctrl_interface=/var/run/wpa_supplicant"
    print "update_config=1"
    if (use_cc != "") print "country=" use_cc
    print ""
    for (i = 1; i <= cnt; i++) {{
      print "network={{"
      print "\tssid=" out_ssid[i]
      print "\tscan_ssid=1"
      if (out_open[i]) print "\tkey_mgmt=NONE"
      else print "\tpsk=" out_psk[i]
      print "}}"
    }}
  }}
' {qsrc} > {qtmp}
grep -q '^network={{' {qtmp}
chmod 600 {qtmp} && mv -f {qtmp} {qdest}"#
        )),
    }
}

pub fn build_wifi_import_script(
    source: WifiSourceKind,
    source_path: &str,
    country: Option<&str>,
) -> Result<String, String> {
    build_wifi_import_script_for("/mnt/data", source, source_path, country)
}

/// Build an on-device script that ensures `<root>/techo5-linux/authorized_keys` (mode `0600`)
/// contains the reused SSH public keys from `source_path` without disturbing the original file.
pub fn build_ssh_reuse_script_for(root: &str, source_path: &str) -> Result<String, String> {
    validate_userdata_subpath(root, source_path)?;
    let dir = format!("{}/techo5-linux", root.trim_end_matches('/'));
    let dest = format!("{dir}/authorized_keys");
    let qdir = sh_quote(&dir);
    let qsrc = sh_quote(source_path);
    let qdest = sh_quote(&dest);
    let qtmp = sh_quote(&format!("{dest}.tmp"));

    if source_path == dest {
        Ok(format!(
            "mkdir -p -m 0700 {qdir}\n\
             [ -s {qdest} ] && chmod 600 {qdest}"
        ))
    } else {
        Ok(format!(
            "mkdir -p -m 0700 {qdir}\n\
             umask 077\n\
             cp {qsrc} {qtmp}\n\
             [ -s {qtmp} ] && chmod 600 {qtmp} && mv -f {qtmp} {qdest}"
        ))
    }
}

pub fn build_ssh_reuse_script(source_path: &str) -> Result<String, String> {
    build_ssh_reuse_script_for("/mnt/data", source_path)
}
