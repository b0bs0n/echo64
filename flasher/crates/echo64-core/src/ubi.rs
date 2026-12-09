// SPDX-License-Identifier: GPL-2.0-only
//! UBI volume enumeration parser, safe shell quoting, rollback validation, and frozen write plans.

use std::collections::BTreeMap;

use serde::{Deserialize, Serialize};

use crate::boards::{BoardSpec, UBOOT_SIZE};

/// Shell command executed on `/dev/ttyGS0` to list every `ubi0_*` volume cleanly.
pub const UBI_LIST_CMD: &str = r#"for d in /sys/class/ubi/ubi0_*; do [ -e "$d/name" ] || continue; echo "$(basename "$d")|$(cat "$d/name")|$(cat "$d/type")|$(cat "$d/reserved_ebs")|$(cat "$d/usable_eb_size")|$(cat "$d/data_bytes")|$(cat "$d/upd_marker")"; done"#;

/// Default volumes included in pre-flash backup.
pub const DEFAULT_BACKUP_VOLUMES: &[&str] = &["uboot_a", "boot_a", "tee1", "tee2", "mcupm_a", "scp_a"];

/// Default volumes eligible for Restore (excludes board firmware tee1/tee2/mcupm_a/scp_a per P1-5).
pub const DEFAULT_RESTORE_VOLUMES: &[&str] = &["boot_a", "system_a", "uboot_a", "userdata"];

/// Board firmware volumes requiring explicit opt-in during Restore.
pub const FIRMWARE_OPT_IN_VOLUMES: &[&str] = &["tee1", "tee2", "mcupm_a", "scp_a"];

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct UbiVolume {
    pub dev: String,
    pub name: String,
    pub capacity: u64,
    pub used: u64,
    pub updating: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct TeeCheckResult {
    pub volume: String,
    pub present: bool,
    pub matches_8349: bool,
    pub reason: Option<String>,
}

/// Strictly quote a string for POSIX `/bin/sh` (rejects embedded NUL bytes defensively).
pub fn sh_quote(s: &str) -> String {
    let clean = s.replace('\0', "");
    format!("'{}'", clean.replace('\'', "'\\''"))
}

/// Ensure a UBI device path strictly matches `/dev/ubi0_<digits>`.
pub fn assert_ubi_dev_path(dev: &str) -> Result<(), String> {
    let suffix = dev
        .strip_prefix("/dev/ubi0_")
        .ok_or_else(|| format!("unsafe UBI device path '{dev}'"))?;
    if suffix.is_empty() || !suffix.bytes().all(|b| b.is_ascii_digit()) {
        return Err(format!("unsafe UBI device path '{dev}'"));
    }
    Ok(())
}

/// Extract and validate a 64-hex SHA-256 digest from `sha256sum` stdout.
pub fn require_sha256_hex(stdout: &str, label: &str) -> Result<String, String> {
    let token = stdout
        .split_whitespace()
        .next()
        .ok_or_else(|| format!("missing sha256sum output for {label}"))?
        .to_ascii_lowercase();
    if token.len() != 64 || !token.bytes().all(|b| b.is_ascii_hexdigit()) {
        return Err(format!("invalid SHA-256 '{token}' for {label}"));
    }
    Ok(token)
}

/// Parse `UBI_LIST_CMD` stdout into a map keyed by volume name (`uboot_a`, `boot_a`, ...).
pub fn parse_volumes(raw: &str) -> BTreeMap<String, UbiVolume> {
    let mut out = BTreeMap::new();
    for line in raw.lines() {
        let parts: Vec<&str> = line.trim().split('|').collect();
        if parts.len() != 7 {
            continue;
        }
        let dev_base = parts[0];
        let Some(id_str) = dev_base.strip_prefix("ubi0_") else {
            continue;
        };
        if id_str.parse::<u32>().is_err() {
            continue;
        }
        let name = parts[1].trim().to_string();
        let (Ok(reserved_ebs), Ok(usable_eb_size), Ok(used)) = (
            parts[3].trim().parse::<u64>(),
            parts[4].trim().parse::<u64>(),
            parts[5].trim().parse::<u64>(),
        ) else {
            continue;
        };
        out.insert(
            name.clone(),
            UbiVolume {
                dev: format!("/dev/{dev_base}"),
                name,
                capacity: reserved_ebs.saturating_mul(usable_eb_size),
                used,
                updating: parts[6].trim() != "0",
            },
        );
    }
    out
}

pub fn is_usable_uboot_rollback(vol: Option<&UbiVolume>) -> bool {
    matches!(vol, Some(v) if !v.updating && (v.used as usize) >= UBOOT_SIZE)
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct WritePlanItem {
    pub volume: String,
    pub dev: String,
    pub label: String,
    pub stage_path: String,
    pub size: u64,
    pub sha256: String,
    pub is_uboot_a: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct FrozenWritePlan {
    pub board: String,
    pub mode: String,
    pub items: Vec<WritePlanItem>,
    pub seed_names: Vec<String>,
}

pub struct PlanArtifact<'a> {
    pub label: &'a str,
    pub size: u64,
    pub sha256: &'a str,
}

/// Build an ordered, capacity-checked write plan:
/// `tee1` / `tee2` (if upgrading) -> `boot_a` -> `system_a` -> `uboot_a` (ALWAYS LAST!).
#[allow(clippy::too_many_arguments)]
pub fn build_frozen_write_plan(
    board: &BoardSpec,
    mode: &str,
    volumes: &BTreeMap<String, UbiVolume>,
    boot: PlanArtifact<'_>,
    system: PlanArtifact<'_>,
    uboot_a: PlanArtifact<'_>,
    tee_targets: &[(&str, PlanArtifact<'_>)],
    seed_names: Vec<String>,
) -> Result<FrozenWritePlan, String> {
    let mut items = Vec::new();
    let allow_dirty = mode == "repair";

    let mut push_vol = |vol_name: &str, art: PlanArtifact<'_>, stage_path: &str, is_uboot: bool| -> Result<(), String> {
        let vol = volumes
            .get(vol_name)
            .ok_or_else(|| format!("target volume '{vol_name}' not found on device"))?;
        assert_ubi_dev_path(&vol.dev)?;
        if vol.updating && !allow_dirty {
            return Err(format!(
                "volume '{vol_name}' has upd_marker=1 (interrupted write); switch to Repair mode"
            ));
        }
        if art.size == 0 || art.size > vol.capacity {
            return Err(format!(
                "{} ({} B) exceeds '{}' capacity ({} B)",
                art.label, art.size, vol_name, vol.capacity
            ));
        }
        items.push(WritePlanItem {
            volume: vol_name.to_string(),
            dev: vol.dev.clone(),
            label: art.label.to_string(),
            stage_path: stage_path.to_string(),
            size: art.size,
            sha256: art.sha256.to_string(),
            is_uboot_a: is_uboot,
        });
        Ok(())
    };

    for &(tname, ref tart) in tee_targets {
        push_vol(
            tname,
            PlanArtifact {
                label: tart.label,
                size: tart.size,
                sha256: tart.sha256,
            },
            &format!("/tmp/e64/{tname}.img"),
            false,
        )?;
    }

    push_vol("boot_a", boot, "/tmp/e64/boot_a.itb", false)?;
    push_vol("system_a", system, "/tmp/e64/system_a.sqfs", false)?;
    // uboot_a is ALWAYS written last so a failure earlier leaves the stock bootloader untouched.
    push_vol("uboot_a", uboot_a, "/tmp/e64/uboot_a.img", true)?;

    Ok(FrozenWritePlan {
        board: board.name.clone(),
        mode: mode.to_string(),
        items,
        seed_names,
    })
}
