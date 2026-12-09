// SPDX-License-Identifier: GPL-2.0-only
//! Flattened Device Tree (FDT) AST parser/serializer, embedded U-Boot DTB I2C patcher,
//! Linux 6.12 boot FIT validator, and RAM install-mode FIT patcher.

use sha2::{Digest, Sha256};

use crate::boards::{BoardSpec, BOOT_LIMIT, FIT_MAGIC};

const FDT_MAGIC: u32 = 0xd00d_feed;
const FDT_BEGIN_NODE: u32 = 1;
const FDT_END_NODE: u32 = 2;
const FDT_PROP: u32 = 3;
const FDT_NOP: u32 = 4;
const FDT_END: u32 = 9;

#[derive(Debug, Clone)]
pub struct FdtProp {
    pub name: String,
    pub value: Vec<u8>,
}

#[derive(Debug, Clone)]
pub struct FdtNode {
    pub name: String,
    pub props: Vec<FdtProp>,
    pub children: Vec<FdtNode>,
}

#[derive(Debug, Clone)]
pub struct ParsedFdt {
    pub total_size: usize,
    pub off_mem_rsvmap: usize,
    pub mem_rsv_bytes: Vec<u8>,
    pub version: u32,
    pub last_comp_version: u32,
    pub boot_cpuid_phys: u32,
    pub root: FdtNode,
}

fn read_be32(buf: &[u8], off: usize) -> Result<u32, String> {
    if off + 4 > buf.len() {
        return Err(format!("FDT truncated u32 at 0x{off:x}"));
    }
    Ok(u32::from_be_bytes([buf[off], buf[off + 1], buf[off + 2], buf[off + 3]]))
}

fn read_cstr(buf: &[u8], off: usize) -> Result<(String, usize), String> {
    if off >= buf.len() {
        return Err(format!("FDT string offset 0x{off:x} out of bounds"));
    }
    let end = buf[off..]
        .iter()
        .position(|&b| b == 0)
        .map(|rel| off + rel)
        .ok_or_else(|| format!("FDT unterminated string at 0x{off:x}"))?;
    let s = String::from_utf8_lossy(&buf[off..end]).into_owned();
    Ok((s, end))
}

pub fn cstr_list(items: &[&str]) -> Vec<u8> {
    let mut out = Vec::new();
    for s in items {
        out.extend_from_slice(s.as_bytes());
        out.push(0);
    }
    out
}

pub fn u32_be(v: u32) -> Vec<u8> {
    v.to_be_bytes().to_vec()
}

pub fn parse_fdt_tree(blob: &[u8]) -> Result<ParsedFdt, String> {
    if blob.len() < 40 {
        return Err("FDT shorter than 40-byte header".to_string());
    }
    if read_be32(blob, 0)? != FDT_MAGIC {
        return Err("FDT missing 0xd00dfeed magic".to_string());
    }
    let total_size = read_be32(blob, 4)? as usize;
    let off_dt_struct = read_be32(blob, 8)? as usize;
    let off_dt_strings = read_be32(blob, 12)? as usize;
    let off_mem_rsvmap = read_be32(blob, 16)? as usize;
    let version = read_be32(blob, 20)?;
    let last_comp_version = read_be32(blob, 24)?;
    let boot_cpuid_phys = read_be32(blob, 28)?;
    let size_dt_strings = read_be32(blob, 32)? as usize;
    let size_dt_struct = read_be32(blob, 36)? as usize;

    if total_size < 40 || total_size > blob.len() {
        return Err(format!("FDT totalsize {total_size} exceeds buffer {}", blob.len()));
    }
    if off_dt_struct < 40
        || off_dt_struct + size_dt_struct > total_size
        || off_dt_strings + size_dt_strings > total_size
        || off_mem_rsvmap < 40
        || off_mem_rsvmap > off_dt_struct
    {
        return Err("FDT section bounds invalid".to_string());
    }

    let mem_rsv_bytes = blob[off_mem_rsvmap..off_dt_struct].to_vec();
    let struct_slice = &blob[off_dt_struct..off_dt_struct + size_dt_struct];
    let strings_slice = &blob[off_dt_strings..off_dt_strings + size_dt_strings];

    let mut pos = 0usize;
    let mut stack: Vec<FdtNode> = Vec::new();
    let mut root: Option<FdtNode> = None;

    while pos < struct_slice.len() {
        let token = read_be32(struct_slice, pos)?;
        pos += 4;
        match token {
            FDT_BEGIN_NODE => {
                let (name, nul) = read_cstr(struct_slice, pos)?;
                pos = (nul + 4) & !3;
                stack.push(FdtNode {
                    name,
                    props: Vec::new(),
                    children: Vec::new(),
                });
            }
            FDT_END_NODE => {
                let finished = stack
                    .pop()
                    .ok_or_else(|| "FDT unexpected END_NODE".to_string())?;
                if let Some(parent) = stack.last_mut() {
                    parent.children.push(finished);
                } else {
                    root = Some(finished);
                }
            }
            FDT_PROP => {
                let len = read_be32(struct_slice, pos)? as usize;
                let nameoff = read_be32(struct_slice, pos + 4)? as usize;
                pos += 8;
                let (name, _) = read_cstr(strings_slice, nameoff)?;
                if pos + len > struct_slice.len() {
                    return Err(format!("FDT property {name} truncated"));
                }
                let value = struct_slice[pos..pos + len].to_vec();
                pos = (pos + len + 3) & !3;
                let top = stack
                    .last_mut()
                    .ok_or_else(|| format!("FDT property {name} outside node"))?;
                top.props.push(FdtProp { name, value });
            }
            FDT_NOP => {}
            FDT_END => break,
            other => return Err(format!("FDT unknown token 0x{other:x}")),
        }
    }

    if !stack.is_empty() {
        return Err("FDT unclosed node stack".to_string());
    }
    let root = root.ok_or_else(|| "FDT missing root node".to_string())?;
    Ok(ParsedFdt {
        total_size,
        off_mem_rsvmap,
        mem_rsv_bytes,
        version,
        last_comp_version,
        boot_cpuid_phys,
        root,
    })
}

pub fn serialize_fdt_tree(fdt: &ParsedFdt, fixed_total_size: Option<usize>) -> Result<Vec<u8>, String> {
    let mut struct_buf: Vec<u8> = Vec::new();
    let mut strings_buf: Vec<u8> = Vec::new();
    let mut string_offsets: std::collections::HashMap<String, u32> = std::collections::HashMap::new();

    fn intern(
        name: &str,
        strings_buf: &mut Vec<u8>,
        string_offsets: &mut std::collections::HashMap<String, u32>,
    ) -> u32 {
        if let Some(&off) = string_offsets.get(name) {
            return off;
        }
        let off = strings_buf.len() as u32;
        strings_buf.extend_from_slice(name.as_bytes());
        strings_buf.push(0);
        string_offsets.insert(name.to_string(), off);
        off
    }

    #[allow(clippy::manual_is_multiple_of)]
    fn emit_node(
        node: &FdtNode,
        struct_buf: &mut Vec<u8>,
        strings_buf: &mut Vec<u8>,
        string_offsets: &mut std::collections::HashMap<String, u32>,
    ) {
        struct_buf.extend_from_slice(&FDT_BEGIN_NODE.to_be_bytes());
        struct_buf.extend_from_slice(node.name.as_bytes());
        struct_buf.push(0);
        while struct_buf.len() % 4 != 0 {
            struct_buf.push(0);
        }
        for p in &node.props {
            let nameoff = intern(&p.name, strings_buf, string_offsets);
            struct_buf.extend_from_slice(&FDT_PROP.to_be_bytes());
            struct_buf.extend_from_slice(&(p.value.len() as u32).to_be_bytes());
            struct_buf.extend_from_slice(&nameoff.to_be_bytes());
            struct_buf.extend_from_slice(&p.value);
            while struct_buf.len() % 4 != 0 {
                struct_buf.push(0);
            }
        }
        for c in &node.children {
            emit_node(c, struct_buf, strings_buf, string_offsets);
        }
        struct_buf.extend_from_slice(&FDT_END_NODE.to_be_bytes());
    }

    emit_node(&fdt.root, &mut struct_buf, &mut strings_buf, &mut string_offsets);
    struct_buf.extend_from_slice(&FDT_END.to_be_bytes());

    let off_mem_rsvmap = fdt.off_mem_rsvmap.max(40);
    let mem_rsv = if fdt.mem_rsv_bytes.is_empty() {
        vec![0u8; 16]
    } else {
        fdt.mem_rsv_bytes.clone()
    };
    let off_dt_struct = off_mem_rsvmap + mem_rsv.len();
    let off_dt_strings = off_dt_struct + struct_buf.len();
    let min_total = off_dt_strings + strings_buf.len();

    let final_total = match fixed_total_size {
        Some(fixed) => {
            if min_total > fixed {
                return Err(format!(
                    "Patched FDT ({min_total} B) exceeds fixed totalsize ({fixed} B)"
                ));
            }
            fixed
        }
        None => min_total,
    };

    let mut out = vec![0u8; final_total];
    out[0..4].copy_from_slice(&FDT_MAGIC.to_be_bytes());
    out[4..8].copy_from_slice(&(final_total as u32).to_be_bytes());
    out[8..12].copy_from_slice(&(off_dt_struct as u32).to_be_bytes());
    out[12..16].copy_from_slice(&(off_dt_strings as u32).to_be_bytes());
    out[16..20].copy_from_slice(&(off_mem_rsvmap as u32).to_be_bytes());
    out[20..24].copy_from_slice(&fdt.version.to_be_bytes());
    out[24..28].copy_from_slice(&fdt.last_comp_version.to_be_bytes());
    out[28..32].copy_from_slice(&fdt.boot_cpuid_phys.to_be_bytes());
    out[32..36].copy_from_slice(&(strings_buf.len() as u32).to_be_bytes());
    out[36..40].copy_from_slice(&(struct_buf.len() as u32).to_be_bytes());

    out[off_mem_rsvmap..off_mem_rsvmap + mem_rsv.len()].copy_from_slice(&mem_rsv);
    out[off_dt_struct..off_dt_struct + struct_buf.len()].copy_from_slice(&struct_buf);
    out[off_dt_strings..off_dt_strings + strings_buf.len()].copy_from_slice(&strings_buf);
    Ok(out)
}

impl FdtNode {
    pub fn find_path(&self, path: &str) -> Option<&FdtNode> {
        let mut cur = self;
        for seg in path.split('/').filter(|s| !s.is_empty()) {
            cur = cur.children.iter().find(|c| c.name == seg)?;
        }
        Some(cur)
    }

    pub fn find_path_mut(&mut self, path: &str) -> Option<&mut FdtNode> {
        let mut cur = self;
        for seg in path.split('/').filter(|s| !s.is_empty()) {
            cur = cur.children.iter_mut().find(|c| c.name == seg)?;
        }
        Some(cur)
    }

    pub fn get_prop(&self, name: &str) -> Option<&[u8]> {
        self.props.iter().find(|p| p.name == name).map(|p| p.value.as_slice())
    }

    pub fn set_prop(&mut self, name: &str, value: Vec<u8>) {
        if let Some(existing) = self.props.iter_mut().find(|p| p.name == name) {
            existing.value = value;
        } else {
            self.props.push(FdtProp {
                name: name.to_string(),
                value,
            });
        }
    }

    fn max_phandle(&self) -> u32 {
        let mut max_p = 0u32;
        for p in &self.props {
            if (p.name == "phandle" || p.name == "linux,phandle") && p.value.len() == 4 {
                let v = u32::from_be_bytes([p.value[0], p.value[1], p.value[2], p.value[3]]);
                max_p = max_p.max(v);
            }
        }
        for c in &self.children {
            max_p = max_p.max(c.max_phandle());
        }
        max_p
    }
}

pub struct EmbeddedDtbI2cPatch<'a> {
    pub i2c_node_path: &'a str,
    pub pinctrl_subnode_name: &'a str,
    pub i2c_group: &'a str,
    pub pins: [&'a str; 2],
}

/// Enable the Vol+ button I2C controller inside U-Boot's embedded DTB while preserving exact `totalsize`.
pub fn patch_embedded_uboot_dtb(
    dtb_bytes: &[u8],
    cfg: &EmbeddedDtbI2cPatch<'_>,
) -> Result<Vec<u8>, String> {
    let mut fdt = parse_fdt_tree(dtb_bytes)?;
    let orig_total = fdt.total_size;

    // Verify target I2C node exists before modifying anything
    if fdt.root.find_path(cfg.i2c_node_path).is_none() {
        return Err(format!("embedded DTB missing {}", cfg.i2c_node_path));
    }

    let next_phandle = fdt.root.max_phandle() + 1;

    // Locate pinctrl node (compatible containing "pinctrl" or name starting with "pinctrl@")
    fn find_pinctrl_mut(node: &mut FdtNode) -> Option<&mut FdtNode> {
        if node.name.starts_with("pinctrl") {
            return Some(node);
        }
        if let Some(comp) = node.get_prop("compatible") {
            if String::from_utf8_lossy(comp).contains("pinctrl") {
                return Some(node);
            }
        }
        for c in &mut node.children {
            if let Some(found) = find_pinctrl_mut(c) {
                return Some(found);
            }
        }
        None
    }

    let pinctrl = find_pinctrl_mut(&mut fdt.root)
        .ok_or_else(|| "embedded DTB missing pinctrl node".to_string())?;

    // Insert or replace the I2C pinctrl subnode
    pinctrl.children.retain(|c| c.name != cfg.pinctrl_subnode_name);
    pinctrl.children.push(FdtNode {
        name: cfg.pinctrl_subnode_name.to_string(),
        props: vec![
            FdtProp {
                name: "phandle".to_string(),
                value: u32_be(next_phandle),
            },
            FdtProp {
                name: "linux,phandle".to_string(),
                value: u32_be(next_phandle),
            },
        ],
        children: vec![FdtNode {
            name: "mux".to_string(),
            props: vec![
                FdtProp {
                    name: "groups".to_string(),
                    value: cstr_list(&[cfg.i2c_group]),
                },
                FdtProp {
                    name: "function".to_string(),
                    value: cstr_list(&["i2c"]),
                },
                FdtProp {
                    name: "pins".to_string(),
                    value: cstr_list(&cfg.pins),
                },
            ],
            children: Vec::new(),
        }],
    });

    // Enable the I2C node and bind pinctrl-0
    let i2c = fdt
        .root
        .find_path_mut(cfg.i2c_node_path)
        .ok_or_else(|| format!("embedded DTB missing {}", cfg.i2c_node_path))?;
    i2c.set_prop("status", cstr_list(&["okay"]));
    i2c.set_prop("pinctrl-names", cstr_list(&["default"]));
    i2c.set_prop("pinctrl-0", u32_be(next_phandle));
    i2c.set_prop("clock-frequency", u32_be(100_000));

    let patched = serialize_fdt_tree(&fdt, Some(orig_total))?;
    if patched.len() != dtb_bytes.len() {
        return Err(format!(
            "patched embedded DTB size mismatch ({} vs {})",
            patched.len(),
            dtb_bytes.len()
        ));
    }
    Ok(patched)
}

/// Locate a property's validated raw value `(offset, len)` inside an FDT buffer.
fn locate_fdt_prop_span(blob: &[u8], target_path: &str, prop_name: &str) -> Result<(usize, usize), String> {
    if blob.len() < 40 || read_be32(blob, 0)? != FDT_MAGIC {
        return Err("invalid FDT header".to_string());
    }
    let total_size = read_be32(blob, 4)? as usize;
    let off_struct = read_be32(blob, 8)? as usize;
    let off_strings = read_be32(blob, 12)? as usize;
    let size_strings = read_be32(blob, 32)? as usize;
    let size_struct = read_be32(blob, 36)? as usize;
    let end_struct = off_struct
        .checked_add(size_struct)
        .filter(|&e| e <= blob.len())
        .ok_or("FDT struct section out of bounds")?;
    let end_strings = off_strings
        .checked_add(size_strings)
        .filter(|&e| e <= blob.len())
        .ok_or("FDT strings section out of bounds")?;
    if total_size > blob.len() {
        return Err("FDT total_size exceeds buffer".to_string());
    }
    let strings = &blob[off_strings..end_strings];
    let mut pos = off_struct;
    let mut names: Vec<String> = Vec::new();

    while pos < end_struct {
        let token = read_be32(blob, pos)?;
        pos += 4;
        match token {
            FDT_BEGIN_NODE => {
                let (name, nul) = read_cstr(blob, pos)?;
                pos = (nul + 4) & !3;
                names.push(name);
            }
            FDT_END_NODE => {
                names.pop();
            }
            FDT_PROP => {
                let len = read_be32(blob, pos)? as usize;
                let nameoff = read_be32(blob, pos + 4)? as usize;
                pos += 8;
                let val_end = pos
                    .checked_add(len)
                    .filter(|&e| e <= end_struct)
                    .ok_or("FDT property value exceeds struct section")?;
                let (name, _) = read_cstr(strings, nameoff)?;
                let cur_path = if names.len() <= 1 {
                    "/".to_string()
                } else {
                    format!("/{}", names[1..].join("/"))
                };
                if cur_path == target_path && name == prop_name {
                    return Ok((pos, len));
                }
                pos = (val_end + 3) & !3;
            }
            FDT_NOP => {}
            FDT_END => break,
            other => return Err(format!("FDT invalid token 0x{other:x}")),
        }
    }
    Err(format!("FDT missing property {target_path}/{prop_name}"))
}

struct FitSpans {
    dtb_off: usize,
    dtb_len: usize,
    im_off: usize,
    hash_span: Option<(usize, usize)>,
}

fn validate_fit_spans(fit_bytes: &[u8], board: &BoardSpec) -> Result<FitSpans, String> {
    if fit_bytes.len() < 40 || fit_bytes[..4] != FIT_MAGIC {
        return Err("boot image does not start with FIT magic 0xd00dfeed".to_string());
    }
    if fit_bytes.len() > BOOT_LIMIT {
        return Err(format!("boot FIT ({} B) exceeds 16 MiB boot_a limit", fit_bytes.len()));
    }
    let (dtb_off, dtb_len) = locate_fdt_prop_span(fit_bytes, "/images/fdt-1", "data")?;
    let dtb = &fit_bytes[dtb_off..dtb_off + dtb_len];

    let hash_span = locate_fdt_prop_span(fit_bytes, "/images/fdt-1/hash-1", "value").ok();
    if let Some((h_off, 32)) = hash_span {
        if Sha256::digest(dtb).as_slice() != &fit_bytes[h_off..h_off + 32] {
            return Err("boot FIT /images/fdt-1/hash-1 SHA-256 mismatch".to_string());
        }
    }

    let (comp_off, comp_len) = locate_fdt_prop_span(dtb, "/", "compatible")?;
    let compatibles: Vec<String> = dtb[comp_off..comp_off + comp_len]
        .split(|&b| b == 0)
        .filter(|s| !s.is_empty())
        .map(|s| String::from_utf8_lossy(s).into_owned())
        .collect();
    if !compatibles.iter().any(|c| c == &board.compatible) {
        return Err(format!(
            "boot FIT compatible [{}] does not match {} ({})",
            compatibles.join(", "),
            board.name,
            board.compatible
        ));
    }

    let (im_off, im_len) = locate_fdt_prop_span(dtb, "/chosen", "echo64,install-mode")?;
    if im_len != 4 {
        return Err("boot FIT /chosen/echo64,install-mode must be a 4-byte u32".to_string());
    }
    let install_mode = read_be32(dtb, im_off)?;
    if install_mode != 0 {
        return Err(format!(
            "NAND boot FIT must have echo64,install-mode = <0>, found <{install_mode}>"
        ));
    }
    Ok(FitSpans { dtb_off, dtb_len, im_off, hash_span })
}

/// Validate a Linux 6.12 NAND `boot_a` FIT image for the target board.
pub fn validate_nand_boot_fit(fit_bytes: &[u8], board: &BoardSpec) -> Result<(), String> {
    validate_fit_spans(fit_bytes, board).map(|_| ())
}

/// Produce an in-memory RAM installer FIT with `/chosen/echo64,install-mode = <1>` and updated `hash-1`.
pub fn enable_fit_install_mode(fit_bytes: &[u8], board: &BoardSpec) -> Result<Vec<u8>, String> {
    let s = validate_fit_spans(fit_bytes, board)?;
    let (h_off, h_len) = s.hash_span.ok_or("boot FIT missing /images/fdt-1/hash-1/value")?;
    if h_len != 32 {
        return Err("boot FIT /images/fdt-1/hash-1 value must be 32 bytes".to_string());
    }
    let mut out = fit_bytes.to_vec();
    out[s.dtb_off + s.im_off..s.dtb_off + s.im_off + 4].copy_from_slice(&1u32.to_be_bytes());
    let new_hash = Sha256::digest(&out[s.dtb_off..s.dtb_off + s.dtb_len]);
    out[h_off..h_off + 32].copy_from_slice(new_hash.as_slice());
    Ok(out)
}
