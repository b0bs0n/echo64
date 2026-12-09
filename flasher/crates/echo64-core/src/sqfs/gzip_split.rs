// SPDX-License-Identifier: GPL-2.0-only
//! RFC 1952 multi-member gzip boundary splitter.
//!
//! Alpine APK v2 `.apk` archives and `APKINDEX.tar.gz` are concatenated gzip streams:
//! - `APKINDEX.tar.gz`: `[signature tar.gz][index tar.gz]`
//! - `.apk`: `[optional signature tar.gz][control tar.gz][data tar.gz]`
//!
//! Signatures and `APKINDEX` `C:Q1...` hashes are computed over the EXACT raw compressed
//! bytes of individual gzip members, so we inflate one member at a time and track exact
//! `[raw_start, raw_end)` boundaries.

use flate2::{Crc, Decompress, FlushDecompress, Status};

pub struct GzipMember {
    pub raw_start: usize,
    pub raw_end: usize,
    pub data: Vec<u8>,
}

/// Split and inflate all concatenated RFC 1952 gzip members in `input`, enforcing `max_total_out`.
pub fn split_gzip_members(input: &[u8], max_total_out: usize) -> Result<Vec<GzipMember>, String> {
    let mut members = Vec::new();
    let mut pos = 0usize;
    let mut total_out = 0usize;

    while pos < input.len() {
        let raw_start = pos;
        if pos + 10 > input.len() {
            return Err(format!(
                "truncated gzip header at offset {pos} ({} bytes remaining)",
                input.len() - pos
            ));
        }
        if input[pos] != 0x1f || input[pos + 1] != 0x8b {
            return Err(format!(
                "invalid gzip magic at offset {pos}: {:02x} {:02x}",
                input[pos],
                input[pos + 1]
            ));
        }
        if input[pos + 2] != 8 {
            return Err(format!(
                "unsupported gzip compression method {} at offset {pos}",
                input[pos + 2]
            ));
        }
        let flg = input[pos + 3];
        if (flg & 0xe0) != 0 {
            return Err(format!("reserved gzip header flags 0x{flg:02x} at offset {pos}"));
        }
        pos += 10;

        // FEXTRA
        if (flg & 0x04) != 0 {
            if pos + 2 > input.len() {
                return Err("truncated gzip FEXTRA length".into());
            }
            let xlen = u16::from_le_bytes([input[pos], input[pos + 1]]) as usize;
            pos += 2;
            if pos + xlen > input.len() {
                return Err("truncated gzip FEXTRA data".into());
            }
            pos += xlen;
        }
        // FNAME (NUL-terminated)
        if (flg & 0x08) != 0 {
            let nul = input[pos..]
                .iter()
                .position(|&b| b == 0)
                .ok_or_else(|| "unterminated gzip FNAME".to_string())?;
            pos += nul + 1;
        }
        // FCOMMENT (NUL-terminated)
        if (flg & 0x10) != 0 {
            let nul = input[pos..]
                .iter()
                .position(|&b| b == 0)
                .ok_or_else(|| "unterminated gzip FCOMMENT".to_string())?;
            pos += nul + 1;
        }
        // FHCRC
        if (flg & 0x02) != 0 {
            if pos + 2 > input.len() {
                return Err("truncated gzip FHCRC".into());
            }
            pos += 2;
        }

        // Inflate raw deflate stream
        let mut decomp = Decompress::new(false);
        let mut out = Vec::new();
        let mut crc = Crc::new();
        let mut chunk = [0u8; 32768];
        let deflate_start = pos;

        loop {
            let before_in = decomp.total_in() as usize;
            let before_out = decomp.total_out() as usize;
            let slice = &input[deflate_start + before_in..];
            let status = decomp
                .decompress(slice, &mut chunk, FlushDecompress::None)
                .map_err(|e| format!("gzip inflate error at offset {raw_start}: {e}"))?;
            let produced = (decomp.total_out() as usize) - before_out;
            if produced > 0 {
                total_out = total_out
                    .checked_add(produced)
                    .ok_or_else(|| "gzip output overflow".to_string())?;
                if total_out > max_total_out {
                    return Err(format!(
                        "gzip output exceeded limit of {max_total_out} bytes"
                    ));
                }
                crc.update(&chunk[..produced]);
                out.extend_from_slice(&chunk[..produced]);
            }
            match status {
                Status::StreamEnd => break,
                Status::Ok | Status::BufError => {
                    let consumed = (decomp.total_in() as usize) - before_in;
                    if consumed == 0 && produced == 0 {
                        return Err(format!(
                            "truncated deflate stream in gzip member at offset {raw_start}"
                        ));
                    }
                }
            }
        }

        pos = deflate_start + (decomp.total_in() as usize);
        if pos + 8 > input.len() {
            return Err(format!(
                "truncated gzip trailer for member at offset {raw_start}"
            ));
        }
        let expected_crc =
            u32::from_le_bytes([input[pos], input[pos + 1], input[pos + 2], input[pos + 3]]);
        let expected_isize = u32::from_le_bytes([
            input[pos + 4],
            input[pos + 5],
            input[pos + 6],
            input[pos + 7],
        ]);
        pos += 8;

        if crc.sum() != expected_crc {
            return Err(format!(
                "gzip CRC32 mismatch at offset {raw_start}: got 0x{:08x}, expected 0x{:08x}",
                crc.sum(),
                expected_crc
            ));
        }
        let actual_isize = (out.len() & 0xffff_ffff) as u32;
        if actual_isize != expected_isize {
            return Err(format!(
                "gzip ISIZE mismatch at offset {raw_start}: got {actual_isize}, expected {expected_isize}"
            ));
        }

        members.push(GzipMember {
            raw_start,
            raw_end: pos,
            data: out,
        });
    }

    if members.is_empty() {
        return Err("empty gzip input".into());
    }
    Ok(members)
}
