// SPDX-License-Identifier: GPL-2.0-only
//! Clean-room SquashFS v4.0 + ZSTD filesystem builder (little-endian, 256 KiB blocks).
//!
//! Layout matches Linux 6.12 `fs/squashfs` and `mksquashfs -comp zstd -b 262144 -no-exports`:
//! - 96-byte superblock (`hsqs`, version 4.0, compressor=6 ZSTD, NO comp-opts block,
//!   `SQUASHFS_COMP_OPT` clear, `SQUASHFS_EXPORT` clear, `SQUASHFS_DUPLICATE | SQUASHFS_NO_XATTRS`).
//! - Data blocks + packed fragment blocks (with SHA-256 deduplication).
//! - ZSTD-compressed 8 KiB metadata blocks for inode table, directory table, fragment table,
//!   and UID/GID ID table, followed by 4 KiB zero-padding.

use std::collections::{BTreeMap, BTreeSet, HashMap};

use sha2::{Digest, Sha256};

use super::zstd_compress;

pub const SQFS_MAGIC: u32 = 0x7371_7368; // "hsqs"
pub const SQFS_BLOCK_SIZE: usize = 262_144; // 256 KiB
pub const SQFS_BLOCK_LOG: u16 = 18;
pub const SQFS_META_SIZE: usize = 8192;
pub const SQFS_COMP_ZSTD: u16 = 6;
pub const SQFS_UNCOMPRESSED_BLOCK_BIT: u32 = 1 << 24;
pub const SQFS_UNCOMPRESSED_META_BIT: u16 = 0x8000;
pub const SQFS_INVALID_FRAG: u32 = 0xffff_ffff;
pub const SQFS_INVALID_XATTR: u32 = 0xffff_ffff;
pub const SQFS_INVALID_BLK: u64 = 0xffff_ffff_ffff_ffff;

// Superblock flags
const FLAG_DUPLICATE: u16 = 1 << 6;
const FLAG_NO_XATTRS: u16 = 1 << 9;

// Inode types
const TYPE_BASIC_DIR: u16 = 1;
const TYPE_BASIC_FILE: u16 = 2;
const TYPE_BASIC_SYMLINK: u16 = 3;
const TYPE_BASIC_BLK: u16 = 4;
const TYPE_BASIC_CHR: u16 = 5;
const TYPE_BASIC_FIFO: u16 = 6;
const TYPE_EXT_DIR: u16 = 8;
const TYPE_EXT_FILE: u16 = 9;

#[derive(Debug, Clone)]
pub enum NodeKind {
    Dir,
    File(Vec<u8>),
    Symlink(String),
    Hardlink(String),
    ChrDev { major: u32, minor: u32 },
    BlkDev { major: u32, minor: u32 },
    Fifo,
}

#[derive(Debug, Clone)]
pub struct VfsNode {
    pub kind: NodeKind,
    pub mode: u16,
    pub uid: u32,
    pub gid: u32,
    pub uname: Option<String>,
    pub gname: Option<String>,
    pub mtime: u32,
}

pub fn normalize_path(raw: &str) -> String {
    let mut parts: Vec<&str> = Vec::new();
    for seg in raw.split('/') {
        if seg.is_empty() || seg == "." {
            continue;
        }
        if seg == ".." {
            parts.pop();
        } else {
            parts.push(seg);
        }
    }
    parts.join("/")
}

fn encode_rdev(major: u32, minor: u32) -> u32 {
    ((major & 0xfff) << 8) | (minor & 0xff) | ((minor & !0xff) << 12)
}

/// Writes 8 KiB ZSTD-compressed metadata blocks and records each block's offset.
struct MetaWriter {
    level: i32,
    buf: Vec<u8>,
    out: Vec<u8>,
    block_offsets: Vec<u32>,
}

impl MetaWriter {
    fn new(level: i32) -> Self {
        Self {
            level,
            buf: Vec::with_capacity(SQFS_META_SIZE),
            out: Vec::new(),
            block_offsets: Vec::new(),
        }
    }

    fn current_pos(&mut self) -> Result<(u32, u16), String> {
        if self.buf.len() == SQFS_META_SIZE {
            self.flush_block()?;
        }
        Ok((self.out.len() as u32, self.buf.len() as u16))
    }

    fn write_bytes(&mut self, mut data: &[u8]) -> Result<(), String> {
        while !data.is_empty() {
            let space = SQFS_META_SIZE - self.buf.len();
            if space == 0 {
                self.flush_block()?;
                continue;
            }
            let take = space.min(data.len());
            self.buf.extend_from_slice(&data[..take]);
            data = &data[take..];
            if self.buf.len() == SQFS_META_SIZE {
                self.flush_block()?;
            }
        }
        Ok(())
    }

    fn flush_block(&mut self) -> Result<(), String> {
        if self.buf.is_empty() {
            return Ok(());
        }
        let blk_off = self.out.len() as u32;
        self.block_offsets.push(blk_off);
        let compressed = zstd_compress(&self.buf, self.level)?;
        if compressed.len() < self.buf.len() && compressed.len() < SQFS_META_SIZE {
            let hdr = compressed.len() as u16;
            self.out.extend_from_slice(&hdr.to_le_bytes());
            self.out.extend_from_slice(&compressed);
        } else {
            let hdr = (self.buf.len() as u16) | SQFS_UNCOMPRESSED_META_BIT;
            self.out.extend_from_slice(&hdr.to_le_bytes());
            self.out.extend_from_slice(&self.buf);
        }
        self.buf.clear();
        Ok(())
    }

    fn finish(mut self) -> Result<(Vec<u8>, Vec<u32>), String> {
        self.flush_block()?;
        Ok((self.out, self.block_offsets))
    }
}

struct FragmentEntry {
    start_block: u64,
    size_field: u32,
}

#[derive(Clone, Copy)]
struct EmittedInode {
    inode_num: u32,
    meta_block: u32,
    meta_offset: u16,
    basic_type: u16,
}

impl EmittedInode {
    fn inode_ref(&self) -> u64 {
        ((self.meta_block as u64) << 16) | (self.meta_offset as u64)
    }
}

pub struct SqfsBuilder {
    pub mkfs_time: u32,
    pub zstd_level: i32,
    pub nodes: BTreeMap<String, VfsNode>,
}

impl SqfsBuilder {
    pub fn new(mkfs_time: u32, zstd_level: i32) -> Self {
        let mut nodes = BTreeMap::new();
        nodes.insert(
            String::new(),
            VfsNode {
                kind: NodeKind::Dir,
                mode: 0o755,
                uid: 0,
                gid: 0,
                uname: None,
                gname: None,
                mtime: mkfs_time,
            },
        );
        Self {
            mkfs_time,
            zstd_level: zstd_level.clamp(1, 19),
            nodes,
        }
    }

    /// Walk all parent directory components of `norm_path` following in-VFS symlinks.
    /// When `create_missing` is true, creates absent parent dirs; otherwise returns `Err` if missing.
    fn walk_parents(&mut self, norm_path: &str, create_missing: bool) -> Result<String, String> {
        if norm_path.is_empty() {
            return Ok(String::new());
        }
        let segs: Vec<&str> = norm_path.split('/').collect();
        let leaf = segs[segs.len() - 1];
        let mut cur = String::new();
        let mut pending: Vec<String> = segs[..segs.len() - 1].iter().map(|s| (*s).to_string()).collect();
        let (mut hops, mut idx) = (0usize, 0usize);

        while idx < pending.len() {
            let seg = pending[idx].clone();
            idx += 1;
            if seg.is_empty() || seg == "." {
                continue;
            }
            if seg == ".." {
                cur = cur.rsplit_once('/').map(|(p, _)| p.to_string()).unwrap_or_default();
                continue;
            }
            let next = if cur.is_empty() { seg } else { format!("{cur}/{seg}") };
            match self.nodes.get(&next).map(|n| &n.kind) {
                Some(NodeKind::Dir) => cur = next,
                Some(NodeKind::Symlink(target)) => {
                    hops += 1;
                    if hops > 16 {
                        return Err(format!("symlink loop while resolving parent of '{norm_path}'"));
                    }
                    let target = target.clone();
                    if target.starts_with('/') {
                        cur.clear();
                    }
                    let mut rewritten: Vec<String> = target
                        .split('/')
                        .filter(|s| !s.is_empty())
                        .map(str::to_string)
                        .collect();
                    rewritten.extend_from_slice(&pending[idx..]);
                    pending = rewritten;
                    idx = 0;
                }
                None if create_missing => {
                    self.nodes.insert(
                        next.clone(),
                        VfsNode {
                            kind: NodeKind::Dir,
                            mode: 0o755,
                            uid: 0,
                            gid: 0,
                            uname: None,
                            gname: None,
                            mtime: self.mkfs_time,
                        },
                    );
                    cur = next;
                }
                None => return Err(format!("missing parent '{next}'")),
                Some(_) => {
                    return Err(format!("cannot create '{norm_path}': parent '{next}' is not a directory"));
                }
            }
        }
        Ok(if cur.is_empty() { leaf.to_string() } else { format!("{cur}/{leaf}") })
    }

    pub fn upsert(&mut self, raw_path: &str, node: VfsNode) -> Result<(), String> {
        let norm = normalize_path(raw_path);
        if norm.is_empty() {
            if let Some(root) = self.nodes.get_mut("") {
                if matches!(node.kind, NodeKind::Dir) {
                    root.mode = node.mode;
                    root.uid = node.uid;
                    root.gid = node.gid;
                    root.mtime = node.mtime;
                }
            }
            return Ok(());
        }
        let resolved = self.walk_parents(&norm, true)?;

        // Alpine apk semantics: a directory entry targeting an existing directory symlink
        // preserves the symlink and ensures the target directory exists.
        if matches!(node.kind, NodeKind::Dir) {
            if let Some(VfsNode { kind: NodeKind::Symlink(target), .. }) = self.nodes.get(&resolved).cloned() {
                let target_norm = if target.starts_with('/') {
                    normalize_path(&target)
                } else {
                    let parent = resolved.rsplit_once('/').map(|(p, _)| p).unwrap_or("");
                    normalize_path(&format!("{parent}/{target}"))
                };
                if !target_norm.is_empty() && !self.nodes.contains_key(&target_norm) {
                    let resolved_target = self.walk_parents(&target_norm, true)?;
                    self.nodes.entry(resolved_target).or_insert(node);
                }
                return Ok(());
            }
        } else if matches!(self.nodes.get(&resolved).map(|n| &n.kind), Some(NodeKind::Dir)) {
            self.remove_prefix(&resolved);
        }

        self.nodes.insert(resolved, node);
        Ok(())
    }

    /// Resolve an existing path from `/` by following in-VFS symlinks without mutating the tree.
    pub fn resolve_existing_path(&self, raw_path: &str) -> Option<String> {
        let norm = normalize_path(raw_path);
        if norm.is_empty() {
            return self.nodes.contains_key("").then(String::new);
        }
        let segs: Vec<&str> = norm.split('/').collect();
        let leaf = segs[segs.len() - 1];
        let mut cur = String::new();
        let mut pending: Vec<String> = segs[..segs.len() - 1].iter().map(|s| (*s).to_string()).collect();
        let (mut hops, mut idx) = (0usize, 0usize);
        while idx < pending.len() {
            let seg = pending[idx].clone();
            idx += 1;
            if seg.is_empty() || seg == "." {
                continue;
            }
            if seg == ".." {
                cur = cur.rsplit_once('/').map(|(p, _)| p.to_string()).unwrap_or_default();
                continue;
            }
            let next = if cur.is_empty() { seg } else { format!("{cur}/{seg}") };
            match self.nodes.get(&next).map(|n| &n.kind) {
                Some(NodeKind::Dir) => cur = next,
                Some(NodeKind::Symlink(target)) => {
                    hops += 1;
                    if hops > 16 {
                        return None;
                    }
                    if target.starts_with('/') {
                        cur.clear();
                    }
                    let mut rewritten: Vec<String> = target
                        .split('/')
                        .filter(|s| !s.is_empty())
                        .map(str::to_string)
                        .collect();
                    rewritten.extend_from_slice(&pending[idx..]);
                    pending = rewritten;
                    idx = 0;
                }
                _ => return None,
            }
        }
        let final_path = if cur.is_empty() { leaf.to_string() } else { format!("{cur}/{leaf}") };
        self.nodes.contains_key(&final_path).then_some(final_path)
    }

    pub fn has_reachable_path(&self, raw_path: &str) -> bool {
        self.resolve_existing_path(raw_path).is_some()
    }

    pub fn remove_prefix(&mut self, raw_path: &str) {
        let target = self
            .resolve_existing_path(raw_path)
            .unwrap_or_else(|| normalize_path(raw_path));
        if target.is_empty() {
            return;
        }
        let prefix = format!("{target}/");
        self.nodes.retain(|k, _| k != &target && !k.starts_with(&prefix));
    }

    fn parse_id_map(&self, path: &str) -> HashMap<String, u32> {
        let mut map = HashMap::new();
        if let Some(VfsNode { kind: NodeKind::File(bytes), .. }) = self.nodes.get(path) {
            if let Ok(text) = std::str::from_utf8(bytes) {
                for line in text.lines() {
                    let mut cols = line.split(':');
                    if let (Some(name), Some(_), Some(id_s)) = (cols.next(), cols.next(), cols.next()) {
                        if let Ok(id) = id_s.parse::<u32>() {
                            map.entry(name.to_string()).or_insert(id);
                        }
                    }
                }
            }
        }
        map
    }

    pub fn build(&self) -> Result<Vec<u8>, String> {
        let (umap, gmap) = (self.parse_id_map("etc/passwd"), self.parse_id_map("etc/group"));

        // Build directory -> sorted children map (BTreeMap keys already sort siblings by ASCII basename)
        let mut children: BTreeMap<String, Vec<String>> = BTreeMap::new();
        children.insert(String::new(), Vec::new());
        for (path, node) in &self.nodes {
            if matches!(node.kind, NodeKind::Dir) {
                children.entry(path.clone()).or_default();
            }
            if !path.is_empty() {
                let parent = path.rsplit_once('/').map(|(p, _)| p.to_string()).unwrap_or_default();
                children.entry(parent).or_default().push(path.clone());
            }
        }

        // Resolve hardlink targets (following symlinked directory parents!) and compute nlinks
        let mut resolved_hardlinks: HashMap<String, String> = HashMap::new();
        let mut hardlink_counts: HashMap<String, u32> = HashMap::new();
        for (path, node) in &self.nodes {
            if let NodeKind::Hardlink(raw_target) = &node.kind {
                let mut cur = self
                    .resolve_existing_path(raw_target)
                    .unwrap_or_else(|| normalize_path(raw_target));
                for _ in 0..8 {
                    match self.nodes.get(&cur) {
                        Some(VfsNode {
                            kind: NodeKind::Hardlink(next),
                            ..
                        }) => {
                            cur = self
                                .resolve_existing_path(next)
                                .unwrap_or_else(|| normalize_path(next));
                        }
                        _ => break,
                    }
                }
                if !self.nodes.contains_key(&cur) {
                    return Err(format!(
                        "dangling hardlink '{path}' -> '{cur}' (target not found)"
                    ));
                }
                resolved_hardlinks.insert(path.clone(), cur.clone());
                *hardlink_counts.entry(cur).or_insert(0) += 1;
            }
        }

        // Collect unique UID/GID values
        let mut id_set: BTreeSet<u32> = BTreeSet::new();
        id_set.insert(0);
        for node in self.nodes.values() {
            if matches!(node.kind, NodeKind::Hardlink(_)) {
                continue;
            }
            let uid = node
                .uname
                .as_deref()
                .and_then(|u| umap.get(u).copied())
                .unwrap_or(node.uid);
            let gid = node
                .gname
                .as_deref()
                .and_then(|g| gmap.get(g).copied())
                .unwrap_or(node.gid);
            id_set.insert(uid);
            id_set.insert(gid);
        }
        let ids: Vec<u32> = id_set.into_iter().collect();
        if ids.len() > u16::MAX as usize {
            return Err(format!("too many unique UID/GIDs ({})", ids.len()));
        }
        let id_index: HashMap<u32, u16> = ids
            .iter()
            .enumerate()
            .map(|(i, &v)| (v, i as u16))
            .collect();

        // Output buffer: reserve 96 bytes for the superblock (no comp-opts block!)
        let mut out: Vec<u8> = vec![0u8; 96];

        // Fragment packer state
        let mut frag_buf: Vec<u8> = Vec::with_capacity(SQFS_BLOCK_SIZE);
        let mut fragments: Vec<FragmentEntry> = Vec::new();
        // Deduplication caches
        let mut file_dedup: HashMap<[u8; 32], (u64, Vec<u32>, u32, u32)> = HashMap::new();
        let mut frag_dedup: HashMap<[u8; 32], (u32, u32)> = HashMap::new();

        let flush_frag_buf = |frag_buf: &mut Vec<u8>,
                              out: &mut Vec<u8>,
                              fragments: &mut Vec<FragmentEntry>,
                              level: i32|
         -> Result<(), String> {
            if frag_buf.is_empty() {
                return Ok(());
            }
            let start_block = out.len() as u64;
            let comp = zstd_compress(frag_buf, level)?;
            let size_field = if comp.len() < frag_buf.len() {
                out.extend_from_slice(&comp);
                comp.len() as u32
            } else {
                out.extend_from_slice(frag_buf);
                (frag_buf.len() as u32) | SQFS_UNCOMPRESSED_BLOCK_BIT
            };
            fragments.push(FragmentEntry {
                start_block,
                size_field,
            });
            frag_buf.clear();
            Ok(())
        };

        // Pre-assign directory inode numbers so every child directory knows its parent_inode!
        // Assign non-dir inodes first (1..), then directories in bottom-up post-order,
        // with root ("") as the final inode number.
        let mut dir_post_order: Vec<String> = Vec::new();
        {
            fn collect_dirs(
                dir: &str,
                children: &BTreeMap<String, Vec<String>>,
                nodes: &BTreeMap<String, VfsNode>,
                order: &mut Vec<String>,
            ) {
                if let Some(list) = children.get(dir) {
                    for child in list {
                        if matches!(nodes.get(child).map(|n| &n.kind), Some(NodeKind::Dir)) {
                            collect_dirs(child, children, nodes, order);
                        }
                    }
                }
                order.push(dir.to_string());
            }
            collect_dirs("", &children, &self.nodes, &mut dir_post_order);
        }

        let mut next_inode_num: u32 = 1;
        let mut non_dir_paths: Vec<String> = Vec::new();
        for (path, node) in &self.nodes {
            if !matches!(node.kind, NodeKind::Dir | NodeKind::Hardlink(_)) {
                non_dir_paths.push(path.clone());
            }
        }
        let mut assigned_dir_inodes: HashMap<String, u32> = HashMap::new();
        let first_dir_ino = next_inode_num + (non_dir_paths.len() as u32);
        for (idx, d) in dir_post_order.iter().enumerate() {
            assigned_dir_inodes.insert(d.clone(), first_dir_ino + (idx as u32));
        }

        let mut inode_meta = MetaWriter::new(self.zstd_level);
        let mut dir_meta = MetaWriter::new(self.zstd_level);
        let mut emitted: HashMap<String, EmittedInode> = HashMap::new();

        // Helper to resolve effective uid/gid indices
        let resolve_ugid = |node: &VfsNode| -> (u16, u16) {
            let uid = node
                .uname
                .as_deref()
                .and_then(|u| umap.get(u).copied())
                .unwrap_or(node.uid);
            let gid = node
                .gname
                .as_deref()
                .and_then(|g| gmap.get(g).copied())
                .unwrap_or(node.gid);
            (id_index[&uid], id_index[&gid])
        };

        // 1. Emit all non-directory, non-hardlink inodes and write file data blocks / fragments
        for path in &non_dir_paths {
            let node = &self.nodes[path];
            let ino = next_inode_num;
            next_inode_num += 1;
            let (uid_idx, gid_idx) = resolve_ugid(node);
            let nlink = 1 + hardlink_counts.get(path).copied().unwrap_or(0);
            let mtime = node.mtime;

            let (meta_block, meta_offset) = inode_meta.current_pos()?;
            let mut rec: Vec<u8> = Vec::with_capacity(64);

            let basic_type = match &node.kind {
                NodeKind::File(data) => {
                    let file_size = data.len() as u64;
                    let (blocks_start, block_sizes, frag_idx, frag_off) = if data.is_empty() {
                        (0u64, Vec::new(), SQFS_INVALID_FRAG, 0u32)
                    } else {
                        let full_hash: [u8; 32] = Sha256::digest(data).into();
                        if let Some(cached) = file_dedup.get(&full_hash) {
                            cached.clone()
                        } else {
                            let full_blocks = data.len() / SQFS_BLOCK_SIZE;
                            let rem = data.len() % SQFS_BLOCK_SIZE;
                            let blocks_start = out.len() as u64;
                            let mut block_sizes: Vec<u32> = Vec::with_capacity(full_blocks);

                            for b in 0..full_blocks {
                                let slice = &data[b * SQFS_BLOCK_SIZE..(b + 1) * SQFS_BLOCK_SIZE];
                                let comp = zstd_compress(slice, self.zstd_level)?;
                                if comp.len() < slice.len() {
                                    out.extend_from_slice(&comp);
                                    block_sizes.push(comp.len() as u32);
                                } else {
                                    out.extend_from_slice(slice);
                                    block_sizes
                                        .push((slice.len() as u32) | SQFS_UNCOMPRESSED_BLOCK_BIT);
                                }
                            }

                            let (frag_idx, frag_off) = if rem > 0 {
                                let tail = &data[full_blocks * SQFS_BLOCK_SIZE..];
                                let tail_hash: [u8; 32] = Sha256::digest(tail).into();
                                if let Some(&(fi, fo)) = frag_dedup.get(&tail_hash) {
                                    (fi, fo)
                                } else {
                                    if frag_buf.len() + tail.len() > SQFS_BLOCK_SIZE {
                                        flush_frag_buf(
                                            &mut frag_buf,
                                            &mut out,
                                            &mut fragments,
                                            self.zstd_level,
                                        )?;
                                    }
                                    let fi = fragments.len() as u32;
                                    let fo = frag_buf.len() as u32;
                                    frag_buf.extend_from_slice(tail);
                                    frag_dedup.insert(tail_hash, (fi, fo));
                                    (fi, fo)
                                }
                            } else {
                                (SQFS_INVALID_FRAG, 0u32)
                            };

                            let res = (blocks_start, block_sizes, frag_idx, frag_off);
                            file_dedup.insert(full_hash, res.clone());
                            res
                        }
                    };

                    let use_ext =
                        blocks_start > u32::MAX as u64 || file_size > u32::MAX as u64 || nlink > 1;
                    let inode_type = if use_ext {
                        TYPE_EXT_FILE
                    } else {
                        TYPE_BASIC_FILE
                    };
                    write_inode_common(&mut rec, inode_type, node.mode, uid_idx, gid_idx, mtime, ino);
                    if use_ext {
                        rec.extend_from_slice(&blocks_start.to_le_bytes());
                        rec.extend_from_slice(&file_size.to_le_bytes());
                        rec.extend_from_slice(&0u64.to_le_bytes()); // sparse
                        rec.extend_from_slice(&nlink.to_le_bytes());
                        rec.extend_from_slice(&frag_idx.to_le_bytes());
                        rec.extend_from_slice(&frag_off.to_le_bytes());
                        rec.extend_from_slice(&SQFS_INVALID_XATTR.to_le_bytes());
                    } else {
                        rec.extend_from_slice(&(blocks_start as u32).to_le_bytes());
                        rec.extend_from_slice(&frag_idx.to_le_bytes());
                        rec.extend_from_slice(&frag_off.to_le_bytes());
                        rec.extend_from_slice(&(file_size as u32).to_le_bytes());
                    }
                    for bs in &block_sizes {
                        rec.extend_from_slice(&bs.to_le_bytes());
                    }
                    TYPE_BASIC_FILE
                }
                NodeKind::Symlink(target) => {
                    let tb = target.as_bytes();
                    write_inode_common(&mut rec, TYPE_BASIC_SYMLINK, node.mode, uid_idx, gid_idx, mtime, ino);
                    rec.extend_from_slice(&nlink.to_le_bytes());
                    rec.extend_from_slice(&(tb.len() as u32).to_le_bytes());
                    rec.extend_from_slice(tb);
                    TYPE_BASIC_SYMLINK
                }
                NodeKind::ChrDev { major, minor } | NodeKind::BlkDev { major, minor } => {
                    let itype = if matches!(node.kind, NodeKind::ChrDev { .. }) {
                        TYPE_BASIC_CHR
                    } else {
                        TYPE_BASIC_BLK
                    };
                    write_inode_common(&mut rec, itype, node.mode, uid_idx, gid_idx, mtime, ino);
                    rec.extend_from_slice(&nlink.to_le_bytes());
                    rec.extend_from_slice(&encode_rdev(*major, *minor).to_le_bytes());
                    itype
                }
                NodeKind::Fifo => {
                    write_inode_common(&mut rec, TYPE_BASIC_FIFO, node.mode, uid_idx, gid_idx, mtime, ino);
                    rec.extend_from_slice(&nlink.to_le_bytes());
                    TYPE_BASIC_FIFO
                }
                NodeKind::Dir | NodeKind::Hardlink(_) => unreachable!(),
            };

            inode_meta.write_bytes(&rec)?;
            emitted.insert(
                path.clone(),
                EmittedInode {
                    inode_num: ino,
                    meta_block,
                    meta_offset,
                    basic_type,
                },
            );
        }

        // Flush any remaining fragment tail before starting metadata tables
        flush_frag_buf(&mut frag_buf, &mut out, &mut fragments, self.zstd_level)?;

        // Map hardlink paths to their emitted target inodes
        for (hl_path, target_path) in &resolved_hardlinks {
            let target_info = *emitted
                .get(target_path)
                .ok_or_else(|| format!("hardlink target '{target_path}' missing emitted inode"))?;
            emitted.insert(hl_path.clone(), target_info);
        }

        // 2. Emit directories in bottom-up post-order (root last)
        let mut root_inode_ref: u64 = 0;
        for dir_path in &dir_post_order {
            let node = &self.nodes[dir_path];
            let ino = assigned_dir_inodes[dir_path];
            let parent_ino = if dir_path.is_empty() {
                ino
            } else {
                let parent = match dir_path.rsplit_once('/') {
                    Some((p, _)) => p,
                    None => "",
                };
                assigned_dir_inodes[parent]
            };
            let (uid_idx, gid_idx) = resolve_ugid(node);
            let child_list = children.get(dir_path).map(|v| v.as_slice()).unwrap_or(&[]);

            let subdir_count = child_list
                .iter()
                .filter(|c| matches!(self.nodes.get(*c).map(|n| &n.kind), Some(NodeKind::Dir)))
                .count() as u32;
            let nlink = 2 + subdir_count;

            // Build directory table entries (splitting headers cleanly)
            let (dir_start_block, dir_offset) = dir_meta.current_pos()?;
            let mut dir_bytes: Vec<u8> = Vec::new();

            let mut idx = 0usize;
            while idx < child_list.len() {
                let first_path = &child_list[idx];
                let first_info = emitted[first_path];
                let header_block = first_info.meta_block;
                let header_ino = first_info.inode_num;

                let mut end = idx + 1;
                while end < child_list.len() && (end - idx) < 256 {
                    let info = emitted[&child_list[end]];
                    let delta = (info.inode_num as i64) - (header_ino as i64);
                    if info.meta_block != header_block
                        || delta < (i16::MIN as i64)
                        || delta > (i16::MAX as i64)
                    {
                        break;
                    }
                    end += 1;
                }

                let count = (end - idx - 1) as u32;
                dir_bytes.extend_from_slice(&count.to_le_bytes());
                dir_bytes.extend_from_slice(&header_block.to_le_bytes());
                dir_bytes.extend_from_slice(&header_ino.to_le_bytes());

                for cp in &child_list[idx..end] {
                    let info = emitted[cp];
                    let basename = cp.rsplit('/').next().unwrap_or(cp).as_bytes();
                    if basename.is_empty() || basename.len() > 256 {
                        return Err(format!("invalid entry name length for '{cp}'"));
                    }
                    let delta = ((info.inode_num as i64) - (header_ino as i64)) as i16;
                    dir_bytes.extend_from_slice(&info.meta_offset.to_le_bytes());
                    dir_bytes.extend_from_slice(&delta.to_le_bytes());
                    dir_bytes.extend_from_slice(&info.basic_type.to_le_bytes());
                    dir_bytes.extend_from_slice(&((basename.len() - 1) as u16).to_le_bytes());
                    dir_bytes.extend_from_slice(basename);
                }
                idx = end;
            }

            if !dir_bytes.is_empty() {
                dir_meta.write_bytes(&dir_bytes)?;
            }

            // SquashFS v4 directory file_size = byte length of entries + 3 (for "." and "..")
            let dir_file_size = (dir_bytes.len() as u32) + 3;
            let (meta_block, meta_offset) = inode_meta.current_pos()?;
            let mut rec: Vec<u8> = Vec::with_capacity(40);
            if dir_file_size <= u16::MAX as u32 {
                write_inode_common(
                    &mut rec,
                    TYPE_BASIC_DIR,
                    node.mode,
                    uid_idx,
                    gid_idx,
                    node.mtime,
                    ino,
                );
                rec.extend_from_slice(&dir_start_block.to_le_bytes());
                rec.extend_from_slice(&nlink.to_le_bytes());
                rec.extend_from_slice(&(dir_file_size as u16).to_le_bytes());
                rec.extend_from_slice(&dir_offset.to_le_bytes());
                rec.extend_from_slice(&parent_ino.to_le_bytes());
            } else {
                write_inode_common(
                    &mut rec,
                    TYPE_EXT_DIR,
                    node.mode,
                    uid_idx,
                    gid_idx,
                    node.mtime,
                    ino,
                );
                rec.extend_from_slice(&nlink.to_le_bytes());
                rec.extend_from_slice(&dir_file_size.to_le_bytes());
                rec.extend_from_slice(&dir_start_block.to_le_bytes());
                rec.extend_from_slice(&parent_ino.to_le_bytes());
                rec.extend_from_slice(&0u16.to_le_bytes()); // i_count
                rec.extend_from_slice(&dir_offset.to_le_bytes());
                rec.extend_from_slice(&SQFS_INVALID_XATTR.to_le_bytes());
            }
            inode_meta.write_bytes(&rec)?;

            let info = EmittedInode {
                inode_num: ino,
                meta_block,
                meta_offset,
                basic_type: TYPE_BASIC_DIR,
            };
            if dir_path.is_empty() {
                root_inode_ref = info.inode_ref();
            }
            emitted.insert(dir_path.clone(), info);
        }

        let total_inodes = (non_dir_paths.len() + dir_post_order.len()) as u32;

        // 3. Append Inode Table
        let inode_table_start = out.len() as u64;
        let (inode_bytes, _) = inode_meta.finish()?;
        out.extend_from_slice(&inode_bytes);

        // 4. Append Directory Table
        let dir_table_start = out.len() as u64;
        let (dir_bytes, _) = dir_meta.finish()?;
        out.extend_from_slice(&dir_bytes);

        // 5. Append Fragment Table + Lookup Array
        let frag_table_start = if fragments.is_empty() {
            SQFS_INVALID_BLK
        } else {
            let mut frag_meta = MetaWriter::new(self.zstd_level);
            for f in &fragments {
                let mut e = [0u8; 16];
                e[0..8].copy_from_slice(&f.start_block.to_le_bytes());
                e[8..12].copy_from_slice(&f.size_field.to_le_bytes());
                frag_meta.write_bytes(&e)?;
            }
            emit_meta_lookup(&mut out, frag_meta)?
        };

        // 6. Append ID Table + Lookup Array
        let mut id_meta = MetaWriter::new(self.zstd_level);
        for &id in &ids {
            id_meta.write_bytes(&id.to_le_bytes())?;
        }
        let id_table_start = emit_meta_lookup(&mut out, id_meta)?;

        let bytes_used = out.len() as u64;

        // 7. Write 96-byte Superblock
        let mut sb = [0u8; 96];
        sb[0..4].copy_from_slice(&SQFS_MAGIC.to_le_bytes());
        sb[4..8].copy_from_slice(&total_inodes.to_le_bytes());
        sb[8..12].copy_from_slice(&self.mkfs_time.to_le_bytes());
        sb[12..16].copy_from_slice(&(SQFS_BLOCK_SIZE as u32).to_le_bytes());
        sb[16..20].copy_from_slice(&(fragments.len() as u32).to_le_bytes());
        sb[20..22].copy_from_slice(&SQFS_COMP_ZSTD.to_le_bytes());
        sb[22..24].copy_from_slice(&SQFS_BLOCK_LOG.to_le_bytes());
        sb[24..26].copy_from_slice(&(FLAG_DUPLICATE | FLAG_NO_XATTRS).to_le_bytes());
        sb[26..28].copy_from_slice(&(ids.len() as u16).to_le_bytes());
        sb[28..30].copy_from_slice(&4u16.to_le_bytes()); // major
        sb[30..32].copy_from_slice(&0u16.to_le_bytes()); // minor
        sb[32..40].copy_from_slice(&root_inode_ref.to_le_bytes());
        sb[40..48].copy_from_slice(&bytes_used.to_le_bytes());
        sb[48..56].copy_from_slice(&id_table_start.to_le_bytes());
        sb[56..64].copy_from_slice(&SQFS_INVALID_BLK.to_le_bytes()); // xattr
        sb[64..72].copy_from_slice(&inode_table_start.to_le_bytes());
        sb[72..80].copy_from_slice(&dir_table_start.to_le_bytes());
        sb[80..88].copy_from_slice(&frag_table_start.to_le_bytes());
        sb[88..96].copy_from_slice(&SQFS_INVALID_BLK.to_le_bytes()); // export
        out[0..96].copy_from_slice(&sb);

        // 8. Pad to 4096-byte boundary (standard SquashFS image padding)
        let pad = (4096 - (out.len() % 4096)) % 4096;
        if pad > 0 {
            out.resize(out.len() + pad, 0u8);
        }

        Ok(out)
    }
}

fn emit_meta_lookup(out: &mut Vec<u8>, meta: MetaWriter) -> Result<u64, String> {
    let base = out.len() as u64;
    let (bytes, offsets) = meta.finish()?;
    out.extend_from_slice(&bytes);
    let lookup_start = out.len() as u64;
    for off in offsets {
        out.extend_from_slice(&(base + off as u64).to_le_bytes());
    }
    Ok(lookup_start)
}

fn write_inode_common(
    rec: &mut Vec<u8>,
    inode_type: u16,
    mode: u16,
    uid_idx: u16,
    gid_idx: u16,
    mtime: u32,
    inode_num: u32,
) {
    rec.extend_from_slice(&inode_type.to_le_bytes());
    rec.extend_from_slice(&(mode & 0o7777).to_le_bytes());
    rec.extend_from_slice(&uid_idx.to_le_bytes());
    rec.extend_from_slice(&gid_idx.to_le_bytes());
    rec.extend_from_slice(&mtime.to_le_bytes());
    rec.extend_from_slice(&inode_num.to_le_bytes());
}
