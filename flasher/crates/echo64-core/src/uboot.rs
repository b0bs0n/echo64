// SPDX-License-Identifier: GPL-2.0-only
//! Canonical `uboot_a` verification, unlock patching, and RAM fastboot environment derivation.
//!
//! Matches `scripts/echo64lib.py` (`check_uboot`, `unlock_uboot`, `make_ram_uboot`) and
//! `scripts/echo64-migrate-ssh.py` (`cannoli_revert_only`) byte-for-byte.

use sha2::{Digest, Sha256};

use crate::boards::{
    boards_data, BoardName, BoardSpec, ENV_BOOTDELAY_NEW, ENV_BOOTDELAY_OLD, ENV_MTK_BOOT_NEW,
    ENV_MTK_BOOT_OLD, FIT_MAGIC, PAYLOAD_OFF, SHADOW_MARKER, UBOOT_SIZE, UNLOCK_NEW, UNLOCK_POFF,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BranchClass {
    SlotA,
    SlotB,
    CannoliOnly,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ShaClass {
    Known,
    Unknown,
}

#[derive(Debug, Clone)]
pub struct UbootClassification {
    pub board: BoardName,
    pub unlocked: bool,
    pub branch_class: BranchClass,
    pub sha_class: ShaClass,
    pub input_sha256: String,
    pub label: String,
}

#[derive(Debug, Clone)]
pub struct CanonicalUbootResult {
    pub classification: UbootClassification,
    pub nand_image: Vec<u8>,
    pub nand_sha256: String,
    pub ram_image: Vec<u8>,
    pub ram_sha256: String,
}

#[derive(Debug, Clone, Copy, Default)]
pub struct CanonicalizeOptions {
    pub allow_unknown_sha_for_ram: bool,
    pub allow_unknown_sha_for_nand: bool,
}

fn contains_subslice(haystack: &[u8], needle: &[u8]) -> bool {
    haystack.windows(needle.len()).any(|w| w == needle)
}

fn payload_slice<'a>(data: &'a [u8], board: &BoardSpec) -> &'a [u8] {
    &data[PAYLOAD_OFF..PAYLOAD_OFF + board.payload_len]
}

fn update_payload_hash(img: &mut [u8], board: &BoardSpec) {
    let digest = Sha256::digest(payload_slice(img, board));
    img[board.hash_off..board.hash_off + 32].copy_from_slice(digest.as_slice());
}

/// Structurally verify a shadowed `uboot_a` image against `board` (does not check SHA allowlist).
pub fn check_uboot(data: &[u8], board: &BoardSpec) -> Result<UbootClassification, String> {
    if data.len() != UBOOT_SIZE {
        return Err(format!(
            "uboot_a size is {} B, expected {UBOOT_SIZE} B",
            data.len()
        ));
    }
    if data[..4] != FIT_MAGIC {
        return Err("uboot_a does not start with FIT magic 0xd00dfeed".to_string());
    }
    if !contains_subslice(data, SHADOW_MARKER) {
        return Err(
            "uboot_a is not a shadowed FIT (/images/archive/kernel-1 missing)".to_string(),
        );
    }

    let expected_hash = Sha256::digest(payload_slice(data, board));
    let actual_hash = &data[board.hash_off..board.hash_off + 32];
    if actual_hash != expected_hash.as_slice() {
        return Err(format!(
            "uboot_a payload hash mismatch at 0x{:x} (wrong board or corrupted image)",
            board.hash_off
        ));
    }

    let unlock_at = PAYLOAD_OFF + UNLOCK_POFF;
    let unlock_bytes = &data[unlock_at..unlock_at + 8];
    let unlocked = if unlock_bytes == UNLOCK_NEW {
        true
    } else if unlock_bytes == board.unlock_old {
        false
    } else {
        return Err(format!(
            "uboot_a unexpected unlock instruction at 0x{unlock_at:x}: {}",
            hex::encode(unlock_bytes)
        ));
    };

    let bdata = boards_data();
    let b0 = &data[board.branch_offs[0]..board.branch_offs[0] + 4];
    let b1 = &data[board.branch_offs[1]..board.branch_offs[1] + 4];
    let branch_class = if b0 == bdata.slot_a_branches[0] && b1 == bdata.slot_a_branches[1] {
        BranchClass::SlotA
    } else if b0 == bdata.slot_b_branches[0] && b1 == bdata.slot_b_branches[1] {
        BranchClass::SlotB
    } else if board.board == BoardName::Cannoli
        && b0 == bdata.only_pair[0]
        && b1 == bdata.only_pair[1]
    {
        BranchClass::CannoliOnly
    } else {
        return Err(format!(
            "uboot_a unrecognized slot branches at 0x{:x}/0x{:x}",
            board.branch_offs[0], board.branch_offs[1]
        ));
    };

    let bd_at = PAYLOAD_OFF + board.bootdelay_poff;
    let bd = &data[bd_at..bd_at + ENV_BOOTDELAY_OLD.len()];
    if bd != ENV_BOOTDELAY_OLD && bd != ENV_BOOTDELAY_NEW {
        return Err(format!("uboot_a unexpected bootdelay string at 0x{bd_at:x}"));
    }
    let mb_at = PAYLOAD_OFF + board.mtk_boot_poff;
    let mb = &data[mb_at..mb_at + ENV_MTK_BOOT_OLD.len()];
    if mb != ENV_MTK_BOOT_OLD && mb != ENV_MTK_BOOT_NEW {
        return Err(format!("uboot_a unexpected mtk_boot string at 0x{mb_at:x}"));
    }

    let input_sha256 = hex::encode(Sha256::digest(data));
    let (sha_class, label) = match bdata.known_uboot.get(&input_sha256) {
        Some(lbl) => (ShaClass::Known, lbl.clone()),
        None => (
            ShaClass::Unknown,
            format!(
                "{} {} ({:?})",
                board.name,
                if unlocked { "unlocked" } else { "locked" },
                branch_class
            ),
        ),
    };

    Ok(UbootClassification {
        board: board.board,
        unlocked,
        branch_class,
        sha_class,
        input_sha256,
        label,
    })
}

/// Normalize a verified `uboot_a` image into canonical unlocked slot-A NAND and RAM fastboot images.
pub fn canonicalize_uboot(
    input: &[u8],
    board: &BoardSpec,
    opts: CanonicalizeOptions,
) -> Result<CanonicalUbootResult, String> {
    let classification = check_uboot(input, board)?;
    let bdata = boards_data();

    if classification.sha_class == ShaClass::Unknown
        && !opts.allow_unknown_sha_for_ram
        && !opts.allow_unknown_sha_for_nand
    {
        return Err(format!(
            "unrecognized uboot_a SHA-256 {}; explicit opt-in required",
            &classification.input_sha256[..16]
        ));
    }

    let mut nand = input.to_vec();

    // Revert legacy cannoli single-slot TECHO5-only patches back to dual-slot slot-A baseline
    if classification.branch_class == BranchClass::CannoliOnly {
        for p in &bdata.cannoli_revert_only {
            let cur = &nand[p.off..p.off + p.old.len()];
            if cur == p.old {
                nand[p.off..p.off + p.new.len()].copy_from_slice(&p.new);
            } else if cur != p.new {
                return Err(format!(
                    "cannoli revert patch '{}' mismatch at 0x{:x}",
                    p.desc, p.off
                ));
            }
        }
    }

    // Ensure slot-A default branches on canonical NAND image
    if classification.branch_class == BranchClass::SlotB {
        nand[board.branch_offs[0]..board.branch_offs[0] + 4]
            .copy_from_slice(&bdata.slot_a_branches[0]);
        nand[board.branch_offs[1]..board.branch_offs[1] + 4]
            .copy_from_slice(&bdata.slot_a_branches[1]);
    }

    // Restore stock bootdelay/mtk_boot for persistent NAND (in case input was a RAM image)
    let bd_at = PAYLOAD_OFF + board.bootdelay_poff;
    nand[bd_at..bd_at + ENV_BOOTDELAY_OLD.len()].copy_from_slice(ENV_BOOTDELAY_OLD);
    let mb_at = PAYLOAD_OFF + board.mtk_boot_poff;
    nand[mb_at..mb_at + ENV_MTK_BOOT_OLD.len()].copy_from_slice(ENV_MTK_BOOT_OLD);

    // Apply 8-byte unlock patch
    let unlock_at = PAYLOAD_OFF + UNLOCK_POFF;
    nand[unlock_at..unlock_at + 8].copy_from_slice(&UNLOCK_NEW);
    update_payload_hash(&mut nand, board);
    check_uboot(&nand, board)?;

    // Derive RAM fastboot image (mtk_boot=fastboot usb 0; keep bootdelay=-2 so fastboot starts immediately!)
    let mut ram = nand.clone();
    ram[mb_at..mb_at + ENV_MTK_BOOT_NEW.len()].copy_from_slice(ENV_MTK_BOOT_NEW);
    update_payload_hash(&mut ram, board);
    check_uboot(&ram, board)?;

    let nand_sha256 = hex::encode(Sha256::digest(&nand));
    let ram_sha256 = hex::encode(Sha256::digest(&ram));

    Ok(CanonicalUbootResult {
        classification,
        nand_image: nand,
        nand_sha256,
        ram_image: ram,
        ram_sha256,
    })
}
