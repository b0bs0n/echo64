// SPDX-License-Identifier: GPL-2.0-only
//! 8349 bootloader preparation: FIT shadowing plus BL2 RSA-PSS verification.
//!
//! Rust port of `web/src/core/ota-uboot-prep.ts` so a single official 8349 firmware archive is
//! enough to build a dual-slot unlocked `uboot_a.img` and a RAM fastboot loader. Zero vendor bytes
//! live in this repository: every input byte comes from the archive the user selected.
//!
//! Pipeline: verify stock payload -> apply the Vol+ slot selector hook -> enable the button I2C
//! controller inside the embedded U-Boot device tree -> shadow the FIT so the BL2 signature still
//! covers the original nodes -> canonicalize (unlock + RAM fastboot environment) -> re-verify
//! RSA-PSS on both outputs.

use std::collections::{HashMap, HashSet};

use rsa::BigUint;
use sha2::{Digest, Sha256};

use crate::boards::{
    boards_data, BoardName, ENV_BOOTDELAY_OLD, ENV_MTK_BOOT_OLD, PAYLOAD_OFF, UBOOT_SIZE,
    UNLOCK_POFF,
};
use crate::fdt::{parse_fdt_tree, patch_embedded_uboot_dtb, EmbeddedDtbI2cPatch};
use crate::ota::ExtractedOtaImages;
use crate::uboot::{canonicalize_uboot, CanonicalUbootResult, CanonicalizeOptions};

const FDT_MAGIC: u32 = 0xd00d_feed;
const FDT_BEGIN_NODE: u32 = 1;
const FDT_END_NODE: u32 = 2;
const FDT_PROP: u32 = 3;
const FDT_NOP: u32 = 4;
const FDT_END: u32 = 9;

const IMAGE_NODE: &str = "/images/kernel-1";
const IMAGE_HASH_NODE: &str = "/images/kernel-1/hash-1";
const ARCHIVE_IMAGE_NODE: &str = "/images/archive/kernel-1";
const SIG_NODE: &str = "/configurations/conf-1/signature-1";
const KEY_NODE: &str = "/signature/key-fit";
const PSS_TRAILER: u8 = 0xbc;
const SELECTED: u32 = 2;

/// Lowest payload offset scanned for the embedded U-Boot device tree (skips code/data false positives).
const EMBEDDED_DTB_MIN_OFFSET: usize = 900_000;

fn read_be32(buf: &[u8], off: usize) -> Result<u32, String> {
    let end = off
        .checked_add(4)
        .ok_or_else(|| format!("FIT truncated u32 at 0x{off:x}"))?;
    if end > buf.len() {
        return Err(format!("FIT truncated u32 at 0x{off:x}"));
    }
    Ok(u32::from_be_bytes([buf[off], buf[off + 1], buf[off + 2], buf[off + 3]]))
}

fn write_be32(buf: &mut [u8], off: usize, value: u32) -> Result<(), String> {
    let end = off
        .checked_add(4)
        .ok_or_else(|| format!("FIT truncated u32 at 0x{off:x}"))?;
    if end > buf.len() {
        return Err(format!("FIT truncated u32 at 0x{off:x}"));
    }
    buf[off..end].copy_from_slice(&value.to_be_bytes());
    Ok(())
}

fn index_of_nul(buf: &[u8], start: usize, max_end: usize) -> Result<usize, String> {
    let end = max_end.min(buf.len());
    if start <= end {
        if let Some(rel) = buf[start..end].iter().position(|&b| b == 0) {
            return Ok(start + rel);
        }
    }
    Err(format!("FIT unterminated string at 0x{start:x}"))
}

fn index_of_bytes(haystack: &[u8], needle: &[u8], from: usize) -> Option<usize> {
    if needle.is_empty() {
        return Some(from);
    }
    if from >= haystack.len() {
        return None;
    }
    haystack[from..]
        .windows(needle.len())
        .position(|w| w == needle)
        .map(|rel| from + rel)
}

fn replace_all_bytes(haystack: &[u8], needle: &[u8], replacement: &[u8]) -> Vec<u8> {
    if needle.is_empty() {
        return haystack.to_vec();
    }
    let mut out = Vec::with_capacity(haystack.len());
    let mut from = 0usize;
    while let Some(at) = index_of_bytes(haystack, needle, from) {
        out.extend_from_slice(&haystack[from..at]);
        out.extend_from_slice(replacement);
        from = at + needle.len();
    }
    out.extend_from_slice(&haystack[from.min(haystack.len())..]);
    out
}

/// One token of a FIT structure section, in document order.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FitEvent {
    pub tag: u32,
    /// Struct-section offset of the token.
    pub start: usize,
    /// Struct-section offset just past the padded token.
    pub end: usize,
    pub path: String,
    pub name: Option<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct FitPropSpan {
    /// Struct-section offset of the FDT_PROP token.
    pub start: usize,
    /// Struct-section offset just past the padded property token.
    pub end: usize,
    /// Struct-section offset of the first value byte.
    pub value_start: usize,
    pub size: usize,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct FitNodeSpan {
    pub start: usize,
    pub end: usize,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FitPropEdit {
    pub raw: Vec<u8>,
    pub start: usize,
    pub end: usize,
}

/// Event-based FDT reader for FIT images.
///
/// Keeps the ordered token stream (needed to reproduce U-Boot's signed-region walk), a node
/// path -> span map, and a (path, name) -> property span map.
#[derive(Debug, Clone)]
pub struct FitDoc {
    pub data: Vec<u8>,
    pub total: usize,
    pub off_struct: usize,
    pub off_strings: usize,
    pub size_strings: usize,
    pub size_struct: usize,
    pub events: Vec<FitEvent>,
    pub nodes: HashMap<String, FitNodeSpan>,
    props: HashMap<(String, String), FitPropSpan>,
}

impl FitDoc {
    pub fn new(data: &[u8]) -> Result<Self, String> {
        if data.len() < 40 {
            return Err("FIT truncated (< 40 B header)".to_string());
        }
        let magic = read_be32(data, 0)?;
        let total = read_be32(data, 4)? as usize;
        let off_struct = read_be32(data, 8)? as usize;
        let off_strings = read_be32(data, 12)? as usize;
        let size_strings = read_be32(data, 32)? as usize;
        let size_struct = read_be32(data, 36)? as usize;

        if magic != FDT_MAGIC || total > data.len() {
            return Err("Invalid FIT header".to_string());
        }
        let struct_end = off_struct
            .checked_add(size_struct)
            .ok_or_else(|| "Invalid FIT section layout".to_string())?;
        let strings_end = off_strings
            .checked_add(size_strings)
            .ok_or_else(|| "Invalid FIT section layout".to_string())?;
        if off_struct < 40 || struct_end > data.len() || strings_end > data.len() {
            return Err("Invalid FIT section layout".to_string());
        }

        let mut doc = FitDoc {
            data: data.to_vec(),
            total,
            off_struct,
            off_strings,
            size_strings,
            size_struct,
            events: Vec::new(),
            nodes: HashMap::new(),
            props: HashMap::new(),
        };
        doc.parse()?;
        Ok(doc)
    }

    /// The structure section (`off_dt_struct .. off_dt_struct + size_dt_struct`).
    pub fn struct_bytes(&self) -> &[u8] {
        &self.data[self.off_struct..self.off_struct + self.size_struct]
    }

    /// The strings table (`off_dt_strings .. off_dt_strings + size_dt_strings`).
    pub fn strings_bytes(&self) -> &[u8] {
        &self.data[self.off_strings..self.off_strings + self.size_strings]
    }

    fn parse(&mut self) -> Result<(), String> {
        let s = self.struct_bytes().to_vec();
        let strings = self.strings_bytes().to_vec();

        let mut events: Vec<FitEvent> = Vec::new();
        let mut nodes: HashMap<String, FitNodeSpan> = HashMap::new();
        let mut props: HashMap<(String, String), FitPropSpan> = HashMap::new();
        let mut stack: Vec<(String, usize)> = Vec::new();
        let mut names: Vec<String> = Vec::new();
        let mut i = 0usize;

        while i < s.len() {
            let start = i;
            if i + 4 > s.len() {
                return Err(format!("FIT truncated token at 0x{start:x}"));
            }
            let tag = read_be32(&s, i)?;
            i += 4;

            if tag == FDT_BEGIN_NODE {
                let nul = index_of_nul(&s, i, s.len())?;
                let name = String::from_utf8_lossy(&s[i..nul]).into_owned();
                i = (nul + 4) & !3;
                names.push(name);
                let path = format!("/{}", names[1..].join("/"));
                stack.push((path.clone(), start));
                events.push(FitEvent {
                    tag,
                    start,
                    end: i,
                    path,
                    name: None,
                });
            } else if tag == FDT_END_NODE {
                let Some((path, node_start)) = stack.pop() else {
                    return Err(format!("FIT unexpected END_NODE at 0x{start:x}"));
                };
                nodes.insert(
                    path.clone(),
                    FitNodeSpan {
                        start: node_start,
                        end: i,
                    },
                );
                names.pop();
                events.push(FitEvent {
                    tag,
                    start,
                    end: i,
                    path,
                    name: None,
                });
            } else if tag == FDT_PROP {
                if i + 8 > s.len() {
                    return Err(format!("FIT truncated property header at 0x{start:x}"));
                }
                let size = read_be32(&s, i)? as usize;
                let nameoff = read_be32(&s, i + 4)? as usize;
                i += 8;
                let nul = index_of_nul(&strings, nameoff, strings.len())?;
                let name = String::from_utf8_lossy(&strings[nameoff..nul]).into_owned();
                let value_start = i;
                let padded = (i + size + 3) & !3;
                if padded > s.len() {
                    return Err(format!("FIT property {name} exceeds the struct section"));
                }
                i = padded;
                let Some((path, _)) = stack.last() else {
                    return Err(format!("FIT property {name} outside of any node"));
                };
                let path = path.clone();
                props.insert(
                    (path.clone(), name.clone()),
                    FitPropSpan {
                        start,
                        end: i,
                        value_start,
                        size,
                    },
                );
                events.push(FitEvent {
                    tag,
                    start,
                    end: i,
                    path,
                    name: Some(name),
                });
            } else if tag == FDT_NOP || tag == FDT_END {
                let path = stack.last().map(|(p, _)| p.clone()).unwrap_or_default();
                events.push(FitEvent {
                    tag,
                    start,
                    end: i,
                    path,
                    name: None,
                });
                if tag == FDT_END {
                    break;
                }
            } else {
                return Err(format!("FIT invalid token {tag} at 0x{start:x}"));
            }
        }

        if !stack.is_empty() || i != s.len() {
            return Err("Malformed FIT structure".to_string());
        }

        self.events = events;
        self.nodes = nodes;
        self.props = props;
        Ok(())
    }

    pub fn has_prop(&self, path: &str, name: &str) -> bool {
        self.props.contains_key(&(path.to_string(), name.to_string()))
    }

    pub fn prop_span(&self, path: &str, name: &str) -> Result<FitPropSpan, String> {
        self.props
            .get(&(path.to_string(), name.to_string()))
            .copied()
            .ok_or_else(|| format!("FIT missing property {path}/{name}"))
    }

    pub fn prop(&self, path: &str, name: &str) -> Result<&[u8], String> {
        let span = self.prop_span(path, name)?;
        Ok(&self.struct_bytes()[span.value_start..span.value_start + span.size])
    }

    /// Build a replacement property token (same name offset) plus the span it replaces.
    pub fn prop_replace(&self, path: &str, name: &str, value: &[u8]) -> Result<FitPropEdit, String> {
        let span = self.prop_span(path, name)?;
        let nameoff = read_be32(self.struct_bytes(), span.start + 8)?;
        let mut raw = vec![0u8; (12 + value.len() + 3) & !3];
        write_be32(&mut raw, 0, FDT_PROP)?;
        write_be32(&mut raw, 4, value.len() as u32)?;
        write_be32(&mut raw, 8, nameoff)?;
        raw[12..12 + value.len()].copy_from_slice(value);
        Ok(FitPropEdit {
            raw,
            start: span.start,
            end: span.end,
        })
    }

    /// Byte stream covered by a FIT configuration signature.
    ///
    /// Mirrors U-Boot's hashed-region walk: every node listed in `hashed-nodes` contributes its
    /// BEGIN_NODE token, its properties except `data`, the BEGIN_NODE tokens of direct children,
    /// and its END_NODE token, followed by the hashed slice of the strings table.
    pub fn signed_stream(&self, sig_path: &str) -> Result<Vec<u8>, String> {
        let hashed_nodes = self.prop(sig_path, "hashed-nodes")?;
        let included: HashSet<&[u8]> = hashed_nodes
            .split(|&b| b == 0)
            .filter(|x| !x.is_empty())
            .collect();
        if included.is_empty() {
            return Err("Empty FIT hashed-nodes".to_string());
        }

        let hashed_strings = self.prop(sig_path, "hashed-strings")?;
        if hashed_strings.len() != 8 {
            return Err("FIT hashed-strings must be two big-endian u32 values".to_string());
        }
        let str_start = read_be32(hashed_strings, 0)? as usize;
        let str_length = read_be32(hashed_strings, 4)? as usize;
        let strings = self.strings_bytes();
        let str_end = str_start
            .checked_add(str_length)
            .ok_or_else(|| "Invalid FIT hashed-strings range".to_string())?;
        if str_end > strings.len() {
            return Err("Invalid FIT hashed-strings range".to_string());
        }

        let s = self.struct_bytes();
        let mut pieces: Vec<u8> = Vec::new();
        let mut wants: Vec<u32> = Vec::new();
        let mut want: u32 = 0;
        let mut region_start: Option<usize> = None;

        for ev in &self.events {
            let mut stop_at = ev.end;
            let take: bool;

            if ev.tag == FDT_BEGIN_NODE {
                wants.push(want);
                if want == 1 {
                    stop_at = ev.start;
                }
                if included.contains(ev.path.as_bytes()) {
                    want = SELECTED;
                } else if want > 0 {
                    want -= 1;
                } else {
                    stop_at = ev.start;
                }
                take = want > 0;
            } else if ev.tag == FDT_END_NODE {
                take = want > 0;
                want = wants.pop().unwrap_or(0);
            } else if ev.tag == FDT_PROP {
                take = want >= SELECTED && ev.name.as_deref() != Some("data");
                stop_at = ev.start;
            } else if ev.tag == FDT_NOP {
                take = want >= SELECTED;
                stop_at = ev.start;
            } else {
                take = true;
            }

            if take && region_start.is_none() {
                region_start = Some(ev.start);
            }
            if !take {
                if let Some(from) = region_start.take() {
                    pieces.extend_from_slice(&s[from..stop_at]);
                }
            }
        }

        if let Some(from) = region_start {
            let last = self.events.last().map(|ev| ev.end).unwrap_or(s.len());
            pieces.extend_from_slice(&s[from..last]);
        }
        pieces.extend_from_slice(&strings[str_start..str_end]);
        Ok(pieces)
    }
}

struct StructEdit {
    start: usize,
    end: usize,
    value: Vec<u8>,
}

/// Splice edits into the struct section and refresh totalsize, off_dt_strings, and size_dt_struct.
fn rebuild_fit(fit: &FitDoc, edits: &[StructEdit]) -> Result<Vec<u8>, String> {
    let mut sorted: Vec<&StructEdit> = edits.iter().collect();
    sorted.sort_by_key(|e| e.start);
    for i in 1..sorted.len() {
        if sorted[i].start < sorted[i - 1].end {
            return Err("Overlapping FIT struct edits".to_string());
        }
    }

    let mut struct_len = fit.size_struct as i64;
    for e in &sorted {
        struct_len += e.value.len() as i64 - (e.end - e.start) as i64;
    }
    if struct_len < 0 {
        return Err("FIT struct section underflow".to_string());
    }
    let struct_len = struct_len as usize;

    let s = fit.struct_bytes();
    let mut structure: Vec<u8> = Vec::with_capacity(struct_len);
    let mut src_off = 0usize;
    for e in &sorted {
        structure.extend_from_slice(&s[src_off..e.start]);
        structure.extend_from_slice(&e.value);
        src_off = e.end;
    }
    structure.extend_from_slice(&s[src_off..]);

    let shift = struct_len as i64 - fit.size_struct as i64;
    let mut header = fit.data[..fit.off_struct].to_vec();
    write_be32(&mut header, 4, (fit.total as i64 + shift) as u32)?;
    write_be32(&mut header, 12, (fit.off_strings as i64 + shift) as u32)?;
    write_be32(&mut header, 36, struct_len as u32)?;

    if fit.off_strings > fit.total {
        return Err("Invalid FIT section layout".to_string());
    }
    let mut out = Vec::with_capacity(header.len() + structure.len() + (fit.total - fit.off_strings));
    out.extend_from_slice(&header);
    out.extend_from_slice(&structure);
    out.extend_from_slice(&fit.data[fit.off_strings..fit.total]);
    Ok(out)
}

fn biguint_to_bytes(value: &BigUint, length: usize) -> Result<Vec<u8>, String> {
    let bytes = value.to_bytes_be();
    if bytes.len() > length {
        return Err("RSA encoded message is longer than the modulus".to_string());
    }
    let mut out = vec![0u8; length];
    out[length - bytes.len()..].copy_from_slice(&bytes);
    Ok(out)
}

/// SHA-256 MGF1 mask generation (RFC 8017 B.2.1).
pub fn mgf1_sha256(seed: &[u8], length: usize) -> Vec<u8> {
    let mut out = vec![0u8; length];
    let mut buf: Vec<u8> = Vec::with_capacity(seed.len() + 4);
    let mut off = 0usize;
    let mut counter: u32 = 0;
    while off < length {
        buf.clear();
        buf.extend_from_slice(seed);
        buf.extend_from_slice(&counter.to_be_bytes());
        let digest = Sha256::digest(&buf);
        let take = digest.len().min(length - off);
        out[off..off + take].copy_from_slice(&digest[..take]);
        off += take;
        counter = counter.wrapping_add(1);
    }
    out
}

/// RSASSA-PSS verification of a FIT configuration signature against the BL2 key FIT
/// (`/signature/key-fit`), using SHA-256, MGF1-SHA-256, and the 0xBC trailer.
pub fn verify_fit_rsa_pss(fit: &FitDoc, key: &FitDoc) -> Result<bool, String> {
    let signature = fit.prop(SIG_NODE, "value")?;
    let modulus = BigUint::from_bytes_be(key.prop(KEY_NODE, "rsa,modulus")?);
    let exponent = BigUint::from_bytes_be(key.prop(KEY_NODE, "rsa,exponent")?);
    if modulus <= BigUint::from(1u32) || exponent == BigUint::from(0u32) {
        return Ok(false);
    }

    let sig_int = BigUint::from_bytes_be(signature);
    if sig_int >= modulus {
        return Ok(false);
    }

    let length = modulus.bits().div_ceil(8);
    let encoded = biguint_to_bytes(&sig_int.modpow(&exponent, &modulus), length)?;
    if encoded.len() < 34 {
        return Ok(false);
    }
    if encoded[encoded.len() - 1] != PSS_TRAILER {
        return Ok(false);
    }

    let hash_start = encoded.len() - 33;
    let hash = &encoded[hash_start..encoded.len() - 1];
    let masked = &encoded[..hash_start];
    let mask = mgf1_sha256(hash, masked.len());
    let mut db: Vec<u8> = masked
        .iter()
        .zip(mask.iter())
        .map(|(a, b)| a ^ b)
        .collect();
    db[0] &= 0x7f;

    let Some(delimiter) = db.iter().position(|&b| b == 1) else {
        return Ok(false);
    };
    if db[..delimiter].iter().any(|&b| b != 0) {
        return Ok(false);
    }

    let digest = Sha256::digest(fit.signed_stream(SIG_NODE)?);
    let salt = &db[delimiter + 1..];
    let mut message: Vec<u8> = Vec::with_capacity(8 + digest.len() + salt.len());
    message.extend_from_slice(&[0u8; 8]);
    message.extend_from_slice(digest.as_slice());
    message.extend_from_slice(salt);
    Ok(Sha256::digest(&message).as_slice() == hash)
}

/// Rebuild the stock FIT around a patched payload so the existing BL2 signature still verifies.
///
/// The patched `/images/kernel-1` keeps its place, an `/images/archive` node holding the original
/// subtree minus `data` is appended inside `/images`, and `hashed-nodes` is repointed at the
/// archived copy. The signed byte stream is therefore byte-for-byte unchanged.
pub fn shadow_fit(stock: &FitDoc, key: &FitDoc, payload: &[u8]) -> Result<Vec<u8>, String> {
    let node = stock
        .nodes
        .get(IMAGE_NODE)
        .ok_or_else(|| format!("Stock FIT is missing {IMAGE_NODE}"))?;
    let (start, end) = (node.start, node.end);

    let s = stock.struct_bytes();
    let mut selected = s[start..end].to_vec();
    let payload_hash = Sha256::digest(payload);
    let replacements: [(&str, &str, &[u8]); 2] = [
        (IMAGE_NODE, "data", payload),
        (IMAGE_HASH_NODE, "value", payload_hash.as_slice()),
    ];
    for (path, name, value) in replacements {
        let span = stock.prop_span(path, name)?;
        if span.size != value.len() {
            return Err(format!(
                "Patched {path}/{name} is {} B but the stock property is {} B",
                value.len(),
                span.size
            ));
        }
        let at = span.value_start - start;
        selected[at..at + value.len()].copy_from_slice(value);
    }

    // Original kernel-1 subtree with the `data` property token removed.
    let data_span = stock.prop_span(IMAGE_NODE, "data")?;
    let mut archive: Vec<u8> = Vec::with_capacity(end - start);
    archive.extend_from_slice(&s[start..data_span.start]);
    archive.extend_from_slice(&s[data_span.end..end]);

    let mut archive_begin = vec![0u8; 12];
    write_be32(&mut archive_begin, 0, FDT_BEGIN_NODE)?;
    archive_begin[4..12].copy_from_slice(b"archive\0");

    let mut archive_end = vec![0u8; 8];
    write_be32(&mut archive_end, 0, FDT_NOP)?;
    write_be32(&mut archive_end, 4, FDT_END_NODE)?;

    let mut replacement: Vec<u8> =
        Vec::with_capacity(selected.len() + archive_begin.len() + archive.len() + archive_end.len());
    replacement.extend_from_slice(&selected);
    replacement.extend_from_slice(&archive_begin);
    replacement.extend_from_slice(&archive);
    replacement.extend_from_slice(&archive_end);

    let hashed_nodes = stock.prop(SIG_NODE, "hashed-nodes")?;
    let repointed = replace_all_bytes(
        hashed_nodes,
        IMAGE_NODE.as_bytes(),
        ARCHIVE_IMAGE_NODE.as_bytes(),
    );
    let signature_edit = stock.prop_replace(SIG_NODE, "hashed-nodes", &repointed)?;

    let rebuilt = rebuild_fit(
        stock,
        &[
            StructEdit {
                start,
                end,
                value: replacement,
            },
            StructEdit {
                start: signature_edit.start,
                end: signature_edit.end,
                value: signature_edit.raw,
            },
        ],
    )?;

    let aligned_len = (rebuilt.len() + 4095) & !4095;
    if aligned_len > UBOOT_SIZE {
        return Err(format!(
            "Shadowed FIT ({aligned_len} B) exceeds the {UBOOT_SIZE} B uboot_a slot"
        ));
    }
    let mut out = vec![0u8; UBOOT_SIZE];
    out[..rebuilt.len()].copy_from_slice(&rebuilt);
    out[aligned_len..].fill(0xff);

    let shadowed = FitDoc::new(&out)?;
    if shadowed.signed_stream(SIG_NODE)? != stock.signed_stream(SIG_NODE)? {
        return Err("U-Boot signature changed: shadowed signed stream differs from stock".to_string());
    }
    if !verify_fit_rsa_pss(&shadowed, key)? {
        return Err("U-Boot signature changed: RSA-PSS verification failed after shadowing".to_string());
    }
    if shadowed.prop(IMAGE_NODE, "data")? != payload {
        return Err("U-Boot payload changed while shadowing".to_string());
    }
    if shadowed.prop(IMAGE_HASH_NODE, "value")? != payload_hash.as_slice() {
        return Err("U-Boot payload hash changed while shadowing".to_string());
    }
    Ok(out)
}

fn find_embedded_uboot_dtb_candidates(payload: &[u8]) -> Vec<(usize, usize)> {
    let mut out = Vec::new();
    let mut i = EMBEDDED_DTB_MIN_OFFSET;
    while i + 40 <= payload.len() {
        if payload[i] == 0xd0 && payload[i + 1] == 0x0d && payload[i + 2] == 0xfe && payload[i + 3] == 0xed
        {
            if let Ok(total) = read_be32(payload, i + 4) {
                let total = total as usize;
                if total >= 40
                    && total <= payload.len() - i
                    && parse_fdt_tree(&payload[i..i + total]).is_ok()
                {
                    out.push((i, total));
                }
            }
        }
        i += 1;
    }
    out
}

fn require_bytes(payload: &[u8], offset: usize, expected: &[u8], label: &str) -> Result<(), String> {
    let start = offset.min(payload.len());
    let end = offset.saturating_add(expected.len()).min(payload.len());
    let actual = &payload[start..end];
    if actual != expected {
        return Err(format!(
            "Unexpected {label} at payload+0x{offset:x} (found {}, expected {})",
            hex::encode(actual),
            hex::encode(expected)
        ));
    }
    Ok(())
}

fn decode_hex(value: &str) -> Result<Vec<u8>, String> {
    hex::decode(value).map_err(|e| format!("invalid hex '{value}': {e}"))
}

#[derive(Debug, Clone)]
pub struct PreparedUbootFromOta {
    pub board: BoardName,
    pub canonical: CanonicalUbootResult,
    pub shadowed_sha256: String,
    pub stock_payload_sha256: String,
    pub patched_payload_sha256: String,
    pub signature_verified: bool,
}

/// Build the dual-slot unlocked `uboot_a` image and the RAM fastboot loader from the stock
/// bootloader, trusted firmware, and BL2 key already extracted from an official 8349 archive.
pub fn prepare_uboot_from_ota(extracted: &ExtractedOtaImages) -> Result<PreparedUbootFromOta, String> {
    let board_name = extracted.board;
    let board = board_name.spec();
    let spec = board_name.ota_spec();
    let hook = board_name.hook();

    let stock = FitDoc::new(&extracted.uboot_img)?;
    let stock_payload = stock.prop(IMAGE_NODE, "data")?;
    if stock_payload.len() != board.payload_len {
        return Err(format!(
            "Stock U-Boot payload is {} B, expected {} B for {}",
            stock_payload.len(),
            board.payload_len,
            board.name
        ));
    }
    let stock_payload_sha256 = hex::encode(Sha256::digest(stock_payload));
    if stock_payload_sha256 != spec.stock_payload_sha256 {
        return Err(format!(
            "Stock U-Boot payload SHA-256 mismatch for {} (got {}…, expected {}…)",
            board.name,
            &stock_payload_sha256[..16],
            &spec.stock_payload_sha256[..16]
        ));
    }

    let mut payload = stock_payload.to_vec();

    // Vol+ slot selector: redirect the stock call site at the assembled hook.
    let call_new = decode_hex(spec.button_hook_call_new_hex)?;
    if hook.call_off != spec.button_hook_call_off || hook.call_new != call_new {
        return Err(format!(
            "Button hook table is out of sync with the {} catalog entry",
            board.name
        ));
    }
    let call_old = decode_hex(spec.button_hook_call_old_hex)?;
    if call_old.len() != call_new.len() {
        return Err("Button hook call patch length mismatch".to_string());
    }
    require_bytes(
        &payload,
        spec.button_hook_call_off,
        &call_old,
        "button hook call site",
    )?;
    payload[spec.button_hook_call_off..spec.button_hook_call_off + call_new.len()]
        .copy_from_slice(&call_new);

    // Vol+ slot selector blob, zero padded to its reserved slot.
    if hook.hook_off != spec.button_hook_off || hook.slot_len != spec.button_hook_slot_len {
        return Err(format!(
            "Button hook slot is out of sync with the {} catalog entry",
            board.name
        ));
    }
    if hook.blob.len() > spec.button_hook_slot_len {
        return Err(format!(
            "Button hook ({} B) exceeds its {} B slot",
            hook.blob.len(),
            spec.button_hook_slot_len
        ));
    }
    let mut slot = vec![0u8; spec.button_hook_slot_len];
    slot[..hook.blob.len()].copy_from_slice(&hook.blob);
    payload[spec.button_hook_off..spec.button_hook_off + spec.button_hook_slot_len]
        .copy_from_slice(&slot);

    // Enable the button I2C controller inside the embedded U-Boot device tree.
    let candidates = find_embedded_uboot_dtb_candidates(&payload);
    if candidates.is_empty() {
        return Err("Embedded U-Boot device tree was not found inside the stock payload".to_string());
    }
    let cfg = EmbeddedDtbI2cPatch {
        i2c_node_path: spec.i2c_node_path,
        pinctrl_subnode_name: spec.pinctrl_subnode_name,
        i2c_group: spec.i2c_group,
        pins: spec.i2c_pins,
    };
    let mut patched_dtb: Option<Vec<u8>> = None;
    let mut dtb_offset: Option<usize> = None;
    let mut last_error = String::new();
    for (offset, total) in &candidates {
        match patch_embedded_uboot_dtb(&payload[*offset..*offset + *total], &cfg) {
            Ok(patched) => {
                patched_dtb = Some(patched);
                dtb_offset = Some(*offset);
                break;
            }
            Err(err) => last_error = err,
        }
    }
    let (Some(patched_dtb), Some(dtb_offset)) = (patched_dtb, dtb_offset) else {
        return Err(format!(
            "Could not enable the button I2C controller: {last_error}"
        ));
    };
    payload[dtb_offset..dtb_offset + patched_dtb.len()].copy_from_slice(&patched_dtb);

    if payload.len() != board.payload_len {
        return Err(format!(
            "Patched payload is {} B, expected {} B",
            payload.len(),
            board.payload_len
        ));
    }
    require_bytes(&payload, UNLOCK_POFF, &board.unlock_old, "unlock call site")?;
    require_bytes(
        &payload,
        board.bootdelay_poff,
        ENV_BOOTDELAY_OLD,
        "bootdelay environment",
    )?;
    require_bytes(
        &payload,
        board.mtk_boot_poff,
        ENV_MTK_BOOT_OLD,
        "mtk_boot environment",
    )?;
    let bdata = boards_data();
    for (i, branch) in bdata.slot_a_branches.iter().enumerate() {
        let at = board.branch_offs[i]
            .checked_sub(PAYLOAD_OFF)
            .ok_or_else(|| format!("slot A branch {i} offset is below the payload start"))?;
        require_bytes(&payload, at, branch, &format!("slot A branch {i}"))?;
    }

    let key_bytes = extracted
        .bl2_code
        .get(spec.bl2_key_fit_offset..)
        .ok_or_else(|| {
            format!(
                "BL2 image ({} B) is shorter than the key FIT offset 0x{:x}",
                extracted.bl2_code.len(),
                spec.bl2_key_fit_offset
            )
        })?;
    let key_fit = FitDoc::new(key_bytes)?;
    let shadowed = shadow_fit(&stock, &key_fit, &payload)?;

    let canonical = canonicalize_uboot(
        &shadowed,
        board,
        CanonicalizeOptions {
            allow_unknown_sha_for_ram: true,
            allow_unknown_sha_for_nand: true,
        },
    )?;

    let nand_verified = verify_fit_rsa_pss(&FitDoc::new(&canonical.nand_image)?, &key_fit)?;
    let ram_verified = verify_fit_rsa_pss(&FitDoc::new(&canonical.ram_image)?, &key_fit)?;
    if !nand_verified || !ram_verified {
        return Err("BL2 RSA-PSS verification failed on the prepared bootloader images".to_string());
    }

    Ok(PreparedUbootFromOta {
        board: board_name,
        canonical,
        shadowed_sha256: hex::encode(Sha256::digest(&shadowed)),
        stock_payload_sha256,
        patched_payload_sha256: hex::encode(Sha256::digest(&payload)),
        signature_verified: nand_verified && ram_verified,
    })
}

#[cfg(test)]
mod tests {
    use std::path::Path;
    use std::sync::OnceLock;

    use rsa::pss::BlindedSigningKey;
    use rsa::signature::{RandomizedSigner, SignatureEncoding};
    use rsa::traits::PublicKeyParts;
    use rsa::RsaPrivateKey;

    use crate::ota::{extract_stock_8349_ota, FileByteSource};
    use crate::uboot::{check_uboot, BranchClass};

    use super::*;

    /// Minimal FDT writer used to build synthetic FIT fixtures.
    struct FdtBuilder {
        structure: Vec<u8>,
        strings: Vec<u8>,
        names: HashMap<String, u32>,
    }

    impl FdtBuilder {
        fn new() -> Self {
            Self {
                structure: Vec::new(),
                strings: Vec::new(),
                names: HashMap::new(),
            }
        }

        fn intern(&mut self, name: &str) -> u32 {
            if let Some(&off) = self.names.get(name) {
                return off;
            }
            let off = self.strings.len() as u32;
            self.strings.extend_from_slice(name.as_bytes());
            self.strings.push(0);
            self.names.insert(name.to_string(), off);
            off
        }

        fn begin_node(&mut self, name: &str) {
            self.structure.extend_from_slice(&FDT_BEGIN_NODE.to_be_bytes());
            self.structure.extend_from_slice(name.as_bytes());
            self.structure.push(0);
            #[allow(clippy::manual_is_multiple_of)]
            while self.structure.len() % 4 != 0 {
                self.structure.push(0);
            }
        }

        fn end_node(&mut self) {
            self.structure.extend_from_slice(&FDT_END_NODE.to_be_bytes());
        }

        fn prop(&mut self, name: &str, value: &[u8]) {
            let nameoff = self.intern(name);
            self.structure.extend_from_slice(&FDT_PROP.to_be_bytes());
            self.structure
                .extend_from_slice(&(value.len() as u32).to_be_bytes());
            self.structure.extend_from_slice(&nameoff.to_be_bytes());
            self.structure.extend_from_slice(value);
            #[allow(clippy::manual_is_multiple_of)]
            while self.structure.len() % 4 != 0 {
                self.structure.push(0);
            }
        }

        fn finish(mut self) -> Vec<u8> {
            self.structure.extend_from_slice(&FDT_END.to_be_bytes());
            let off_struct = 40usize;
            let off_strings = off_struct + self.structure.len();
            let total = off_strings + self.strings.len();
            let mut out = vec![0u8; total];
            out[0..4].copy_from_slice(&FDT_MAGIC.to_be_bytes());
            out[4..8].copy_from_slice(&(total as u32).to_be_bytes());
            out[8..12].copy_from_slice(&(off_struct as u32).to_be_bytes());
            out[12..16].copy_from_slice(&(off_strings as u32).to_be_bytes());
            out[16..20].copy_from_slice(&40u32.to_be_bytes());
            out[20..24].copy_from_slice(&17u32.to_be_bytes());
            out[24..28].copy_from_slice(&16u32.to_be_bytes());
            out[28..32].copy_from_slice(&0u32.to_be_bytes());
            out[32..36].copy_from_slice(&(self.strings.len() as u32).to_be_bytes());
            out[36..40].copy_from_slice(&(self.structure.len() as u32).to_be_bytes());
            out[off_struct..off_struct + self.structure.len()].copy_from_slice(&self.structure);
            out[off_strings..].copy_from_slice(&self.strings);
            out
        }
    }

    /// Synthetic RSA-2048 keypair shared by every fixture in this module.
    fn test_key() -> &'static RsaPrivateKey {
        static KEY: OnceLock<RsaPrivateKey> = OnceLock::new();
        KEY.get_or_init(|| {
            let mut rng = rand::thread_rng();
            RsaPrivateKey::new(&mut rng, 2048).expect("synthetic RSA-2048 key")
        })
    }

    fn sign_pss(key: &RsaPrivateKey, message: &[u8]) -> Vec<u8> {
        let signing_key = BlindedSigningKey::<Sha256>::new(key.clone());
        let mut rng = rand::thread_rng();
        signing_key.sign_with_rng(&mut rng, message).to_vec()
    }

    fn test_payload(len: usize, seed: u8) -> Vec<u8> {
        (0..len)
            .map(|i| (i as u8).wrapping_mul(31).wrapping_add(seed))
            .collect()
    }

    /// BL2-style public key FIT carrying the synthetic modulus and exponent.
    fn build_key_fit(key: &RsaPrivateKey) -> Vec<u8> {
        let mut b = FdtBuilder::new();
        b.begin_node("");
        b.begin_node("signature");
        b.begin_node("key-fit");
        b.prop("algo", b"sha256,rsa2048\0");
        b.prop("rsa,modulus", &key.n().to_bytes_be());
        b.prop("rsa,exponent", &key.e().to_bytes_be());
        b.end_node();
        b.end_node();
        b.end_node();
        b.finish()
    }

    /// Stock FIT shaped like a signed 8349 bootloader: `/images/kernel-1` plus a trailing image
    /// node, and a `/configurations/conf-1` signature node covering both.
    fn build_stock_fit(payload: &[u8], signature: &[u8], hashed_strings: [u32; 2]) -> Vec<u8> {
        let mut b = FdtBuilder::new();
        b.begin_node("");
        b.prop("description", b"synthetic fit\0");
        b.begin_node("images");
        b.begin_node("kernel-1");
        b.prop("description", b"kernel\0");
        b.prop("type", b"kernel\0");
        b.prop("data", payload);
        b.begin_node("hash-1");
        b.prop("algo", b"sha256\0");
        b.prop("value", Sha256::digest(payload).as_slice());
        b.end_node();
        b.end_node();
        b.begin_node("fdt-1");
        b.prop("description", b"fdt\0");
        b.prop("type", b"flat_dt\0");
        b.prop("data", b"trailing image node\0");
        b.end_node();
        b.end_node();
        b.begin_node("configurations");
        b.prop("default", b"conf-1\0");
        b.begin_node("conf-1");
        b.prop("description", b"conf\0");
        b.prop("kernel", b"kernel-1\0");
        b.begin_node("signature-1");
        b.prop("algo", b"sha256,rsa2048\0");
        b.prop("key-name-hint", b"fit\0");
        b.prop(
            "hashed-nodes",
            b"/images/kernel-1\0/configurations/conf-1\0",
        );
        let mut hs = [0u8; 8];
        hs[0..4].copy_from_slice(&hashed_strings[0].to_be_bytes());
        hs[4..8].copy_from_slice(&hashed_strings[1].to_be_bytes());
        b.prop("hashed-strings", &hs);
        b.prop("value", signature);
        b.end_node();
        b.end_node();
        b.end_node();
        b.end_node();
        b.finish()
    }

    /// Build a stock FIT whose `signature-1/value` really covers its own signed stream.
    fn signed_stock_fit(payload: &[u8], key: &RsaPrivateKey) -> Vec<u8> {
        let sig_len = key.size();
        let probe = build_stock_fit(payload, &vec![0u8; sig_len], [0, 0]);
        let probe_doc = FitDoc::new(&probe).expect("probe FIT");
        let hashed_strings = [0u32, probe_doc.size_strings as u32];

        let mut stock = build_stock_fit(payload, &vec![0u8; sig_len], hashed_strings);
        let doc = FitDoc::new(&stock).expect("stock FIT");
        let stream = doc.signed_stream(SIG_NODE).expect("signed stream");
        let signature = sign_pss(key, &stream);
        assert_eq!(signature.len(), sig_len, "unexpected signature length");

        let span = doc.prop_span(SIG_NODE, "value").expect("signature span");
        let at = doc.off_struct + span.value_start;
        stock[at..at + signature.len()].copy_from_slice(&signature);
        stock
    }

    #[test]
    fn mgf1_sha256_matches_rfc8017_construction() {
        let seed = b"echo64 mgf1 seed";
        let mask = mgf1_sha256(seed, 64);
        let mut expected = Vec::new();
        for counter in 0u32..2 {
            let mut buf = seed.to_vec();
            buf.extend_from_slice(&counter.to_be_bytes());
            expected.extend_from_slice(Sha256::digest(&buf).as_slice());
        }
        assert_eq!(mask, expected);
        assert_eq!(mgf1_sha256(seed, 0), Vec::<u8>::new());
        assert_eq!(mgf1_sha256(seed, 20).len(), 20);
    }

    #[test]
    fn shadow_fit_keeps_the_signed_stream_and_signature() {
        let key = test_key();
        let stock_payload = test_payload(4096, 0x11);
        let stock_bytes = signed_stock_fit(&stock_payload, key);
        let key_fit = FitDoc::new(&build_key_fit(key)).expect("key FIT");
        let stock = FitDoc::new(&stock_bytes).expect("stock FIT");
        assert!(verify_fit_rsa_pss(&stock, &key_fit).expect("stock signature"));

        let patched = test_payload(4096, 0x7e);
        let out = shadow_fit(&stock, &key_fit, &patched).expect("shadowed FIT");
        assert_eq!(out.len(), UBOOT_SIZE);

        let shadowed = FitDoc::new(&out).expect("shadowed FIT parses");
        assert!(shadowed.nodes.contains_key(ARCHIVE_IMAGE_NODE));
        assert_eq!(
            shadowed.signed_stream(SIG_NODE).expect("shadowed stream"),
            stock.signed_stream(SIG_NODE).expect("stock stream")
        );
        assert!(verify_fit_rsa_pss(&shadowed, &key_fit).expect("shadowed signature"));
        assert_eq!(shadowed.prop(IMAGE_NODE, "data").expect("data"), patched.as_slice());
        assert_eq!(
            shadowed.prop(IMAGE_HASH_NODE, "value").expect("hash"),
            Sha256::digest(&patched).as_slice()
        );
        // The archived copy keeps the original subtree without the data token.
        assert!(!shadowed.has_prop(ARCHIVE_IMAGE_NODE, "data"));
        assert_eq!(
            shadowed
                .prop(ARCHIVE_IMAGE_NODE, "description")
                .expect("archived description"),
            b"kernel\0"
        );
    }

    #[test]
    fn shadow_fit_rejects_a_payload_of_the_wrong_length() {
        let key = test_key();
        let stock_payload = test_payload(4096, 0x11);
        let stock_bytes = signed_stock_fit(&stock_payload, key);
        let key_fit = FitDoc::new(&build_key_fit(key)).expect("key FIT");
        let stock = FitDoc::new(&stock_bytes).expect("stock FIT");

        let err = shadow_fit(&stock, &key_fit, &test_payload(2048, 0x7e))
            .expect_err("length mismatch must fail");
        assert!(err.contains("but the stock property is"), "unexpected error: {err}");
    }

    #[test]
    fn tampered_signature_is_rejected() {
        let key = test_key();
        let stock_payload = test_payload(4096, 0x11);
        let stock_bytes = signed_stock_fit(&stock_payload, key);
        let key_fit = FitDoc::new(&build_key_fit(key)).expect("key FIT");
        let stock = FitDoc::new(&stock_bytes).expect("stock FIT");

        let out = shadow_fit(&stock, &key_fit, &test_payload(4096, 0x7e)).expect("shadowed FIT");
        let shadowed = FitDoc::new(&out).expect("shadowed FIT parses");
        let span = shadowed.prop_span(SIG_NODE, "value").expect("signature span");
        let at = shadowed.off_struct + span.value_start;

        let mut tampered = out.clone();
        tampered[at] ^= 0x01;
        let tampered_doc = FitDoc::new(&tampered).expect("tampered FIT parses");
        assert!(!verify_fit_rsa_pss(&tampered_doc, &key_fit).expect("tampered signature"));

        // A signature over different bytes must not verify either.
        let wrong = sign_pss(key, b"not the signed stream");
        let mut swapped = out.clone();
        swapped[at..at + wrong.len()].copy_from_slice(&wrong);
        let swapped_doc = FitDoc::new(&swapped).expect("swapped FIT parses");
        assert!(!verify_fit_rsa_pss(&swapped_doc, &key_fit).expect("swapped signature"));
    }

    #[test]
    fn signature_at_or_above_the_modulus_is_rejected() {
        let key = test_key();
        let stock_payload = test_payload(4096, 0x11);
        let stock_bytes = signed_stock_fit(&stock_payload, key);
        let key_fit = FitDoc::new(&build_key_fit(key)).expect("key FIT");
        let stock = FitDoc::new(&stock_bytes).expect("stock FIT");
        let span = stock.prop_span(SIG_NODE, "value").expect("signature span");
        let at = stock.off_struct + span.value_start;

        let mut forged = stock_bytes.clone();
        forged[at..at + span.size].fill(0xff);
        let forged_doc = FitDoc::new(&forged).expect("forged FIT parses");
        assert!(!verify_fit_rsa_pss(&forged_doc, &key_fit).expect("forged signature"));
    }

    #[test]
    fn tampered_hashed_node_is_rejected() {
        let key = test_key();
        let stock_payload = test_payload(4096, 0x11);
        let stock_bytes = signed_stock_fit(&stock_payload, key);
        let key_fit = FitDoc::new(&build_key_fit(key)).expect("key FIT");
        let stock = FitDoc::new(&stock_bytes).expect("stock FIT");
        let span = stock
            .prop_span(IMAGE_NODE, "description")
            .expect("description span");
        let at = stock.off_struct + span.value_start;

        let mut tampered = stock_bytes.clone();
        tampered[at] ^= 0x20;
        let tampered_doc = FitDoc::new(&tampered).expect("tampered FIT parses");
        assert!(!verify_fit_rsa_pss(&tampered_doc, &key_fit).expect("tampered node"));
    }

    /// Opt-in end-to-end check against a real 8349 archive:
    /// `ECHO64_TEST_CHURRO_OTA=/path/to/update-kindle-churro-NS6575_user_8349_0013323246980.bin`
    #[test]
    fn prepares_the_real_churro_8349_archive() {
        let Some(path) = std::env::var_os("ECHO64_TEST_CHURRO_OTA") else {
            eprintln!("skipping: set ECHO64_TEST_CHURRO_OTA to the 8349 archive path");
            return;
        };
        let src = FileByteSource::open(Path::new(&path)).expect("open 8349 archive");
        let extracted =
            extract_stock_8349_ota(&src, BoardName::Churro, |_| {}).expect("extract 8349 archive");
        let prepared = prepare_uboot_from_ota(&extracted).expect("prepare uboot_a");
        assert!(prepared.signature_verified);
        assert_eq!(prepared.board, BoardName::Churro);

        let spec = BoardName::Churro.ota_spec();
        let key_fit = FitDoc::new(&extracted.bl2_code[spec.bl2_key_fit_offset..]).expect("key FIT");
        let nand = FitDoc::new(&prepared.canonical.nand_image).expect("nand FIT");
        let ram = FitDoc::new(&prepared.canonical.ram_image).expect("ram FIT");
        assert!(verify_fit_rsa_pss(&nand, &key_fit).expect("nand BL2 signature"));
        assert!(verify_fit_rsa_pss(&ram, &key_fit).expect("ram BL2 signature"));

        // Both outputs are canonical unlocked slot-A images.
        let board = BoardName::Churro.spec();
        let nand_class = check_uboot(&prepared.canonical.nand_image, board).expect("nand uboot_a");
        assert!(nand_class.unlocked);
        assert_eq!(nand_class.branch_class, BranchClass::SlotA);
        let ram_class = check_uboot(&prepared.canonical.ram_image, board).expect("ram uboot_a");
        assert!(ram_class.unlocked);
        assert_eq!(ram_class.branch_class, BranchClass::SlotA);
    }
}
