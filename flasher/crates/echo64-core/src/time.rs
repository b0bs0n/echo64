// SPDX-License-Identifier: GPL-2.0-only
//! Minimal pure-std UTC timestamp formatting (zero external timezone/calendar crates).

use std::time::{SystemTime, UNIX_EPOCH};

fn unix_secs_now() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0)
}

/// Howard Hinnant's civil-from-days algorithm: converts Unix seconds to `(Y, M, D, h, m, s)` UTC.
fn split_utc(secs: i64) -> (i64, u32, u32, u32, u32, u32) {
    let days = secs.div_euclid(86_400);
    let rem = secs.rem_euclid(86_400) as u32;
    let z = days + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = (z - era * 146_097) as u64;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let y = yoe as i64 + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = (doy - (153 * mp + 2) / 5 + 1) as u32;
    let m = (if mp < 10 { mp + 3 } else { mp - 9 }) as u32;
    let y = y + i64::from(m <= 2);
    (y, m, d, rem / 3600, (rem % 3600) / 60, rem % 60)
}

pub fn unix_to_rfc3339(secs: i64) -> String {
    let (y, mo, d, h, mi, s) = split_utc(secs);
    format!("{y:04}-{mo:02}-{d:02}T{h:02}:{mi:02}:{s:02}Z")
}

pub fn utc_now_rfc3339() -> String {
    unix_to_rfc3339(unix_secs_now())
}

pub fn utc_now_compact() -> String {
    let (y, mo, d, h, mi, s) = split_utc(unix_secs_now());
    format!("{y:04}{mo:02}{d:02}T{h:02}{mi:02}{s:02}Z")
}

pub fn utc_now_hms() -> String {
    let (_, _, _, h, mi, s) = split_utc(unix_secs_now());
    format!("{h:02}:{mi:02}:{s:02}")
}
