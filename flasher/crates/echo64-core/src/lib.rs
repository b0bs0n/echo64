// SPDX-License-Identifier: GPL-2.0-only
//! Core library for the echo64 native TUI & CLI flasher.

pub mod apk;
pub mod boards;
pub mod fdt;
pub mod ota;
pub mod release;
pub mod runner;
pub mod seed;
pub mod sqfs;
pub mod time;
pub mod transport;
pub mod ubi;
pub mod uboot;
pub mod uboot_prep;
pub mod workspace;

use sha2::{Digest, Sha256};

/// Compute lowercase hex SHA-256 digest of `data`.
pub fn sha256_hex(data: &[u8]) -> String {
    hex::encode(Sha256::digest(data))
}
