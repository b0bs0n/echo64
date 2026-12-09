// SPDX-License-Identifier: GPL-2.0-only
//! RSA-4096 signed release manifest (`SHA256SUMS` + `.sig`) and upstream release fetcher.

use std::collections::BTreeMap;
use std::fs;
use std::io::Read;
use std::path::Path;
use std::time::Duration;

use rsa::pkcs1v15::{Signature, VerifyingKey};
use rsa::pkcs8::{AssociatedOid, DecodePublicKey};
use rsa::signature::Verifier;
use rsa::RsaPublicKey;
use sha2::{Digest, Sha256};

use crate::boards::BoardName;
use crate::sha256_hex;
use crate::workspace::atomic_write;

/// Canonical pinned echo64 release & APK signing public key (single source of truth in repo).
pub const ECHO64_PUBKEY_PEM: &str = include_str!("../../../../keys/echo64-2026.rsa.pub");
pub const ECHO64_PUBKEY_NAME: &str = "echo64-2026.rsa.pub";

/// Pinned live Alpine Linux v3.25 aarch64 package signing public key.
pub const ALPINE_V325_PUBKEY_NAME: &str = "alpine-devel@lists.alpinelinux.org-616ae350.rsa.pub";
pub const ALPINE_V325_PUBKEY_PEM: &str = "\
-----BEGIN PUBLIC KEY-----\n\
MIICIjANBgkqhkiG9w0BAQEFAAOCAg8AMIICCgKCAgEAyduVzi1mWm+lYo2Tqt/0\n\
XkCIWrDNP1QBMVPrE0/ZlU2bCGSoo2Z9FHQKz/mTyMRlhNqTfhJ5qU3U9XlyGOPJ\n\
piM+b91g26pnpXJ2Q2kOypSgOMOPA4cQ42PkHBEqhuzssfj9t7x47ppS94bboh46\n\
xLSDRff/NAbtwTpvhStV3URYkxFG++cKGGa5MPXBrxIp+iZf9GnuxVdST5PGiVGP\n\
ODL/b69sPJQNbJHVquqUTOh5Ry8uuD2WZuXfKf7/C0jC/ie9m2+0CttNu9tMciGM\n\
EyKG1/Xhk5iIWO43m4SrrT2WkFlcZ1z2JSf9Pjm4C2+HovYpihwwdM/OdP8Xmsnr\n\
DzVB4YvQiW+IHBjStHVuyiZWc+JsgEPJzisNY0Wyc/kNyNtqVKpX6dRhMLanLmy+\n\
f53cCSI05KPQAcGj6tdL+D60uKDkt+FsDa0BTAobZ31OsFVid0vCXtsbplNhW1IF\n\
HwsGXBTVcfXg44RLyL8Lk/2dQxDHNHzAUslJXzPxaHBLmt++2COa2EI1iWlvtznk\n\
Ok9WP8SOAIj+xdqoiHcC4j72BOVVgiITIJNHrbppZCq6qPR+fgXmXa+sDcGh30m6\n\
9Wpbr28kLMSHiENCWTdsFij+NQTd5S47H7XTROHnalYDuF1RpS+DpQidT5tUimaT\n\
JZDr++FjKrnnijbyNF8b98UCAwEAAQ==\n\
-----END PUBLIC KEY-----\n";

pub const RELEASE_BASE_URL: &str = "https://github.com/b0bs0n/echo64/releases/download/rolling";
pub const ECHO64_APK_BASE_URL: &str = "https://b0bs0n.github.io/echo64/apk/v3.25";
pub const ALPINE_APK_BASE_URL: &str = "https://dl-cdn.alpinelinux.org/alpine/v3.25";

#[derive(Debug, Clone)]
pub struct VerifiedReleaseSums {
    pub entries: BTreeMap<String, String>,
}

/// Verify `SHA256SUMS.sig` (RSASSA-PKCS1-v1_5 + SHA-256) against `ECHO64_PUBKEY_PEM` and parse sums.
pub fn verify_signed_sha256sums(
    sums_bytes: &[u8],
    sig_bytes: &[u8],
) -> Result<VerifiedReleaseSums, String> {
    verify_rsa_pkcs1v15::<Sha256>(ECHO64_PUBKEY_PEM, sums_bytes, sig_bytes).map_err(|e| {
        format!("SHA256SUMS.sig verification FAILED against {ECHO64_PUBKEY_NAME}: {e}")
    })?;

    let text = std::str::from_utf8(sums_bytes)
        .map_err(|_| "SHA256SUMS is not valid UTF-8".to_string())?;
    let mut entries = BTreeMap::new();
    for line in text.lines() {
        let trimmed = line.trim();
        if trimmed.is_empty() || trimmed.starts_with('#') {
            continue;
        }
        let mut parts = trimmed.split_whitespace();
        let (Some(hash), Some(name)) = (parts.next(), parts.next()) else {
            continue;
        };
        let hash_lower = hash.to_ascii_lowercase();
        if hash_lower.len() != 64 || !hash_lower.bytes().all(|b| b.is_ascii_hexdigit()) {
            return Err(format!("malformed SHA256SUMS entry for '{name}'"));
        }
        entries.insert(name.trim_start_matches('*').to_string(), hash_lower);
    }
    if entries.is_empty() {
        return Err("verified SHA256SUMS contains no entries".to_string());
    }
    Ok(VerifiedReleaseSums { entries })
}

pub fn verify_rsa_pkcs1v15<D>(pub_pem: &str, data: &[u8], sig: &[u8]) -> Result<(), String>
where
    D: Digest + AssociatedOid,
{
    let pub_key = RsaPublicKey::from_public_key_pem(pub_pem)
        .map_err(|e| format!("invalid RSA public key PEM: {e}"))?;
    let vk = VerifyingKey::<D>::new(pub_key);
    let signature = Signature::try_from(sig).map_err(|e| format!("invalid signature bytes: {e}"))?;
    vk.verify(data, &signature)
        .map_err(|_| "RSA signature mismatch".to_string())
}

pub fn build_http_client() -> ureq::Agent {
    ureq::AgentBuilder::new()
        .user_agent(concat!("echo64-flasher/", env!("CARGO_PKG_VERSION")))
        .timeout_connect(Duration::from_secs(15))
        .timeout_read(Duration::from_secs(120))
        .timeout_write(Duration::from_secs(30))
        .build()
}

/// Fetch and RSA-4096 verify `SHA256SUMS` + `SHA256SUMS.sig`, caching both in `releases_dir`.
pub fn fetch_verified_release_sums(
    client: &ureq::Agent,
    releases_dir: &Path,
) -> Result<VerifiedReleaseSums, String> {
    let sums = fetch_bytes(client, &format!("{RELEASE_BASE_URL}/SHA256SUMS"))?;
    let sig = fetch_bytes(client, &format!("{RELEASE_BASE_URL}/SHA256SUMS.sig"))?;
    let verified = verify_signed_sha256sums(&sums, &sig)?;
    let _ = atomic_write(&releases_dir.join("SHA256SUMS"), &sums);
    let _ = atomic_write(&releases_dir.join("SHA256SUMS.sig"), &sig);
    Ok(verified)
}

/// Fetch (or reuse cached) a release artifact and verify its SHA-256 against `sums`.
pub fn fetch_verified_release_file(
    client: &ureq::Agent,
    releases_dir: &Path,
    sums: &VerifiedReleaseSums,
    filename: &str,
) -> Result<(std::path::PathBuf, Vec<u8>, String), String> {
    let expected = sums
        .entries
        .get(filename)
        .ok_or_else(|| format!("'{filename}' not listed in verified SHA256SUMS"))?;
    let local_path = releases_dir.join(filename);
    if let Ok(existing) = fs::read(&local_path) {
        let digest = sha256_hex(&existing);
        if &digest == expected {
            return Ok((local_path, existing, digest));
        }
    }

    let bytes = fetch_bytes(client, &format!("{RELEASE_BASE_URL}/{filename}"))?;
    let digest = sha256_hex(&bytes);
    if &digest != expected {
        return Err(format!(
            "SHA-256 mismatch for {filename} (got {}, expected {})",
            &digest[..16],
            &expected[..16]
        ));
    }
    atomic_write(&local_path, &bytes)?;
    Ok((local_path, bytes, digest))
}

pub fn fetch_verified_boot_fit(
    client: &ureq::Agent,
    releases_dir: &Path,
    sums: &VerifiedReleaseSums,
    board: BoardName,
) -> Result<(std::path::PathBuf, Vec<u8>, String), String> {
    let filename = board.expected_boot_filename();
    fetch_verified_release_file(client, releases_dir, sums, &filename)
}

pub fn fetch_bytes(client: &ureq::Agent, url: &str) -> Result<Vec<u8>, String> {
    let mut last_err = String::new();
    for attempt in 0..2 {
        match client.get(url).call() {
            Ok(resp) => {
                if let Some(ct) = resp.header("content-type") {
                    if ct.contains("text/html") {
                        return Err(format!("received unexpected HTML response from {url}"));
                    }
                }
                let mut out = Vec::new();
                resp.into_reader()
                    .read_to_end(&mut out)
                    .map_err(|e| format!("failed reading body from {url}: {e}"))?;
                return Ok(out);
            }
            Err(ureq::Error::Status(code, _)) => {
                return Err(format!("HTTP {code} fetching {url}"));
            }
            Err(ureq::Error::Transport(e)) => {
                last_err = format!("HTTP GET {url} failed: {e}");
                if attempt == 0 {
                    std::thread::sleep(Duration::from_millis(500));
                }
            }
        }
    }
    Err(last_err)
}
