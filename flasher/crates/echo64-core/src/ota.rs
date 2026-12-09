// SPDX-License-Identifier: GPL-2.0-only
//! Streaming 8349 stock firmware archive extractor (ZIP STORE + CrAU v2 payload.bin).
//!
//! Supports BOTH local `.bin` files (`FileByteSource`) AND direct HTTP `Range:` slicing
//! (`HttpRangeByteSource`, reading only ~1.5 MiB out of the 129 MiB archive!).
//! Per Opus P1-3: strictly verifies HTTP `206 Partial Content` + `Content-Range`; if a server
//! ignores `Range` and replies `200 OK`, saves the full body to `fallback_path` and reads locally.

use std::fs::{self, File};
use std::io::{Read, Seek, SeekFrom};
use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};

use crate::boards::{BoardName, StockOtaSpec};
use crate::sha256_hex;
use crate::sqfs::xz_decompress;

const ZIP_EOCD_SIG: u32 = 0x0605_4b50;
const ZIP_CD_SIG: u32 = 0x0201_4b50;
const ZIP_LFH_SIG: u32 = 0x0403_4b50;
const CRAU_MAGIC: &[u8; 4] = b"CrAU";

const OP_REPLACE: u32 = 0;
const OP_ZERO: u32 = 6;
const OP_REPLACE_XZ: u32 = 8;
const OP_REPLACE_ZSTD: u32 = 14;

pub trait ByteSource {
    fn total_len(&self) -> u64;
    fn read_range(&self, start: u64, len: usize) -> Result<Vec<u8>, String>;
    fn bytes_read(&self) -> u64;
}

pub struct FileByteSource {
    path: std::path::PathBuf,
    len: u64,
    read_counter: AtomicU64,
}

impl FileByteSource {
    pub fn open(path: &Path) -> Result<Self, String> {
        let meta = fs::metadata(path).map_err(|e| format!("cannot stat {}: {e}", path.display()))?;
        Ok(Self {
            path: path.to_path_buf(),
            len: meta.len(),
            read_counter: AtomicU64::new(0),
        })
    }
}

impl ByteSource for FileByteSource {
    fn total_len(&self) -> u64 {
        self.len
    }

    fn read_range(&self, start: u64, len: usize) -> Result<Vec<u8>, String> {
        let end = start.saturating_add(len as u64);
        if end > self.len {
            return Err(format!(
                "file slice {start}..{end} exceeds size {}",
                self.len
            ));
        }
        let mut f = File::open(&self.path).map_err(|e| format!("open failed: {e}"))?;
        f.seek(SeekFrom::Start(start)).map_err(|e| format!("seek failed: {e}"))?;
        let mut buf = vec![0u8; len];
        f.read_exact(&mut buf).map_err(|e| format!("read failed: {e}"))?;
        self.read_counter.fetch_add(len as u64, Ordering::Relaxed);
        Ok(buf)
    }

    fn bytes_read(&self) -> u64 {
        self.read_counter.load(Ordering::Relaxed)
    }
}

pub struct HttpRangeByteSource {
    client: ureq::Agent,
    url: String,
    total_len: u64,
    read_counter: AtomicU64,
}

pub enum HttpSourceInit {
    Range(HttpRangeByteSource),
    /// Server ignored `Range` and returned `200 OK`; full file was saved to `fallback_path`.
    SavedFullFile(FileByteSource),
}

impl HttpRangeByteSource {
    /// Probe `url` with a 4-byte `Range: bytes=0-3` GET request.
    /// Strictly checks `206 Partial Content` + `Content-Range: bytes 0-3/<total>`.
    /// If server replies `200 OK`, streams the body to `fallback_path` and returns `SavedFullFile`.
    pub fn probe(
        client: ureq::Agent,
        url: &str,
        fallback_path: &Path,
    ) -> Result<HttpSourceInit, String> {
        let resp = client
            .get(url)
            .set("Range", "bytes=0-3")
            .call()
            .map_err(|e| format!("HTTP range probe failed for {url}: {e}"))?;

        let status = resp.status();
        if status == 206 {
            let cr = resp
                .header("content-range")
                .ok_or_else(|| "HTTP 206 missing Content-Range header".to_string())?;
            let total = parse_content_range_total(cr, 0, 3)?;
            let mut probe_buf = [0u8; 4];
            resp.into_reader()
                .read_exact(&mut probe_buf)
                .map_err(|e| format!("probe read failed: {e}"))?;
            return Ok(HttpSourceInit::Range(Self {
                client,
                url: url.to_string(),
                total_len: total,
                read_counter: AtomicU64::new(4),
            }));
        }

        if status == 200 {
            if let Some(parent) = fallback_path.parent() {
                fs::create_dir_all(parent).map_err(|e| format!("mkdir failed: {e}"))?;
            }
            let tmp = fallback_path.with_extension("bin.tmp");
            let mut file = File::create(&tmp).map_err(|e| format!("create tmp failed: {e}"))?;
            let mut reader = resp.into_reader();
            std::io::copy(&mut reader, &mut file).map_err(|e| format!("download failed: {e}"))?;
            file.sync_all().map_err(|e| format!("fsync failed: {e}"))?;
            fs::rename(&tmp, fallback_path).map_err(|e| format!("rename failed: {e}"))?;
            return Ok(HttpSourceInit::SavedFullFile(FileByteSource::open(fallback_path)?));
        }

        Err(format!("HTTP {status} fetching {url}"))
    }
}

fn parse_content_range_total(header: &str, expected_start: u64, expected_end: u64) -> Result<u64, String> {
    // Expected: "bytes <start>-<end>/<total>"
    let rest = header
        .trim()
        .strip_prefix("bytes ")
        .ok_or_else(|| format!("unexpected Content-Range '{header}'"))?;
    let (range_part, total_part) = rest
        .split_once('/')
        .ok_or_else(|| format!("malformed Content-Range '{header}'"))?;
    let (s_str, e_str) = range_part
        .split_once('-')
        .ok_or_else(|| format!("malformed Content-Range span '{header}'"))?;
    let s: u64 = s_str.parse().map_err(|_| format!("invalid range start '{header}'"))?;
    let e: u64 = e_str.parse().map_err(|_| format!("invalid range end '{header}'"))?;
    let total: u64 = total_part.parse().map_err(|_| format!("invalid total '{header}'"))?;
    if s != expected_start || e != expected_end {
        return Err(format!(
            "Content-Range mismatch: got {s}-{e}, expected {expected_start}-{expected_end}"
        ));
    }
    Ok(total)
}

impl ByteSource for HttpRangeByteSource {
    fn total_len(&self) -> u64 {
        self.total_len
    }

    fn read_range(&self, start: u64, len: usize) -> Result<Vec<u8>, String> {
        if len == 0 {
            return Ok(Vec::new());
        }
        let end = start + (len as u64) - 1;
        if end >= self.total_len {
            return Err(format!("HTTP range {start}-{end} exceeds {}", self.total_len));
        }
        let resp = self
            .client
            .get(&self.url)
            .set("Range", &format!("bytes={start}-{end}"))
            .call()
            .map_err(|e| format!("HTTP range read failed: {e}"))?;
        if resp.status() != 206 {
            return Err(format!(
                "server returned HTTP {} instead of 206 Partial Content for range {start}-{end}",
                resp.status()
            ));
        }
        let cr = resp
            .header("content-range")
            .ok_or_else(|| "HTTP 206 missing Content-Range".to_string())?;
        parse_content_range_total(cr, start, end)?;
        let mut body = Vec::with_capacity(len);
        resp.into_reader()
            .take((len as u64) + 1)
            .read_to_end(&mut body)
            .map_err(|e| format!("HTTP body read failed: {e}"))?;
        if body.len() != len {
            return Err(format!(
                "HTTP range length mismatch: got {} B, expected {len} B",
                body.len()
            ));
        }
        self.read_counter.fetch_add(len as u64, Ordering::Relaxed);
        Ok(body)
    }

    fn bytes_read(&self) -> u64 {
        self.read_counter.load(Ordering::Relaxed)
    }
}

fn le16(b: &[u8], off: usize) -> u16 {
    u16::from_le_bytes([b[off], b[off + 1]])
}
fn le32(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}
fn be32(b: &[u8], off: usize) -> u32 {
    u32::from_be_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}
fn be64(b: &[u8], off: usize) -> u64 {
    u64::from_be_bytes([
        b[off], b[off + 1], b[off + 2], b[off + 3], b[off + 4], b[off + 5], b[off + 6], b[off + 7],
    ])
}

fn locate_zip_store_entry(src: &dyn ByteSource, entry_name: &str) -> Result<(u64, u64), String> {
    let total = src.total_len();
    let tail_len = total.min(65_557) as usize;
    let tail_start = total - tail_len as u64;
    let tail = src.read_range(tail_start, tail_len)?;

    let mut eocd_off = None;
    for i in (0..=tail.len().saturating_sub(22)).rev() {
        if le32(&tail, i) == ZIP_EOCD_SIG {
            eocd_off = Some(i);
            break;
        }
    }
    let eocd_off = eocd_off.ok_or_else(|| "not a valid ZIP archive (EOCD not found)".to_string())?;
    let cd_size = le32(&tail, eocd_off + 12) as usize;
    let cd_offset = le32(&tail, eocd_off + 16) as u64;

    let cd = src.read_range(cd_offset, cd_size)?;
    let mut pos = 0usize;
    while pos + 46 <= cd.len() {
        if le32(&cd, pos) != ZIP_CD_SIG {
            break;
        }
        let method = le16(&cd, pos + 10);
        let comp_size = le32(&cd, pos + 20) as u64;
        let name_len = le16(&cd, pos + 28) as usize;
        let extra_len = le16(&cd, pos + 30) as usize;
        let comment_len = le16(&cd, pos + 32) as usize;
        let lfh_off = le32(&cd, pos + 42) as u64;
        let name_end = pos
            .checked_add(46)
            .and_then(|p| p.checked_add(name_len))
            .ok_or_else(|| "ZIP central directory name length overflow".to_string())?;
        let next_pos = name_end
            .checked_add(extra_len)
            .and_then(|p| p.checked_add(comment_len))
            .ok_or_else(|| "ZIP central directory entry length overflow".to_string())?;
        if next_pos > cd.len() {
            return Err("ZIP central directory entry truncated".to_string());
        }
        let name = String::from_utf8_lossy(&cd[pos + 46..name_end]);

        if name == entry_name {
            if method != 0 {
                return Err(format!(
                    "ZIP entry '{entry_name}' uses compression method {method} (expected STORE=0)"
                ));
            }
            // Read Local File Header to get exact extra_len (handles zipalign padding!)
            let lfh = src.read_range(lfh_off, 30)?;
            if le32(&lfh, 0) != ZIP_LFH_SIG {
                return Err(format!("invalid ZIP LFH for '{entry_name}'"));
            }
            let lfh_name_len = le16(&lfh, 26) as u64;
            let lfh_extra_len = le16(&lfh, 28) as u64;
            let data_off = lfh_off + 30 + lfh_name_len + lfh_extra_len;
            return Ok((data_off, comp_size));
        }
        pos = next_pos;
    }

    Err(format!("ZIP archive does not contain '{entry_name}'"))
}

// --- Minimal CrAU v2 Protobuf Manifest Decoder (AOSP update_metadata.proto) ---

fn read_varint(buf: &[u8], pos: &mut usize) -> Result<u64, String> {
    let mut val = 0u64;
    let mut shift = 0u32;
    for _ in 0..10 {
        if *pos >= buf.len() {
            return Err("protobuf truncated varint".to_string());
        }
        let b = buf[*pos];
        *pos += 1;
        val |= ((b & 0x7f) as u64) << shift;
        if b & 0x80 == 0 {
            return Ok(val);
        }
        shift += 7;
    }
    Err("protobuf varint too long".to_string())
}

fn read_pb_bytes<'a>(buf: &'a [u8], pos: &mut usize) -> Result<&'a [u8], String> {
    let len = usize::try_from(read_varint(buf, pos)?)
        .map_err(|_| "protobuf length overflow".to_string())?;
    let end = pos
        .checked_add(len)
        .filter(|&e| e <= buf.len())
        .ok_or_else(|| "protobuf field out of bounds".to_string())?;
    let slice = &buf[*pos..end];
    *pos = end;
    Ok(slice)
}

fn skip_pb_field(buf: &[u8], pos: &mut usize, wire_type: u64) -> Result<(), String> {
    match wire_type {
        0 => {
            read_varint(buf, pos)?;
            return Ok(());
        }
        1 => *pos = pos.checked_add(8).ok_or("protobuf offset overflow")?,
        2 => {
            read_pb_bytes(buf, pos)?;
            return Ok(());
        }
        5 => *pos = pos.checked_add(4).ok_or("protobuf offset overflow")?,
        other => return Err(format!("unknown protobuf wire type {other}")),
    }
    if *pos > buf.len() {
        return Err("protobuf field out of bounds".to_string());
    }
    Ok(())
}

fn for_each_pb_field(
    buf: &[u8],
    mut f: impl FnMut(u64, u64, &[u8], &mut usize) -> Result<bool, String>,
) -> Result<(), String> {
    let mut pos = 0;
    while pos < buf.len() {
        let tag = read_varint(buf, &mut pos)?;
        let (field, wt) = (tag >> 3, tag & 7);
        if !f(field, wt, buf, &mut pos)? {
            skip_pb_field(buf, &mut pos, wt)?;
        }
    }
    Ok(())
}

#[derive(Debug, Default)]
struct Extent {
    start_block: u64,
    num_blocks: u64,
}

#[derive(Debug, Default)]
struct InstallOp {
    op_type: u32,
    data_offset: u64,
    data_length: u64,
    dst_extents: Vec<Extent>,
}

#[derive(Debug, Default)]
struct PartitionUpdate {
    name: String,
    new_size: u64,
    ops: Vec<InstallOp>,
}

struct CrauManifest {
    block_size: usize,
    partitions: Vec<PartitionUpdate>,
}

fn parse_extent(buf: &[u8]) -> Result<Extent, String> {
    let mut ext = Extent::default();
    for_each_pb_field(buf, |field, wt, b, pos| {
        match (field, wt) {
            (1, 0) => ext.start_block = read_varint(b, pos)?,
            (2, 0) => ext.num_blocks = read_varint(b, pos)?,
            _ => return Ok(false),
        }
        Ok(true)
    })?;
    Ok(ext)
}

fn parse_install_op(buf: &[u8]) -> Result<InstallOp, String> {
    let mut op = InstallOp::default();
    for_each_pb_field(buf, |field, wt, b, pos| {
        match (field, wt) {
            (1, 0) => op.op_type = read_varint(b, pos)? as u32,
            (2, 0) => op.data_offset = read_varint(b, pos)?,
            (3, 0) => op.data_length = read_varint(b, pos)?,
            (6, 2) => op.dst_extents.push(parse_extent(read_pb_bytes(b, pos)?)?),
            _ => return Ok(false),
        }
        Ok(true)
    })?;
    Ok(op)
}

fn parse_partition_update(buf: &[u8]) -> Result<PartitionUpdate, String> {
    let mut part = PartitionUpdate::default();
    for_each_pb_field(buf, |field, wt, b, pos| {
        match (field, wt) {
            (1, 2) => part.name = String::from_utf8_lossy(read_pb_bytes(b, pos)?).into_owned(),
            (7, 2) => {
                let info = read_pb_bytes(b, pos)?;
                for_each_pb_field(info, |f2, w2, b2, p2| {
                    if (f2, w2) == (1, 0) {
                        part.new_size = read_varint(b2, p2)?;
                        return Ok(true);
                    }
                    Ok(false)
                })?;
            }
            (8, 2) => part.ops.push(parse_install_op(read_pb_bytes(b, pos)?)?),
            _ => return Ok(false),
        }
        Ok(true)
    })?;
    Ok(part)
}

fn parse_crau_manifest(buf: &[u8]) -> Result<CrauManifest, String> {
    let mut block_size = 4096usize;
    let mut partitions = Vec::new();
    for_each_pb_field(buf, |field, wt, b, pos| {
        match (field, wt) {
            (3, 0) => block_size = read_varint(b, pos)? as usize,
            (13, 2) => partitions.push(parse_partition_update(read_pb_bytes(b, pos)?)?),
            _ => return Ok(false),
        }
        Ok(true)
    })?;
    Ok(CrauManifest { block_size, partitions })
}

fn extract_partition(
    src: &dyn ByteSource,
    data_base: u64,
    block_size: usize,
    part: &PartitionUpdate,
) -> Result<Vec<u8>, String> {
    let out_size: usize = if part.new_size > 0 {
        usize::try_from(part.new_size)
            .map_err(|_| format!("partition '{}' size overflow", part.name))?
    } else {
        let mut max_end = 0u64;
        for op in &part.ops {
            for e in &op.dst_extents {
                let end_blk = e
                    .start_block
                    .checked_add(e.num_blocks)
                    .ok_or_else(|| format!("partition '{}' extent block overflow", part.name))?;
                let end_bytes = end_blk
                    .checked_mul(block_size as u64)
                    .ok_or_else(|| format!("partition '{}' extent byte overflow", part.name))?;
                max_end = max_end.max(end_bytes);
            }
        }
        usize::try_from(max_end)
            .map_err(|_| format!("partition '{}' computed size overflow", part.name))?
    };
    if out_size > 32 * 1024 * 1024 {
        return Err(format!("partition '{}' too large ({out_size} B)", part.name));
    }
    let mut out = vec![0u8; out_size];
    for op in &part.ops {
        if op.op_type == OP_ZERO {
            continue;
        }
        let raw = src.read_range(data_base + op.data_offset, op.data_length as usize)?;
        let decomp = match op.op_type {
            OP_REPLACE => raw,
            OP_REPLACE_XZ => xz_decompress(&raw, 32 * 1024 * 1024)?,
            OP_REPLACE_ZSTD => zstd::stream::decode_all(raw.as_slice())
                .map_err(|e| format!("zstd op decode failed: {e}"))?,
            other => {
                return Err(format!("unsupported CrAU op type {other} in partition '{}'", part.name));
            }
        };
        let mut src_pos = 0usize;
        for ext in &op.dst_extents {
            let dst_off = usize::try_from(ext.start_block)
                .ok()
                .and_then(|b| b.checked_mul(block_size))
                .ok_or_else(|| format!("partition '{}' dst_off overflow", part.name))?;
            let dst_len = usize::try_from(ext.num_blocks)
                .ok()
                .and_then(|b| b.checked_mul(block_size))
                .ok_or_else(|| format!("partition '{}' dst_len overflow", part.name))?;
            let need = dst_len.min(out_size.saturating_sub(dst_off));
            if src_pos.saturating_add(need) > decomp.len() {
                return Err(format!(
                    "partition '{}' CrAU operation truncated: decompressed {} B, needed {} B",
                    part.name,
                    decomp.len(),
                    src_pos + need
                ));
            }
            if need > 0 {
                out[dst_off..dst_off + need].copy_from_slice(&decomp[src_pos..src_pos + need]);
            }
            src_pos += dst_len;
        }
    }
    Ok(out)
}

#[derive(Debug, Clone)]
pub struct ExtractedOtaImages {
    pub board: BoardName,
    pub uboot_img: Vec<u8>,
    pub tee_img: Vec<u8>,
    pub bl2_code: Vec<u8>,
    pub bytes_read: u64,
}

fn check_digest(label: &str, bytes: &[u8], expected: &str, other_spec: &StockOtaSpec) -> Result<(), String> {
    let actual = sha256_hex(bytes);
    if actual != expected {
        if actual == other_spec.uboot_sha256 || actual == other_spec.tee_sha256 {
            return Err(format!(
                "wrong board firmware archive! That file belongs to {}, not the selected board",
                other_spec.board
            ));
        }
        return Err(format!(
            "{label} SHA-256 mismatch (got {}, expected {})",
            &actual[..16],
            &expected[..16]
        ));
    }
    Ok(())
}

/// Stream-extract and SHA-256 verify `uboot`, `tee1`, and `bl2` (`brhgptlk_0`) from an 8349 archive.
pub fn extract_stock_8349_ota(
    src: &dyn ByteSource,
    board: BoardName,
    mut on_stage: impl FnMut(&str),
) -> Result<ExtractedOtaImages, String> {
    let spec = board.ota_spec();
    let other_board = match board {
        BoardName::Cannoli => BoardName::Churro,
        BoardName::Churro => BoardName::Cannoli,
    };
    let other_spec = other_board.ota_spec();

    on_stage("Locating payload.bin inside ZIP archive...");
    let (payload_off, _payload_size) = locate_zip_store_entry(src, "payload.bin")?;

    on_stage("Reading CrAU v2 manifest header...");
    let hdr = src.read_range(payload_off, 24)?;
    if &hdr[0..4] != CRAU_MAGIC {
        return Err("payload.bin missing CrAU magic".to_string());
    }
    let version = be64(&hdr, 4);
    if version != 2 {
        return Err(format!("unsupported CrAU version {version} (expected 2)"));
    }
    let manifest_size = be64(&hdr, 12) as usize;
    let meta_sig_size = be32(&hdr, 20) as usize;
    if manifest_size > 16 * 1024 * 1024 {
        return Err(format!("CrAU manifest too large ({manifest_size} B)"));
    }

    let manifest_bytes = src.read_range(payload_off + 24, manifest_size)?;
    let manifest = parse_crau_manifest(&manifest_bytes)?;
    let data_base = payload_off + 24 + manifest_size as u64 + meta_sig_size as u64;

    let find_part = |names: &[&str]| -> Result<&PartitionUpdate, String> {
        manifest
            .partitions
            .iter()
            .find(|p| names.contains(&p.name.as_str()))
            .ok_or_else(|| format!("8349 manifest missing partition {:?}", names))
    };

    on_stage("Extracting stock uboot, TEE, and BL2...");
    let uboot_part = find_part(&["uboot_a", "uboot"])?;
    let tee_part = find_part(&["tee1", "tee"])?;
    let bl2_part = find_part(&["brhgptlk_0", "preloader"])?;

    let uboot_img = extract_partition(src, data_base, manifest.block_size, uboot_part)?;
    let tee_img = extract_partition(src, data_base, manifest.block_size, tee_part)?;
    let bl2_raw = extract_partition(src, data_base, manifest.block_size, bl2_part)?;

    on_stage("Verifying SHA-256 digests against build 8349...");
    check_digest("uboot", &uboot_img, spec.uboot_sha256, other_spec)?;
    check_digest("tee1", &tee_img, spec.tee_sha256, other_spec)?;
    if bl2_raw.len() < spec.bl2_offset + spec.bl2_length {
        return Err(format!(
            "BL2 partition ({} B) shorter than expected slice",
            bl2_raw.len()
        ));
    }
    let bl2_code = bl2_raw[spec.bl2_offset..spec.bl2_offset + spec.bl2_length].to_vec();
    check_digest("bl2", &bl2_code, spec.bl2_sha256, other_spec)?;

    Ok(ExtractedOtaImages {
        board,
        uboot_img,
        tee_img,
        bl2_code,
        bytes_read: src.bytes_read(),
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn truncated_crau_manifest_returns_error_not_panic() {
        // Field 13 (PartitionUpdate), wire type 2 (length-delimited), claiming 999 bytes
        let malformed = [((13 << 3) | 2) as u8, 0xe7, 0x07, 0x00];
        assert!(parse_crau_manifest(&malformed).is_err());
        assert_eq!(parse_content_range_total("bytes 0-3/12345", 0, 3).unwrap(), 12345);
        assert!(parse_content_range_total("bytes 0-4/12345", 0, 3).is_err());
    }
}
