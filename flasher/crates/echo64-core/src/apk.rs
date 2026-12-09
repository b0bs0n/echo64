// SPDX-License-Identifier: GPL-2.0-only
//! Alpine v2 APKINDEX RSA verification, dependency/provides/install_if solver,
//! rootfs hook synthesis, and native ZSTD SquashFS v4 builder.

use std::cmp::Ordering;
use std::collections::{BTreeSet, HashMap, HashSet};
use std::fs;
use std::path::Path;
use std::time::Instant;

use base64::Engine as _;
use serde::{Deserialize, Serialize};
use sha2::Sha256;

use crate::boards::{BoardName, SYSTEM_A_MAX_BYTES};
use crate::release::{
    fetch_bytes, verify_rsa_pkcs1v15, ALPINE_APK_BASE_URL, ALPINE_V325_PUBKEY_NAME,
    ALPINE_V325_PUBKEY_PEM, ECHO64_APK_BASE_URL, ECHO64_PUBKEY_NAME, ECHO64_PUBKEY_PEM,
};
use crate::sqfs::{add_verified_apk, parse_tar, split_gzip_members, SqfsBuilder};
use crate::workspace::atomic_write;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum RootfsProfile {
    Techo5,
    Base,
    Full,
    Custom,
}

impl RootfsProfile {
    pub fn as_str(self) -> &'static str {
        match self {
            RootfsProfile::Techo5 => "techo5",
            RootfsProfile::Base => "base",
            RootfsProfile::Full => "full",
            RootfsProfile::Custom => "custom",
        }
    }
}

#[derive(Debug, Clone)]
pub struct OptionalPackageDesc {
    pub name: &'static str,
    pub label: &'static str,
    pub description: &'static str,
}

pub const OPTIONAL_PACKAGES: &[OptionalPackageDesc] = &[
    OptionalPackageDesc {
        name: "techo5-echod",
        label: "TECHO5 Voice & Home Assistant",
        description: "Wake word (+ bundled models), microphone DSP, LED ring, and Home Assistant voice assistant",
    },
    OptionalPackageDesc {
        name: "techo5-airplay2",
        label: "AirPlay 2 Receiver",
        description: "Multi-room AirPlay 2 + classic AirPlay fallback (shairport-sync + nqptp)",
    },
    OptionalPackageDesc {
        name: "techo5-librespot",
        label: "Spotify Connect Receiver",
        description: "Play audio from the Spotify app via librespot (volume sync + Avahi)",
    },
    OptionalPackageDesc {
        name: "echo64-bluetooth",
        label: "Bluetooth Audio (A2DP)",
        description: "Use your Echo as a Bluetooth speaker via BlueZ + bluez-alsa",
    },
    OptionalPackageDesc {
        name: "techo5-aec",
        label: "WebRTC Echo Canceller (Optional)",
        description: "Optional techo5-aec helper (echo-micd already runs FlushLock v2 AEC)",
    },
    OptionalPackageDesc {
        name: "techo5-tailscale",
        label: "Tailscale Daemon (Optional)",
        description: "Size-trimmed static tailscaled binary for Tailscale / Headscale VPN",
    },
    OptionalPackageDesc {
        name: "echo64-debug",
        label: "Diagnostics & Developer Tools",
        description: "bluez-btmon, htop, nano, curl, less, file, i2c-tools, usbutils, fastfetch",
    },
];

pub fn preset_optional_packages(profile: RootfsProfile) -> Vec<String> {
    match profile {
        RootfsProfile::Base => Vec::new(),
        RootfsProfile::Techo5 => vec![
            "techo5-echod".to_string(),
            "techo5-airplay2".to_string(),
            "techo5-librespot".to_string(),
            "echo64-bluetooth".to_string(),
        ],
        RootfsProfile::Full => vec![
            "techo5-echod".to_string(),
            "techo5-airplay2".to_string(),
            "techo5-librespot".to_string(),
            "echo64-bluetooth".to_string(),
            "techo5-aec".to_string(),
            "techo5-tailscale".to_string(),
            "echo64-debug".to_string(),
        ],
        RootfsProfile::Custom => Vec::new(),
    }
}

#[derive(Debug, Clone)]
pub struct ApkIndexEntry {
    pub repo_base_url: String,
    pub repo_tag: String,
    pub checksum: String, // "Q1<base64-sha1>"
    pub name: String,
    pub version: String,
    pub arch: String,
    pub file_size: u64,
    pub installed_size: u64,
    pub description: String,
    pub depends: Vec<String>,
    pub provides: Vec<String>,
    pub install_if: Vec<String>,
    pub provider_priority: i32,
    pub raw_stanza: String,
}

impl ApkIndexEntry {
    pub fn filename(&self) -> String {
        format!("{}-{}.apk", self.name, self.version)
    }

    pub fn download_url(&self) -> String {
        format!("{}/aarch64/{}", self.repo_base_url.trim_end_matches('/'), self.filename())
    }

    pub fn decode_q1_sha1(&self) -> Result<[u8; 20], String> {
        let b64 = self
            .checksum
            .strip_prefix("Q1")
            .ok_or_else(|| format!("unsupported checksum '{}' on {}", self.checksum, self.name))?;
        let raw = base64::engine::general_purpose::STANDARD
            .decode(b64)
            .map_err(|e| format!("bad base64 checksum on {}: {e}", self.name))?;
        raw.try_into()
            .map_err(|_| format!("checksum on {} is not 20 bytes", self.name))
    }
}

pub fn pinned_apk_keys() -> HashMap<&'static str, &'static str> {
    HashMap::from([
        (ECHO64_PUBKEY_NAME, ECHO64_PUBKEY_PEM),
        (ALPINE_V325_PUBKEY_NAME, ALPINE_V325_PUBKEY_PEM),
    ])
}

/// Verify a signed multi-member `APKINDEX.tar.gz` against pinned RSA-4096 keys and parse stanzas.
pub fn verify_and_parse_apkindex(
    archive_bytes: &[u8],
    repo_base_url: &str,
    repo_tag: &str,
    trusted_keys: &HashMap<&str, &str>,
) -> Result<(Vec<ApkIndexEntry>, String), String> {
    let members = split_gzip_members(archive_bytes, 32 * 1024 * 1024)?;
    if members.len() < 2 {
        return Err(format!(
            "APKINDEX from {repo_tag} is unsigned (expected 2 gzip members, got {})",
            members.len()
        ));
    }

    let sig_entries = parse_tar(&members[0].data)?;
    let sig_entry = sig_entries
        .iter()
        .find(|e| e.path.starts_with(".SIGN.RSA.") || e.path.starts_with(".SIGN.RSA256."))
        .ok_or_else(|| format!("APKINDEX from {repo_tag} missing .SIGN.RSA* signature entry"))?;

    let (is_sha256, key_name) = if let Some(k) = sig_entry.path.strip_prefix(".SIGN.RSA256.") {
        (true, k)
    } else if let Some(k) = sig_entry.path.strip_prefix(".SIGN.RSA.") {
        (false, k)
    } else {
        return Err("unexpected signature filename".to_string());
    };

    let pem = trusted_keys
        .get(key_name)
        .ok_or_else(|| format!("APKINDEX from {repo_tag} signed by untrusted key '{key_name}'"))?;

    // Signature covers the exact raw compressed bytes of gzip member 1.
    let raw_idx_gz = &archive_bytes[members[1].raw_start..members[1].raw_end];
    if is_sha256 {
        verify_rsa_pkcs1v15::<Sha256>(pem, raw_idx_gz, &sig_entry.data)
    } else {
        verify_rsa_pkcs1v15::<sha1::Sha1>(pem, raw_idx_gz, &sig_entry.data)
    }
    .map_err(|e| format!("APKINDEX RSA verification FAILED for {repo_tag} (key {key_name}): {e}"))?;

    let idx_entries = parse_tar(&members[1].data)?;
    let idx_file = idx_entries
        .iter()
        .find(|e| e.path == "APKINDEX")
        .ok_or_else(|| format!("APKINDEX archive from {repo_tag} missing APKINDEX file"))?;

    let text = std::str::from_utf8(&idx_file.data)
        .map_err(|_| format!("APKINDEX from {repo_tag} is not valid UTF-8"))?;
    Ok((parse_apkindex_text(text, repo_base_url, repo_tag), key_name.to_string()))
}

pub fn parse_apkindex_text(text: &str, repo_base_url: &str, repo_tag: &str) -> Vec<ApkIndexEntry> {
    let mut out = Vec::new();
    for raw in text.split("\n\n") {
        let trimmed = raw.trim();
        if trimmed.is_empty() {
            continue;
        }
        let mut checksum = String::new();
        let mut name = String::new();
        let mut version = String::new();
        let mut arch = String::new();
        let mut file_size = 0u64;
        let mut installed_size = 0u64;
        let mut description = String::new();
        let mut depends = Vec::new();
        let mut provides = Vec::new();
        let mut install_if = Vec::new();
        let mut provider_priority = 0i32;

        for line in trimmed.lines() {
            let Some((k, v)) = line.split_once(':') else {
                continue;
            };
            match k {
                "C" => checksum = v.to_string(),
                "P" => name = v.to_string(),
                "V" => version = v.to_string(),
                "A" => arch = v.to_string(),
                "S" => file_size = v.parse().unwrap_or(0),
                "I" => installed_size = v.parse().unwrap_or(0),
                "T" => description = v.to_string(),
                "D" => depends = v.split_whitespace().map(str::to_string).collect(),
                "p" => provides = v.split_whitespace().map(str::to_string).collect(),
                "i" => install_if = v.split_whitespace().map(str::to_string).collect(),
                "k" => provider_priority = v.parse().unwrap_or(0),
                _ => {}
            }
        }
        if name.is_empty() || version.is_empty() || checksum.is_empty() {
            continue;
        }
        out.push(ApkIndexEntry {
            repo_base_url: repo_base_url.trim_end_matches('/').to_string(),
            repo_tag: repo_tag.to_string(),
            checksum,
            name,
            version,
            arch,
            file_size,
            installed_size,
            description,
            depends,
            provides,
            install_if,
            provider_priority,
            raw_stanza: trimmed.to_string(),
        });
    }
    out
}

// --- APK version comparator (supports -rN and _alpha/_beta/_pre/_rc/_cvs/_svn/_git/_hg/_p) ---

fn suffix_rank(tag: &str) -> i32 {
    match tag {
        "alpha" => -4,
        "beta" => -3,
        "pre" => -2,
        "rc" => -1,
        "cvs" => 1,
        "svn" => 2,
        "git" => 3,
        "hg" => 4,
        "p" => 5,
        _ => 0,
    }
}

#[derive(Debug)]
struct ParsedVer {
    nums: Vec<u64>,
    letter: u8,
    suffixes: Vec<(i32, u64)>,
    rev: u64,
}

fn parse_ver(raw: &str) -> ParsedVer {
    let (main_part, rev) = match raw.rsplit_once("-r") {
        Some((m, r)) => (m, r.parse::<u64>().unwrap_or(0)),
        None => (raw, 0),
    };
    let mut parts = main_part.split('_');
    let base = parts.next().unwrap_or("");
    let mut suffixes = Vec::new();
    for s in parts {
        let idx = s.find(|c: char| c.is_ascii_digit()).unwrap_or(s.len());
        let tag = &s[..idx];
        let num = s[idx..].parse::<u64>().unwrap_or(0);
        suffixes.push((suffix_rank(tag), num));
    }
    let mut letter = 0u8;
    let base_trimmed = if let Some(last) = base.bytes().last() {
        if last.is_ascii_lowercase() {
            letter = last;
            &base[..base.len() - 1]
        } else {
            base
        }
    } else {
        base
    };
    let nums = base_trimmed
        .split('.')
        .map(|p| p.parse::<u64>().unwrap_or(0))
        .collect();
    ParsedVer {
        nums,
        letter,
        suffixes,
        rev,
    }
}

pub fn compare_apk_versions(a: &str, b: &str) -> Ordering {
    let pa = parse_ver(a);
    let pb = parse_ver(b);
    let max_n = pa.nums.len().max(pb.nums.len());
    for i in 0..max_n {
        let na = *pa.nums.get(i).unwrap_or(&0);
        let nb = *pb.nums.get(i).unwrap_or(&0);
        if na != nb {
            return na.cmp(&nb);
        }
    }
    if pa.letter != pb.letter {
        return pa.letter.cmp(&pb.letter);
    }
    let max_s = pa.suffixes.len().max(pb.suffixes.len());
    for i in 0..max_s {
        let sa = pa.suffixes.get(i).copied().unwrap_or((0, 0));
        let sb = pb.suffixes.get(i).copied().unwrap_or((0, 0));
        if sa != sb {
            return sa.cmp(&sb);
        }
    }
    pa.rev.cmp(&pb.rev)
}

#[derive(Debug, Clone)]
struct DepSpec {
    name: String,
    op: Option<String>,
    ver: Option<String>,
    conflict: bool,
}

fn parse_dep(raw: &str) -> DepSpec {
    let (conflict, rest) = match raw.strip_prefix('!') {
        Some(r) => (true, r),
        None => (false, raw),
    };
    for op in [">=", "<=", "=~", "=", ">", "<", "~"] {
        if let Some((n, v)) = rest.split_once(op) {
            return DepSpec {
                name: n.to_string(),
                op: Some(op.to_string()),
                ver: Some(v.to_string()),
                conflict,
            };
        }
    }
    DepSpec {
        name: rest.to_string(),
        op: None,
        ver: None,
        conflict,
    }
}

fn version_matches(candidate: &str, op: &str, wanted: &str) -> bool {
    match op {
        "=" => compare_apk_versions(candidate, wanted) == Ordering::Equal,
        ">=" => compare_apk_versions(candidate, wanted) != Ordering::Less,
        "<=" => compare_apk_versions(candidate, wanted) != Ordering::Greater,
        ">" => compare_apk_versions(candidate, wanted) == Ordering::Greater,
        "<" => compare_apk_versions(candidate, wanted) == Ordering::Less,
        "~" | "=~" => candidate == wanted || candidate.starts_with(&format!("{wanted}.")) || candidate.starts_with(&format!("{wanted}-")),
        _ => true,
    }
}

fn entry_satisfies(entry: &ApkIndexEntry, dep: &DepSpec) -> bool {
    if entry.name == dep.name {
        return match (&dep.op, &dep.ver) {
            (Some(op), Some(v)) => version_matches(&entry.version, op, v),
            _ => true,
        };
    }
    for prov in &entry.provides {
        let (pname, pver) = match prov.split_once('=') {
            Some((n, v)) => (n, Some(v)),
            None => (prov.as_str(), None),
        };
        if pname != dep.name {
            continue;
        }
        return match (&dep.op, &dep.ver, pver) {
            (Some(op), Some(v), Some(pv)) => version_matches(pv, op, v),
            (Some(_), Some(_), None) => false,
            _ => true,
        };
    }
    false
}

#[derive(Debug, Clone)]
pub struct SolvedApkSet {
    pub packages: Vec<ApkIndexEntry>,
}

/// Resolve transitive dependencies, virtual `provides`, `install_if`, and `!conflicts`.
pub fn solve_apk_dependencies(
    catalog: &[ApkIndexEntry],
    world_packages: &[String],
) -> Result<SolvedApkSet, String> {
    let mut by_name: HashMap<&str, Vec<&ApkIndexEntry>> = HashMap::new();
    let mut by_provide: HashMap<&str, Vec<&ApkIndexEntry>> = HashMap::new();
    for entry in catalog {
        by_name.entry(entry.name.as_str()).or_default().push(entry);
        for p in &entry.provides {
            let pname = p.split_once('=').map(|(n, _)| n).unwrap_or(p.as_str());
            by_provide.entry(pname).or_default().push(entry);
        }
    }

    let mut chosen: HashMap<String, &ApkIndexEntry> = HashMap::new();
    let mut conflicts: HashSet<String> = HashSet::new();
    let mut queue: Vec<DepSpec> = world_packages.iter().map(|s| parse_dep(s)).collect();

    loop {
        while let Some(dep) = queue.pop() {
            if dep.conflict {
                conflicts.insert(dep.name.clone());
                continue;
            }
            if chosen.values().any(|e| entry_satisfies(e, &dep)) {
                continue;
            }
            let cands = by_name
                .get(dep.name.as_str())
                .into_iter()
                .flatten()
                .chain(by_provide.get(dep.name.as_str()).into_iter().flatten())
                .copied()
                .filter(|c| !conflicts.contains(&c.name) && entry_satisfies(c, &dep));
            let mut best: Option<&ApkIndexEntry> = None;
            for c in cands {
                let better = match best {
                    None => true,
                    Some(b) => {
                        chosen.contains_key(&c.name)
                            .cmp(&chosen.contains_key(&b.name))
                            .then_with(|| (c.repo_tag == "echo64").cmp(&(b.repo_tag == "echo64")))
                            .then_with(|| (c.name == dep.name).cmp(&(b.name == dep.name)))
                            .then_with(|| c.provider_priority.cmp(&b.provider_priority))
                            .then_with(|| compare_apk_versions(&c.version, &b.version))
                            == Ordering::Greater
                    }
                };
                if better {
                    best = Some(c);
                }
            }
            let best = best.ok_or_else(|| format!("unsatisfiable APK dependency '{}'", dep.name))?;
            if chosen.insert(best.name.clone(), best).is_none() {
                queue.extend(best.depends.iter().map(|d| parse_dep(d)));
            }
        }

        let mut added_any = false;
        for entry in catalog {
            if entry.install_if.is_empty()
                || chosen.contains_key(&entry.name)
                || conflicts.contains(&entry.name)
            {
                continue;
            }
            let all_met = entry.install_if.iter().all(|cond| {
                let spec = parse_dep(cond);
                let sat = chosen.values().any(|e| entry_satisfies(e, &spec));
                if spec.conflict { !sat } else { sat }
            });
            if all_met {
                chosen.insert(entry.name.clone(), entry);
                queue.extend(entry.depends.iter().map(|d| parse_dep(d)));
                added_any = true;
            }
        }
        if !added_any && queue.is_empty() {
            break;
        }
    }

    for c in &conflicts {
        if chosen.contains_key(c) {
            return Err(format!("APK conflict: '{c}' was both required and conflicted"));
        }
    }

    let mut packages: Vec<ApkIndexEntry> = chosen.into_values().cloned().collect();
    packages.sort_by(|a, b| a.name.cmp(&b.name));
    Ok(SolvedApkSet { packages })
}

pub fn format_installed_db_stanza(entry: &ApkIndexEntry, file_lines: &str) -> String {
    let mut out = entry.raw_stanza.trim_end().to_string();
    out.push('\n');
    if !file_lines.is_empty() {
        out.push_str(file_lines.trim_end());
        out.push('\n');
    }
    out.push('\n');
    out
}

/// Core busybox applets synthesized when `busybox` is installed.
const BUSYBOX_APPLETS: &[&str] = &[
    "bin/sh", "bin/ash", "bin/cat", "bin/chmod", "bin/chown", "bin/cp", "bin/date", "bin/dd",
    "bin/df", "bin/dmesg", "bin/echo", "bin/grep", "bin/hostname", "bin/kill", "bin/killall",
    "bin/ln", "bin/ls", "bin/mkdir", "bin/mknod", "bin/mount", "bin/mv", "bin/pidof", "bin/ps",
    "bin/pwd", "bin/rm", "bin/rmdir", "bin/sed", "bin/sleep", "bin/stat", "bin/sync", "bin/tar",
    "bin/touch", "bin/true", "bin/false", "bin/umount", "bin/uname", "sbin/ip", "sbin/modprobe",
    "sbin/poweroff", "sbin/reboot", "sbin/udhcpc", "usr/bin/awk", "usr/bin/basename",
    "usr/bin/cut", "usr/bin/dirname", "usr/bin/env", "usr/bin/find", "usr/bin/head", "usr/bin/id",
    "usr/bin/readlink", "usr/bin/seq", "usr/bin/sha256sum", "usr/bin/sort", "usr/bin/tail",
    "usr/bin/tee", "usr/bin/test", "usr/bin/tr", "usr/bin/uniq", "usr/bin/wc", "usr/bin/wget",
    "usr/bin/xargs",
];

fn merge_account_file(existing: &str, additions: &[&str], map_line: impl Fn(String) -> String) -> String {
    let mut lines: Vec<String> = existing
        .lines()
        .map(|l| l.trim_end().to_string())
        .filter(|l| !l.is_empty())
        .collect();
    let mut seen: HashSet<String> = lines
        .iter()
        .filter_map(|l| l.split(':').next().map(str::to_string))
        .collect();
    for &add in additions {
        if let Some(name) = add.split(':').next() {
            if seen.insert(name.to_string()) {
                lines.push(add.to_string());
            }
        }
    }
    let out: Vec<String> = lines.into_iter().map(map_line).collect();
    format!("{}\n", out.join("\n"))
}

fn read_text_or(builder: &SqfsBuilder, path: &str, default: &str) -> String {
    builder
        .read_file(path)
        .map(|b| String::from_utf8_lossy(b).into_owned())
        .unwrap_or_else(|| default.to_string())
}

/// Apply synthesized Alpine post-install hooks, `/etc/apk/*`, `/lib/apk/db/installed`,
/// doc/credential scrubbing, and safety assertions onto `SqfsBuilder`.
#[allow(clippy::too_many_arguments)]
pub fn apply_rootfs_hooks_and_validate(
    builder: &mut SqfsBuilder,
    board: BoardName,
    profile: RootfsProfile,
    alpine_branch: &str,
    world_packages: &[String],
    installed_names: &HashSet<String>,
    installed_db: &str,
    source_date_epoch: u32,
) -> Result<(), String> {
    for &(dir, mode) in &[
        ("dev", 0o755),
        ("proc", 0o555),
        ("sys", 0o555),
        ("run", 0o755),
        ("tmp", 0o1777),
        ("data", 0o755),
        ("var/empty", 0o555),
        ("etc/apk", 0o755),
        ("lib/apk/db", 0o755),
    ] {
        builder.add_dir_simple(dir, mode, 0, 0)?;
    }

    if installed_names.contains("busybox") {
        for &applet in BUSYBOX_APPLETS {
            if !builder.has_reachable_path(applet) {
                builder.add_symlink_simple(applet, "/bin/busybox", 0, 0)?;
            }
        }
    }

    let (mut passwd_adds, mut group_adds) = (Vec::new(), Vec::new());
    if installed_names.contains("dbus") {
        passwd_adds.push("messagebus:x:100:101:messagebus:/dev/null:/sbin/nologin");
        group_adds.push("messagebus:x:101:");
    }
    if installed_names.contains("avahi") {
        passwd_adds.push("avahi:x:101:102:avahi:/dev/null:/sbin/nologin");
        group_adds.push("avahi:x:102:");
    }
    if installed_names.contains("techo5-airplay2") || installed_names.contains("techo5-librespot") {
        passwd_adds.push("streaming:x:88:88:streaming:/var/empty:/sbin/nologin");
        group_adds.extend(["streaming:x:88:", "inet:x:3003:avahi,streaming"]);
    }

    let has_base = installed_names.contains("echo64-base");
    let new_passwd = merge_account_file(
        &read_text_or(builder, "etc/passwd", "root:x:0:0:root:/root:/bin/sh\nnobody:x:65534:65534:nobody:/:/sbin/nologin\n"),
        &passwd_adds,
        |l| if has_base && l.starts_with("root:") { "root:x:0:0:root:/root:/bin/bash".to_string() } else { l },
    );
    let new_group = merge_account_file(
        &read_text_or(builder, "etc/group", "root:x:0:root\nnogroup:x:65533:\nnobody:x:65534:\n"),
        &group_adds,
        |l| l,
    );
    let new_shadow = merge_account_file(
        &read_text_or(builder, "etc/shadow", "root:*:0:0:99999:7:::\n"),
        &[],
        |l| match (has_base, l.strip_prefix("root::")) {
            (true, Some(rest)) => format!("root:*:{rest}"),
            _ => l,
        },
    );
    let built_iso = crate::time::unix_to_rfc3339(i64::from(source_date_epoch));
    let repos_txt = format!(
        "https://dl-cdn.alpinelinux.org/alpine/{alpine_branch}/main\n\
         https://dl-cdn.alpinelinux.org/alpine/{alpine_branch}/community\n"
    );
    let world_txt = format!("{}\n", world_packages.join("\n"));
    let release_txt = format!(
        "board={}\nprofile={}\nbuilt={built_iso}\nbuilder=echo64-tui\n",
        board.as_str(),
        profile.as_str()
    );

    for (path, data, mode) in [
        ("etc/passwd", new_passwd.as_bytes(), 0o644),
        ("etc/group", new_group.as_bytes(), 0o644),
        ("etc/shadow", new_shadow.as_bytes(), 0o640),
        ("etc/apk/repositories", repos_txt.as_bytes(), 0o644),
        ("etc/apk/arch", b"aarch64\n".as_slice(), 0o644),
        ("etc/apk/world", world_txt.as_bytes(), 0o644),
        ("lib/apk/db/installed", installed_db.as_bytes(), 0o644),
        ("lib/apk/db/scripts.tar", b"".as_slice(), 0o644),
        ("lib/apk/db/triggers", b"".as_slice(), 0o644),
        ("lib/apk/db/lock", b"".as_slice(), 0o600),
        ("etc/echo64-release", release_txt.as_bytes(), 0o644),
    ] {
        builder.add_file_simple(path, data.to_vec(), mode, 0, 0)?;
    }

    if has_base {
        let mut shells: Vec<String> = read_text_or(builder, "etc/shells", "/bin/sh\n/bin/ash\n")
            .lines()
            .filter(|l| !l.trim().is_empty())
            .map(str::to_string)
            .collect();
        if !shells.iter().any(|s| s == "/bin/bash") {
            shells.push("/bin/bash".to_string());
        }
        builder.add_file_simple("etc/shells", format!("{}\n", shells.join("\n")).into_bytes(), 0o644, 0, 0)?;
    }

    if installed_names.contains(&format!("echo64-board-{}", board.as_str())) {
        builder.add_file_simple("etc/hostname", format!("{}\n", board.as_str()).into_bytes(), 0o644, 0, 0)?;
    }

    // Strip docs & strictly scrub credentials / host keys
    for strip in [
        "usr/share/doc",
        "usr/share/man",
        "usr/share/info",
        "usr/share/gtk-doc",
        "root/.ssh/authorized_keys",
        "etc/wpa_supplicant/wpa_supplicant.conf",
        "etc/dropbear/dropbear_rsa_host_key",
        "etc/dropbear/dropbear_ecdsa_host_key",
        "etc/dropbear/dropbear_ed25519_host_key",
        "etc/dropbear/dropbear_dss_host_key",
    ] {
        builder.remove_prefix(strip);
    }

    // Fail-closed safety assertions
    if !builder.has_reachable_path("bin/sh") {
        return Err("rootfs safety check failed: /bin/sh symlink missing".to_string());
    }
    if !builder.has_reachable_path("sbin/echo64-init") {
        return Err("rootfs safety check failed: /sbin/echo64-init missing".to_string());
    }
    if builder.has_reachable_path("usr/bin/dbus-daemon") && !new_passwd.contains("messagebus:") {
        return Err("rootfs safety check failed: dbus-daemon installed without messagebus user".to_string());
    }
    if !builder.has_reachable_path("etc/apk/keys/echo64-2026.rsa.pub") {
        return Err("rootfs safety check failed: echo64-2026.rsa.pub missing from /etc/apk/keys/".to_string());
    }
    Ok(())
}

#[derive(Debug, Clone)]
pub struct OnlineApkCatalog {
    pub echo64_count: usize,
    pub all_entries: Vec<ApkIndexEntry>,
}

/// Fetch & RSA-4096 verify `echo64` + Alpine v3.25 (`main` & `community`) APKINDEX files.
pub fn load_online_apk_catalog(
    client: &ureq::Agent,
    apk_cache_dir: &Path,
) -> Result<OnlineApkCatalog, String> {
    fs::create_dir_all(apk_cache_dir).map_err(|e| format!("mkdir apk cache failed: {e}"))?;
    let keys = pinned_apk_keys();

    let repos = [
        ("echo64", ECHO64_APK_BASE_URL),
        ("alpine-main", &format!("{ALPINE_APK_BASE_URL}/main") as &str),
        ("alpine-community", &format!("{ALPINE_APK_BASE_URL}/community") as &str),
    ];

    let mut echo64_count = 0;
    let mut all_entries = Vec::new();
    for (tag, base_url) in repos {
        let raw = fetch_bytes(client, &format!("{base_url}/aarch64/APKINDEX.tar.gz"))?;
        let (entries, _) = verify_and_parse_apkindex(&raw, base_url, tag, &keys)?;
        let _ = fs::write(apk_cache_dir.join(format!("APKINDEX-{tag}.tar.gz")), &raw);
        if tag == "echo64" {
            echo64_count = entries.len();
        }
        all_entries.extend(entries);
    }
    Ok(OnlineApkCatalog {
        echo64_count,
        all_entries,
    })
}

#[derive(Debug, Clone)]
pub struct BuiltSquashfsResult {
    pub filename: String,
    pub bytes: Vec<u8>,
    pub package_count: usize,
    pub duration_ms: u128,
}

/// Download (with disk cache), cryptographically verify every `.apk`, apply hooks, and build
/// a ZSTD SquashFS v4.0 rootfs image natively in-process.
#[allow(clippy::too_many_arguments)]
pub fn build_custom_squashfs(
    client: &ureq::Agent,
    catalog: &OnlineApkCatalog,
    board: BoardName,
    profile: RootfsProfile,
    world_packages: &[String],
    apk_cache_dir: &Path,
    out_dir: &Path,
    mut on_progress: impl FnMut(usize, usize, &str),
) -> Result<BuiltSquashfsResult, String> {
    let t0 = Instant::now();
    fs::create_dir_all(apk_cache_dir).map_err(|e| format!("mkdir apk cache failed: {e}"))?;
    fs::create_dir_all(out_dir).map_err(|e| format!("mkdir out dir failed: {e}"))?;

    on_progress(0, 100, "Resolving package dependencies...");
    let solved = solve_apk_dependencies(&catalog.all_entries, world_packages)?;
    let total_pkgs = solved.packages.len();

    let now_epoch = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs() as u32)
        .unwrap_or(1_700_000_000);
    let mut builder = SqfsBuilder::new(now_epoch, 6);
    let mut installed_db = String::new();
    let mut installed_names = HashSet::new();

    for (idx, pkg) in solved.packages.iter().enumerate() {
        on_progress(
            idx + 1,
            total_pkgs + 2,
            &format!("Fetching & verifying {} ({}/{})", pkg.filename(), idx + 1, total_pkgs),
        );
        let expected_sha1 = pkg.decode_q1_sha1()?;
        let cache_file = apk_cache_dir.join(pkg.filename());
        let apk_bytes = match fs::read(&cache_file) {
            Ok(cached) => cached,
            Err(_) => {
                let bytes = fetch_bytes(client, &pkg.download_url())?;
                let _ = fs::write(&cache_file, &bytes);
                bytes
            }
        };

        // Always verify control SHA-1 & datahash SHA-256 even on cached files!
        let file_lines = match add_verified_apk(&mut builder, &apk_bytes, &expected_sha1) {
            Ok(lines) => lines,
            Err(_) => {
                // Re-fetch once if disk cache was stale/corrupt
                let bytes = fetch_bytes(client, &pkg.download_url())?;
                let _ = fs::write(&cache_file, &bytes);
                add_verified_apk(&mut builder, &bytes, &expected_sha1)?
            }
        };
        installed_db.push_str(&format_installed_db_stanza(pkg, &file_lines));
        installed_names.insert(pkg.name.clone());
    }

    on_progress(total_pkgs + 1, total_pkgs + 2, "Applying rootfs hooks & safety checks...");
    apply_rootfs_hooks_and_validate(
        &mut builder,
        board,
        profile,
        "v3.25",
        world_packages,
        &installed_names,
        &installed_db,
        now_epoch,
    )?;

    on_progress(total_pkgs + 2, total_pkgs + 2, "Compressing ZSTD SquashFS v4.0...");
    let bytes = builder.build()?;
    if bytes.len() > SYSTEM_A_MAX_BYTES {
        return Err(format!(
            "built SquashFS ({:.2} MiB) exceeds 125.02 MiB system_a limit",
            bytes.len() as f64 / 1_048_576.0
        ));
    }
    let filename = format!("system-{}-{}.sqfs", board.as_str(), profile.as_str());
    atomic_write(&out_dir.join(&filename), &bytes)?;

    Ok(BuiltSquashfsResult {
        filename,
        bytes,
        package_count: total_pkgs,
        duration_ms: t0.elapsed().as_millis(),
    })
}

/// Deduplicated sorted list of world packages for a board + optional selections.
pub fn build_world_packages(board: BoardName, optional: &[String]) -> Vec<String> {
    let mut set = BTreeSet::new();
    set.insert(format!("echo64-board-{}", board.as_str()));
    for p in optional {
        set.insert(p.clone());
    }
    set.into_iter().collect()
}
