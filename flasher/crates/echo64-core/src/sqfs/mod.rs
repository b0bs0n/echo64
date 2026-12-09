// SPDX-License-Identifier: GPL-2.0-only
//! SquashFS v4.0 + ZSTD filesystem builder, multi-member gzip splitter, and USTAR/PAX/GNU tar reader.

pub mod gzip_split;
pub mod tar_reader;
pub mod writer;

use std::io::Cursor;

use base64::Engine as _;
use sha1::{Digest as _, Sha1};

pub use gzip_split::{split_gzip_members, GzipMember};
pub use tar_reader::{parse_pkginfo_datahash, parse_tar, TarEntry};
pub use writer::{normalize_path, NodeKind, SqfsBuilder, VfsNode, SQFS_MAGIC};

/// Safe ZSTD block compression matching `mksquashfs -comp zstd`.
pub fn zstd_compress(input: &[u8], level: i32) -> Result<Vec<u8>, String> {
    zstd::bulk::compress(input, level).map_err(|e| format!("zstd compression failed: {e}"))
}

/// Decompress an XZ stream with a strict output size cap (prevents decompression bombs).
pub fn xz_decompress(input: &[u8], max_out: usize) -> Result<Vec<u8>, String> {
    struct BoundedWriter<'a> {
        out: &'a mut Vec<u8>,
        max: usize,
    }
    impl std::io::Write for BoundedWriter<'_> {
        fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
            if self.out.len().saturating_add(buf.len()) > self.max {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    format!("XZ output exceeded limit of {} bytes", self.max),
                ));
            }
            self.out.extend_from_slice(buf);
            Ok(buf.len())
        }
        fn flush(&mut self) -> std::io::Result<()> {
            Ok(())
        }
    }
    let mut cursor = Cursor::new(input);
    let mut out = Vec::new();
    let mut writer = BoundedWriter {
        out: &mut out,
        max: max_out,
    };
    lzma_rs::xz_decompress(&mut cursor, &mut writer)
        .map_err(|e| format!("XZ decompression failed: {e}"))?;
    Ok(out)
}

/// Convenience helpers on `SqfsBuilder` for hook synthesis and tests.
impl SqfsBuilder {
    fn upsert_simple(&mut self, path: &str, kind: NodeKind, mode: u16, uid: u32, gid: u32) -> Result<(), String> {
        let mtime = self.mkfs_time;
        self.upsert(
            path,
            VfsNode {
                kind,
                mode: mode & 0o7777,
                uid,
                gid,
                uname: None,
                gname: None,
                mtime,
            },
        )
    }

    pub fn add_dir_simple(&mut self, path: &str, mode: u16, uid: u32, gid: u32) -> Result<(), String> {
        self.upsert_simple(path, NodeKind::Dir, mode, uid, gid)
    }

    pub fn add_file_simple(&mut self, path: &str, data: Vec<u8>, mode: u16, uid: u32, gid: u32) -> Result<(), String> {
        self.upsert_simple(path, NodeKind::File(data), mode, uid, gid)
    }

    pub fn add_symlink_simple(&mut self, path: &str, target: impl Into<String>, uid: u32, gid: u32) -> Result<(), String> {
        self.upsert_simple(path, NodeKind::Symlink(target.into()), 0o777, uid, gid)
    }

    pub fn read_file(&self, raw_path: &str) -> Option<&[u8]> {
        let resolved = self.resolve_existing_path(raw_path)?;
        match self.nodes.get(&resolved)?.kind {
            NodeKind::File(ref data) => Some(data.as_slice()),
            _ => None,
        }
    }
}

/// Verify and ingest an Alpine v2 `.apk` (2- or 3-member gzip) into `SqfsBuilder`.
///
/// Enforces:
/// 1. Control member raw compressed SHA-1 === `expected_ctrl_sha1` (mandatory 20 B from signed APKINDEX `C:Q1...`).
/// 2. Data member raw compressed SHA-256 === `.PKGINFO datahash`.
///
/// Returns `/lib/apk/db/installed` inventory lines (`F:`/`M:`/`R:`/`a:`/`Z:`).
pub fn add_verified_apk(
    builder: &mut SqfsBuilder,
    apk_bytes: &[u8],
    expected_ctrl_sha1: &[u8; 20],
) -> Result<String, String> {
    if apk_bytes.is_empty() {
        return Err("APK archive buffer is empty".to_string());
    }
    let members = split_gzip_members(apk_bytes, 256 * 1024 * 1024)?;
    let (ctrl_member, data_member) = match members.len() {
        3 => (&members[1], &members[2]),
        2 => (&members[0], &members[1]),
        n => return Err(format!("unexpected APK gzip member count {n} (expected 2 or 3)")),
    };

    // 1. Verify raw compressed control member SHA-1 against APKINDEX C:Q1...
    let actual_ctrl_sha1: [u8; 20] = Sha1::digest(&apk_bytes[ctrl_member.raw_start..ctrl_member.raw_end]).into();
    if &actual_ctrl_sha1 != expected_ctrl_sha1 {
        return Err(format!(
            "APK control stream SHA-1 mismatch (got {}, expected {})",
            hex::encode(actual_ctrl_sha1),
            hex::encode(expected_ctrl_sha1),
        ));
    }

    // 2. Parse .PKGINFO -> mandatory datahash
    let expected_datahash = parse_tar(&ctrl_member.data)?
        .iter()
        .find(|e| normalize_path(&e.path) == ".PKGINFO")
        .and_then(|e| parse_pkginfo_datahash(&e.data))
        .ok_or_else(|| "APK control tar missing .PKGINFO datahash".to_string())?;

    // 3. Verify raw compressed data member SHA-256 against .PKGINFO datahash
    let actual_data_sha256 = crate::sha256_hex(&apk_bytes[data_member.raw_start..data_member.raw_end]);
    if actual_data_sha256 != expected_datahash {
        return Err(format!(
            "APK data stream SHA-256 mismatch (got {}, expected {})",
            &actual_data_sha256[..16],
            &expected_datahash[..16.min(expected_datahash.len())]
        ));
    }

    // 4. Parse data tar and merge into VFS
    let mut installed_lines = String::new();
    let mut current_dir: Option<String> = None;

    for entry in parse_tar(&data_member.data)? {
        let norm = normalize_path(&entry.path);
        if norm.is_empty()
            || (!norm.contains('/')
                && (norm.starts_with(".PKGINFO")
                    || norm.starts_with(".SIGN.")
                    || norm.starts_with(".pre-")
                    || norm.starts_with(".post-")
                    || norm == ".trigger"))
        {
            continue;
        }

        let mode = (entry.mode & 0o7777) as u16;
        let (kind, node_mode) = match entry.typeflag {
            b'5' => {
                installed_lines.push_str(&format!("F:{norm}\n"));
                if entry.uid != 0 || entry.gid != 0 || mode != 0o755 {
                    installed_lines.push_str(&format!("M:{}:{}:{mode:o}\n", entry.uid, entry.gid));
                }
                current_dir = Some(norm.clone());
                (NodeKind::Dir, mode)
            }
            b'0' | b'1' | b'2' => {
                let parent = norm.rsplit_once('/').map(|(p, _)| p).unwrap_or("");
                let fname = norm.rsplit('/').next().unwrap_or(&norm);
                if current_dir.as_deref() != Some(parent) {
                    installed_lines.push_str(&format!("F:{parent}\n"));
                    current_dir = Some(parent.to_string());
                }
                installed_lines.push_str(&format!("R:{fname}\n"));
                match entry.typeflag {
                    b'0' => {
                        if entry.uid != 0 || entry.gid != 0 || mode != 0o644 {
                            installed_lines.push_str(&format!("a:{}:{}:{mode:o}\n", entry.uid, entry.gid));
                        }
                        let q1 = base64::engine::general_purpose::STANDARD.encode(Sha1::digest(&entry.data));
                        installed_lines.push_str(&format!("Z:Q1{q1}\n"));
                        (NodeKind::File(entry.data), mode)
                    }
                    b'2' => {
                        let q1 = base64::engine::general_purpose::STANDARD
                            .encode(Sha1::digest(entry.linkpath.as_bytes()));
                        installed_lines.push_str(&format!("Z:Q1{q1}\n"));
                        (NodeKind::Symlink(entry.linkpath), 0o777)
                    }
                    _ => (NodeKind::Hardlink(normalize_path(&entry.linkpath)), mode),
                }
            }
            b'3' => (NodeKind::ChrDev { major: entry.devmajor, minor: entry.devminor }, mode),
            b'4' => (NodeKind::BlkDev { major: entry.devmajor, minor: entry.devminor }, mode),
            b'6' => (NodeKind::Fifo, mode),
            _ => continue,
        };

        let mtime = builder.mkfs_time;
        builder.upsert(
            &norm,
            VfsNode {
                kind,
                mode: node_mode,
                uid: entry.uid,
                gid: entry.gid,
                uname: (!entry.uname.is_empty()).then_some(entry.uname),
                gname: (!entry.gname.is_empty()).then_some(entry.gname),
                mtime,
            },
        )?;
    }

    Ok(installed_lines)
}
