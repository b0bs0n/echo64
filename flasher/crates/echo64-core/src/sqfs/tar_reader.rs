// SPDX-License-Identifier: GPL-2.0-only
//! USTAR / PAX / GNU-longname tar reader for Alpine `.apk` control & data tarballs.

use std::collections::HashMap;

#[derive(Debug, Clone)]
pub struct TarEntry {
    pub path: String,
    pub linkpath: String,
    pub typeflag: u8,
    pub mode: u32,
    pub uid: u32,
    pub gid: u32,
    pub uname: String,
    pub gname: String,
    pub devmajor: u32,
    pub devminor: u32,
    pub data: Vec<u8>,
}

fn parse_octal_or_bin(field: &[u8]) -> Result<u64, String> {
    if !field.is_empty() && (field[0] & 0x80) != 0 {
        // GNU base-256 big-endian binary encoding
        let mut v: u64 = (field[0] & 0x7f) as u64;
        for &b in &field[1..] {
            v = (v << 8) | (b as u64);
        }
        return Ok(v);
    }
    let s = std::str::from_utf8(field)
        .map_err(|_| "invalid UTF-8 in tar octal field".to_string())?
        .trim_matches(|c: char| c == '\0' || c == ' ');
    if s.is_empty() {
        return Ok(0);
    }
    u64::from_str_radix(s, 8).map_err(|e| format!("invalid tar octal '{s}': {e}"))
}

fn cstr(field: &[u8]) -> String {
    let end = field.iter().position(|&b| b == 0).unwrap_or(field.len());
    String::from_utf8_lossy(&field[..end]).into_owned()
}

fn parse_pax_records(data: &[u8]) -> HashMap<String, String> {
    let mut map = HashMap::new();
    let mut pos = 0usize;
    while pos < data.len() {
        let Some(sp) = data[pos..].iter().position(|&b| b == b' ') else {
            break;
        };
        let Ok(len_str) = std::str::from_utf8(&data[pos..pos + sp]) else {
            break;
        };
        let Ok(rec_len) = len_str.parse::<usize>() else {
            break;
        };
        if rec_len <= sp + 1 || pos.saturating_add(rec_len) > data.len() {
            break;
        }
        let rec = &data[pos + sp + 1..pos + rec_len];
        let trimmed = rec.strip_suffix(b"\n").unwrap_or(rec);
        if let Some(eq) = trimmed.iter().position(|&b| b == b'=') {
            let k = String::from_utf8_lossy(&trimmed[..eq]).into_owned();
            let v = String::from_utf8_lossy(&trimmed[eq + 1..]).into_owned();
            map.insert(k, v);
        }
        pos += rec_len;
    }
    map
}

fn verify_tar_checksum(hdr: &[u8]) -> bool {
    let Ok(expected) = parse_octal_or_bin(&hdr[148..156]) else {
        return false;
    };
    let mut unsigned_sum: u64 = 0;
    let mut signed_sum: i64 = 0;
    for (i, &b) in hdr[..512].iter().enumerate() {
        let v = if (148..156).contains(&i) { b' ' } else { b };
        unsigned_sum += v as u64;
        signed_sum += (v as i8) as i64;
    }
    unsigned_sum == expected || (signed_sum >= 0 && signed_sum as u64 == expected)
}

pub fn parse_tar(tar: &[u8]) -> Result<Vec<TarEntry>, String> {
    let mut entries = Vec::new();
    let mut pos = 0usize;
    let mut global_pax: HashMap<String, String> = HashMap::new();
    let mut next_pax: HashMap<String, String> = HashMap::new();
    let mut gnu_longname: Option<String> = None;
    let mut gnu_longlink: Option<String> = None;

    while pos + 512 <= tar.len() {
        let hdr = &tar[pos..pos + 512];
        if hdr.iter().all(|&b| b == 0) {
            break;
        }
        if !verify_tar_checksum(hdr) {
            return Err(format!("tar header checksum mismatch at offset {pos}"));
        }
        pos += 512;

        let typeflag = hdr[156];
        let mut size = parse_octal_or_bin(&hdr[124..136])? as usize;
        if let Some(sz) = next_pax.get("size").or_else(|| global_pax.get("size")) {
            if let Ok(parsed) = sz.parse::<usize>() {
                size = parsed;
            }
        }
        let padded = size
            .checked_add(511)
            .map(|v| v & !511)
            .ok_or_else(|| format!("tar entry size overflow at offset {pos}"))?;
        if pos.checked_add(padded).is_none_or(|end| end > tar.len()) {
            return Err(format!(
                "truncated tar entry data at offset {pos} (need {size} bytes)"
            ));
        }
        let payload = &tar[pos..pos + size];
        pos += padded;

        match typeflag {
            b'x' => {
                next_pax.extend(parse_pax_records(payload));
                continue;
            }
            b'g' => {
                global_pax.extend(parse_pax_records(payload));
                continue;
            }
            b'L' => {
                gnu_longname = Some(cstr(payload));
                continue;
            }
            b'K' => {
                gnu_longlink = Some(cstr(payload));
                continue;
            }
            _ => {}
        }

        let name = cstr(&hdr[0..100]);
        let prefix = cstr(&hdr[345..500]);
        let ustar_path = if !prefix.is_empty() {
            format!("{prefix}/{name}")
        } else {
            name
        };

        let path = next_pax
            .remove("path")
            .or_else(|| gnu_longname.take())
            .unwrap_or(ustar_path);
        let linkpath = next_pax
            .remove("linkpath")
            .or_else(|| gnu_longlink.take())
            .unwrap_or_else(|| cstr(&hdr[157..257]));

        let mode = (parse_octal_or_bin(&hdr[100..108])? & 0o7777) as u32;
        let uid = next_pax
            .get("uid")
            .and_then(|v| v.parse::<u32>().ok())
            .unwrap_or(parse_octal_or_bin(&hdr[108..116])? as u32);
        let gid = next_pax
            .get("gid")
            .and_then(|v| v.parse::<u32>().ok())
            .unwrap_or(parse_octal_or_bin(&hdr[116..124])? as u32);
        let uname = next_pax
            .get("uname")
            .cloned()
            .unwrap_or_else(|| cstr(&hdr[265..297]));
        let gname = next_pax
            .get("gname")
            .cloned()
            .unwrap_or_else(|| cstr(&hdr[297..329]));
        let devmajor = parse_octal_or_bin(&hdr[329..337])? as u32;
        let devminor = parse_octal_or_bin(&hdr[337..345])? as u32;
        next_pax.clear();

        entries.push(TarEntry {
            path,
            linkpath,
            typeflag: if typeflag == 0 || typeflag == b'7' { b'0' } else { typeflag },
            mode,
            uid,
            gid,
            uname,
            gname,
            devmajor,
            devminor,
            data: payload.to_vec(),
        });
    }

    Ok(entries)
}

/// Extract `datahash = <64-hex>` from Alpine `.PKGINFO` text.
pub fn parse_pkginfo_datahash(pkginfo: &[u8]) -> Option<String> {
    let text = std::str::from_utf8(pkginfo).ok()?;
    for line in text.lines() {
        let line = line.trim();
        if let Some(rest) = line.strip_prefix("datahash") {
            let rest = rest.trim_start();
            if let Some(val) = rest.strip_prefix('=') {
                let h = val.trim().to_ascii_lowercase();
                if h.len() == 64 && h.bytes().all(|b| b.is_ascii_hexdigit()) {
                    return Some(h);
                }
            }
        }
    }
    None
}
