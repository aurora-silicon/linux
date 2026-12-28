// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj

//! Narrow, read-only APFS lookup for the existing xART `.gl` file.
//!
//! This is deliberately not a general APFS implementation. Unsupported tree
//! shapes, encryption, fragmented files, and bad metadata fail closed. In
//! particular, finding an extent does not authorize raw writes to that file.
//!
//! Built only when `CONFIG_APPLE_SEP_XART_APFS` is enabled and wired into
//! `xart_store` through [`crate::xart_store::ExtentResolver`].

use crate::shim;
use kernel::prelude::*;

const BLOCK: usize = 4096;
const ROOT_INFO_SIZE: usize = 40;
const XART_ROLE: u16 = 0x100;
const FILE_SIZE: u64 = 0x600000;
const FS_UNENCRYPTED: u64 = 1;
const INCOMPAT_CASE_INSENSITIVE: u64 = 0x1;
const INCOMPAT_NORMALIZATION_INSENSITIVE: u64 = 0x8;
const INODE_WAS_CLONED: u64 = 0x10;
const INODE_IS_SPARSE: u64 = 0x200;
const INODE_WAS_EVER_CLONED: u64 = 0x400;
const UF_COMPRESSED: u32 = 0x20;
const S_IFMT: u16 = 0o170000;
const S_IFREG: u16 = 0o100000;
const DT_REG: u16 = 8;
const XFIELD_DSTREAM: u8 = 8;
const INODE_XFIELDS: usize = 92;
const TYPE_MASK: u32 = 0xffff;
const PHYSICAL: u32 = 0x4000_0000;
const TYPE_NX: u32 = 0x1;
const TYPE_BTREE: u32 = 0x2;
const TYPE_OMAP: u32 = 0xb;
const TYPE_CHECKPOINT_MAP: u32 = 0xc;
const TYPE_FS: u32 = 0xd;
const SUBTYPE_OMAP: u32 = 0xb;
const SUBTYPE_FSTREE: u32 = 0xe;
const SUBTYPE_EXTENTREF: u32 = 0xf;
const NODE_ROOT: u16 = 0x1;
const NODE_LEAF: u16 = 0x2;
const NODE_FIXED: u16 = 0x4;
const NODE_HASHED: u16 = 0x8;
const NODE_NOHEADER: u16 = 0x10;
const OMAP_DELETED: u32 = 0x1;
const OMAP_ENCRYPTED: u32 = 0x4;
const KEY_TYPE_SHIFT: u32 = 60;
const OBJ_ID_MASK: u64 = (1 << KEY_TYPE_SHIFT) - 1;
const REC_INODE: u64 = 3;
const REC_FILE_EXTENT: u64 = 8;
const REC_DIR: u64 = 9;
const ROOT_DIR: u64 = 2;
const MOD: u64 = 0xffff_ffff;

trait ApfsIo {
    fn size(&self) -> Result<u64>;
    fn read_block_exact(&self, offset: u64, buf: &mut [u8]) -> Result<()>;
}

impl ApfsIo for shim::StoreFile {
    fn size(&self) -> Result<u64> {
        shim::StoreFile::size(self)
    }

    fn read_block_exact(&self, offset: u64, buf: &mut [u8]) -> Result<()> {
        shim::StoreFile::read_block_exact(self, offset, buf)
    }
}

fn le16(data: &[u8], off: usize) -> Result<u16> {
    Ok(u16::from_le_bytes(
        data.get(off..off + 2)
            .ok_or(EINVAL)?
            .try_into()
            .map_err(|_| EINVAL)?,
    ))
}

fn le32(data: &[u8], off: usize) -> Result<u32> {
    Ok(u32::from_le_bytes(
        data.get(off..off + 4)
            .ok_or(EINVAL)?
            .try_into()
            .map_err(|_| EINVAL)?,
    ))
}

fn le64(data: &[u8], off: usize) -> Result<u64> {
    Ok(u64::from_le_bytes(
        data.get(off..off + 8)
            .ok_or(EINVAL)?
            .try_into()
            .map_err(|_| EINVAL)?,
    ))
}

/// APFS's Fletcher-64 over the little-endian words after the checksum field.
fn checksum(data: &[u8]) -> Result<u64> {
    if data.len() != BLOCK {
        return Err(EINVAL);
    }
    let mut s1 = 0u64;
    let mut s2 = 0u64;
    for word in data[8..].chunks_exact(4) {
        let value = u64::from(u32::from_le_bytes(word.try_into().map_err(|_| EINVAL)?));
        s1 = (s1 + value) % MOD;
        s2 = (s2 + s1) % MOD;
    }
    let c1 = (MOD - (s1 + s2) % MOD) % MOD;
    let c2 = (MOD - (s1 + c1) % MOD) % MOD;
    Ok((c2 << 32) | c1)
}

fn read_block_checked<I: ApfsIo>(file: &I, size: u64, paddr: u64) -> Result<KVec<u8>> {
    let start = paddr.checked_mul(BLOCK as u64).ok_or(EINVAL)?;
    if start.checked_add(BLOCK as u64).ok_or(EINVAL)? > size {
        return Err(EINVAL);
    }
    let mut data = KVec::new();
    data.resize(BLOCK, 0, GFP_KERNEL)?;
    file.read_block_exact(start, &mut data)?;
    if le64(&data, 0)? != checksum(&data)? {
        return Err(EIO);
    }
    Ok(data)
}

/// Reads and checksums a non-zero APFS metadata block. Block 0 holds the
/// container superblock and must never be referenced as an object or extent.
fn read_object<I: ApfsIo>(file: &I, size: u64, paddr: u64) -> Result<KVec<u8>> {
    if paddr == 0 {
        return Err(EINVAL);
    }
    read_block_checked(file, size, paddr)
}

/// The descriptor ring holds mapping blocks followed by its superblock. A
/// checksummed superblock alone is not a complete checkpoint: verify every
/// mapping and its ephemeral object before accepting that transaction.
fn valid_checkpoint<I: ApfsIo>(
    file: &I,
    size: u64,
    sb: &[u8],
    sb_paddr: u64,
    desc_base: u64,
    desc_count: u64,
) -> Result<()> {
    if le64(sb, 112)? != desc_base || u64::from(le32(sb, 104)?) != desc_count {
        return Err(ENOTSUPP);
    }
    let index = u64::from(le32(sb, 136)?);
    let len = u64::from(le32(sb, 140)?);
    if index >= desc_count || len < 2 || len > desc_count {
        return Err(EINVAL);
    }
    let last = desc_base + (index + len - 1) % desc_count;
    if last != sb_paddr {
        return Err(EINVAL);
    }
    let xid = le64(sb, 16)?;
    for j in 0..len - 1 {
        let paddr = desc_base + (index + j) % desc_count;
        let map = read_object(file, size, paddr)?;
        if le32(&map, 24)? & TYPE_MASK != TYPE_CHECKPOINT_MAP || le64(&map, 16)? != xid {
            return Err(EINVAL);
        }
        let flags = le32(&map, 32)?;
        if flags & 1 != u32::from(j == len - 2) {
            return Err(EINVAL);
        }
        let count = le32(&map, 36)? as usize;
        if count > (BLOCK - 40) / 40 {
            return Err(EINVAL);
        }
        for i in 0..count {
            let at = 40 + i * 40;
            if le32(&map, at + 8)? != BLOCK as u32 {
                return Err(ENOTSUPP);
            }
            let object = read_object(file, size, le64(&map, at + 32)?)?;
            if le64(&object, 8)? != le64(&map, at + 24)?
                || le64(&object, 16)? != xid
                || le32(&object, 24)? != le32(&map, at)?
            {
                return Err(EINVAL);
            }
        }
    }
    Ok(())
}

fn validate_root_leaf(node: &[u8], fixed: bool) -> Result<u16> {
    if node.len() != BLOCK || le16(node, 34)? != 0 {
        return Err(ENOTSUPP);
    }
    let flags = le16(node, 32)?;
    if flags & (NODE_HASHED | NODE_NOHEADER) != 0
        || flags & (NODE_ROOT | NODE_LEAF) != (NODE_ROOT | NODE_LEAF)
        || (flags & NODE_FIXED != 0) != fixed
    {
        return Err(ENOTSUPP);
    }
    Ok(flags)
}

fn node_entry(node: &[u8], index: usize, fixed: bool) -> Result<(&[u8], &[u8])> {
    let flags = validate_root_leaf(node, fixed)?;
    let count = le32(node, 36)? as usize;
    if index >= count || count > 512 {
        return Err(EINVAL);
    }
    let toc = 56usize
        .checked_add(le16(node, 40)? as usize)
        .ok_or(EINVAL)?;
    let table_len = le16(node, 42)? as usize;
    let key_start = toc.checked_add(table_len).ok_or(EINVAL)?;
    let val_end = BLOCK
        - if flags & NODE_ROOT != 0 {
            ROOT_INFO_SIZE
        } else {
            0
        };
    let stride = if fixed { 4 } else { 8 };
    let table_bytes = count.checked_mul(stride).ok_or(EINVAL)?;
    if key_start > val_end || toc.checked_add(table_bytes).ok_or(EINVAL)? > key_start {
        return Err(EINVAL);
    }
    let item = toc.checked_add(index * stride).ok_or(EINVAL)?;
    let (ko, kl, vo, vl) = if fixed {
        (
            le16(node, item)? as usize,
            16,
            le16(node, item + 2)? as usize,
            16,
        )
    } else {
        (
            le16(node, item)? as usize,
            le16(node, item + 2)? as usize,
            le16(node, item + 4)? as usize,
            le16(node, item + 6)? as usize,
        )
    };
    let ks = key_start.checked_add(ko).ok_or(EINVAL)?;
    let vs = val_end.checked_sub(vo).ok_or(EINVAL)?;
    let ke = ks.checked_add(kl).ok_or(EINVAL)?;
    let ve = vs.checked_add(vl).ok_or(EINVAL)?;
    if ks < key_start || ke > val_end || vs < key_start || ve > val_end {
        return Err(EINVAL);
    }
    Ok((&node[ks..ke], &node[vs..ve]))
}

fn omap_lookup<I: ApfsIo>(file: &I, size: u64, omap_paddr: u64, oid: u64, xid: u64) -> Result<u64> {
    let omap = read_object(file, size, omap_paddr)?;
    if le64(&omap, 8)? != omap_paddr
        || le64(&omap, 16)? > xid
        || le32(&omap, 24)? != PHYSICAL | TYPE_OMAP
        || le32(&omap, 40)? != PHYSICAL | TYPE_BTREE
    {
        return Err(EINVAL);
    }
    let tree_paddr = le64(&omap, 48)?;
    let tree = read_object(file, size, tree_paddr)?;
    if le64(&tree, 8)? != tree_paddr
        || le64(&tree, 16)? > xid
        || le32(&tree, 24)? != PHYSICAL | TYPE_BTREE
        || le32(&tree, 28)? != SUBTYPE_OMAP
    {
        return Err(EINVAL);
    }
    validate_root_leaf(&tree, true)?;
    let mut selected: Option<(u64, u32, u32, u64)> = None;
    let mut previous: Option<(u64, u64)> = None;
    for i in 0..le32(&tree, 36)? as usize {
        let (key, val) = node_entry(&tree, i, true)?;
        let key_oid = le64(key, 0)?;
        let key_xid = le64(key, 8)?;
        if previous.is_some_and(|p| p >= (key_oid, key_xid)) {
            return Err(EINVAL);
        }
        previous = Some((key_oid, key_xid));
        if key_oid == oid && key_xid <= xid && selected.is_none_or(|v| key_xid > v.0) {
            selected = Some((key_xid, le32(val, 0)?, le32(val, 4)?, le64(val, 8)?));
        }
    }
    let (_, flags, object_size, paddr) = selected.ok_or(ENODATA)?;
    if flags & (OMAP_DELETED | OMAP_ENCRYPTED) != 0 || object_size != BLOCK as u32 {
        return Err(ENOTSUPP);
    }
    if paddr == 0 {
        return Err(EINVAL);
    }
    Ok(paddr)
}

/// The header of a file-system tree key: the record type in the top bits and
/// the object ID below. An ID that reaches into the type bits would match a
/// record of another type, so it is refused.
fn fs_key(kind: u64, id: u64) -> Result<u64> {
    if id & !OBJ_ID_MASK != 0 {
        return Err(EINVAL);
    }
    Ok((kind << KEY_TYPE_SHIFT) | id)
}

fn is_gigalocker_name(name: &[u8]) -> bool {
    if name == b".gl" {
        return true;
    }
    if name.len() != 39 || &name[36..] != b".gl" {
        return false;
    }
    name[..36].iter().enumerate().all(|(i, byte)| {
        if matches!(i, 8 | 13 | 18 | 23) {
            *byte == b'-'
        } else {
            byte.is_ascii_hexdigit()
        }
    })
}

fn validate_write_ownership<I: ApfsIo>(
    file: &I,
    size: u64,
    vol: &[u8],
    xid: u64,
    private_id: u64,
    inode_flags: u64,
    physical: u64,
) -> Result<()> {
    // This is deliberately narrower than general APFS write support. On the
    // tested J414s the .gl file has one unshared, unsnapshotted extent. Never
    // raw-write a clone, snapshot, pending revert, or unknown extent layout.
    if le64(vol, 264)? != FS_UNENCRYPTED
        || le64(vol, 216)? != 0
        || le64(vol, 160)? != 0
        || le64(vol, 168)? != 0
        || inode_flags & (INODE_WAS_CLONED | INODE_WAS_EVER_CLONED) != 0
    {
        return Err(ENOTSUPP);
    }
    let tree_paddr = le64(vol, 144)?;
    let tree = read_object(file, size, tree_paddr)?;
    if le64(&tree, 8)? != tree_paddr
        || le64(&tree, 16)? > xid
        || le32(&tree, 24)? != PHYSICAL | TYPE_BTREE
        || le32(&tree, 28)? != SUBTYPE_EXTENTREF
        || le16(&tree, 32)? != (NODE_ROOT | NODE_LEAF)
        || le16(&tree, 34)? != 0
        || le32(&tree, 36)? != 1
    {
        return Err(ENOTSUPP);
    }
    let (key, val) = node_entry(&tree, 0, false)?;
    if key.len() != 8
        || val.len() < 20
        || le64(key, 0)? != ((2u64 << 60) | physical)
        || le64(val, 0)? != ((1u64 << 60) | (FILE_SIZE / BLOCK as u64))
        || le64(val, 8)? != private_id
        || le32(val, 16)? != 1
    {
        return Err(ENOTSUPP);
    }
    Ok(())
}

/// Validates a `.gl` inode value: regular file, uncompressed, non-sparse,
/// unencrypted data stream, and exact `FILE_SIZE` length in `XFIELD_DSTREAM`.
/// Returns `(private_id, internal_flags)`.
fn validate_gl_inode(val: &[u8]) -> Result<(u64, u64)> {
    if val.len() < INODE_XFIELDS {
        return Err(EINVAL);
    }
    let private_id = le64(val, 8)?;
    let internal = le64(val, 48)?;
    let bsd = le32(val, 68)?;
    let mode = le16(val, 80)?;
    if mode & S_IFMT != S_IFREG {
        return Err(ENOTSUPP);
    }
    if bsd & UF_COMPRESSED != 0 || internal & INODE_IS_SPARSE != 0 {
        return Err(ENOTSUPP);
    }
    let fields = &val[INODE_XFIELDS..];
    if fields.len() < 4 {
        return Err(EINVAL);
    }
    let count = le16(fields, 0)? as usize;
    let used = le16(fields, 2)? as usize;
    let table_len = count.checked_mul(4).ok_or(EINVAL)?;
    let mut data = 4usize.checked_add(table_len).ok_or(EINVAL)?;
    let end = data.checked_add(used).ok_or(EINVAL)?;
    if end > fields.len() {
        return Err(EINVAL);
    }
    let mut dstream_size: Option<u64> = None;
    for i in 0..count {
        let kind = fields[4 + i * 4];
        let len = le16(fields, 4 + i * 4 + 2)? as usize;
        if data.checked_add(len).ok_or(EINVAL)? > end {
            return Err(EINVAL);
        }
        if kind == XFIELD_DSTREAM {
            if len < 24 || dstream_size.is_some() {
                return Err(EINVAL);
            }
            if le64(fields, data + 8)? != FILE_SIZE || le64(fields, data + 16)? != 0 {
                return Err(ENOTSUPP);
            }
            dstream_size = Some(le64(fields, data)?);
        }
        let padded = len.checked_next_multiple_of(8).ok_or(EINVAL)?;
        data = data.checked_add(padded).ok_or(EINVAL)?;
    }
    if dstream_size.ok_or(EINVAL)? != FILE_SIZE {
        return Err(ENOTSUPP);
    }
    Ok((private_id, internal))
}

fn xart_extent<I: ApfsIo>(
    file: &I,
    size: u64,
    vol: &[u8],
    xid: u64,
    writes_enabled: bool,
) -> Result<u64> {
    if le64(vol, 264)? & FS_UNENCRYPTED == 0 || le32(vol, 116)? != TYPE_BTREE {
        return Err(ENOTSUPP);
    }
    let omap = le64(vol, 128)?;
    let root_oid = le64(vol, 136)?;
    let root_paddr = omap_lookup(file, size, omap, root_oid, xid)?;
    let root = read_object(file, size, root_paddr)?;
    if le64(&root, 8)? != root_oid
        || le64(&root, 16)? > xid
        || le32(&root, 24)? != TYPE_BTREE
        || le32(&root, 28)? != SUBTYPE_FSTREE
    {
        return Err(EINVAL);
    }
    validate_root_leaf(&root, false)?;

    let hashed =
        le64(vol, 56)? & (INCOMPAT_CASE_INSENSITIVE | INCOMPAT_NORMALIZATION_INSENSITIVE) != 0;
    let count = le32(&root, 36)? as usize;
    let mut gl_file: Option<u64> = None;
    for i in 0..count {
        let (key, val) = node_entry(&root, i, false)?;
        if key.len() < 8 {
            return Err(EINVAL);
        }
        if le64(key, 0)? != ((REC_DIR << KEY_TYPE_SHIFT) | ROOT_DIR) {
            continue;
        }
        let (name_len, at) = if hashed {
            if key.len() < 12 {
                return Err(EINVAL);
            }
            ((le32(key, 8)? & 0x3ff) as usize, 12usize)
        } else {
            if key.len() < 10 {
                return Err(EINVAL);
            }
            (le16(key, 8)? as usize, 10usize)
        };
        if name_len < 2 || at.checked_add(name_len) != Some(key.len()) || val.len() < 18 {
            return Err(EINVAL);
        }
        let raw_name = &key[at..];
        let (&nul, name) = raw_name.split_last().ok_or(EINVAL)?;
        if nul != 0 || name.is_empty() || name.contains(&0) {
            return Err(EINVAL);
        }
        if is_gigalocker_name(name) {
            if le16(val, 16)? & 0xf != DT_REG {
                return Err(ENOTSUPP);
            }
            if gl_file.replace(le64(val, 0)?).is_some() {
                return Err(ENOTSUPP);
            }
        }
    }
    let inode_key = fs_key(REC_INODE, gl_file.ok_or(ENODATA)?)?;
    let mut private_id: Option<u64> = None;
    let mut inode_flags: Option<u64> = None;
    for i in 0..count {
        let (key, val) = node_entry(&root, i, false)?;
        if key.len() < 8 {
            return Err(EINVAL);
        }
        if le64(key, 0)? != inode_key {
            continue;
        }
        if key.len() != 8 {
            return Err(EINVAL);
        }
        let (pid, flags) = validate_gl_inode(val)?;
        if private_id.replace(pid).is_some() {
            return Err(EINVAL);
        }
        inode_flags = Some(flags);
    }
    let private_id = private_id.ok_or(ENODATA)?;
    let extent_key = fs_key(REC_FILE_EXTENT, private_id)?;
    let mut extent: Option<u64> = None;
    for i in 0..count {
        let (key, val) = node_entry(&root, i, false)?;
        if key.len() < 8 {
            return Err(EINVAL);
        }
        if le64(key, 0)? != extent_key {
            continue;
        }
        if key.len() != 16 || val.len() < 24 {
            return Err(EINVAL);
        }
        if le64(key, 8)? != 0 || le64(val, 0)? != FILE_SIZE || le64(val, 16)? != 0 {
            return Err(ENOTSUPP);
        }
        let paddr = le64(val, 8)?;
        if paddr == 0 {
            return Err(ENOTSUPP);
        }
        let start = paddr.checked_mul(BLOCK as u64).ok_or(EINVAL)?;
        if start.checked_add(FILE_SIZE).ok_or(EINVAL)? > size || extent.replace(start).is_some() {
            return Err(EINVAL);
        }
    }
    let extent = extent.ok_or(ENODATA)?;
    if writes_enabled {
        validate_write_ownership(
            file,
            size,
            vol,
            xid,
            private_id,
            inode_flags.ok_or(ENODATA)?,
            extent / BLOCK as u64,
        )?;
    }
    Ok(extent)
}

fn locate_io<I: ApfsIo>(file: &I, writes_enabled: bool) -> Result<u64> {
    let device_size = file.size()?;
    let base = read_block_checked(file, device_size, 0)?;
    if &base[32..36] != b"NXSB"
        || le32(&base, 24)? & TYPE_MASK != TYPE_NX
        || le32(&base, 36)? != BLOCK as u32
    {
        return Err(ENOTSUPP);
    }
    let blocks = le64(&base, 40)?;
    if blocks == 0
        || blocks > device_size / BLOCK as u64
        || le64(&base, 56)? != 0
        || le64(&base, 64)? != 2
    {
        return Err(ENOTSUPP);
    }
    let size = blocks.checked_mul(BLOCK as u64).ok_or(EINVAL)?;
    let desc_count_raw = le32(&base, 104)?;
    if desc_count_raw & (1 << 31) != 0 {
        return Err(ENOTSUPP);
    }
    let desc_count = u64::from(desc_count_raw);
    let desc_base = le64(&base, 112)?;
    if desc_base == 0
        || desc_count == 0
        || desc_count > 1024
        || desc_base.checked_add(desc_count).ok_or(EINVAL)? > size / BLOCK as u64
    {
        return Err(EINVAL);
    }
    let mut best: Option<KVec<u8>> = None;
    let mut best_xid = 0u64;
    for paddr in desc_base..desc_base + desc_count {
        let Ok(candidate) = read_object(file, size, paddr) else {
            continue;
        };
        let candidate_xid = le64(&candidate, 16)?;
        if &candidate[32..36] == b"NXSB"
            && le32(&candidate, 24)? & TYPE_MASK == TYPE_NX
            && le32(&candidate, 36)? == BLOCK as u32
            && le64(&candidate, 40)? == blocks
            && le64(&candidate, 56)? == 0
            && le64(&candidate, 64)? == 2
            && valid_checkpoint(file, size, &candidate, paddr, desc_base, desc_count).is_ok()
            && candidate_xid > best_xid
        {
            best_xid = candidate_xid;
            best = Some(candidate);
        }
    }
    let best = best.ok_or(ENODATA)?;
    let xid = le64(&best, 16)?;
    let omap = le64(&best, 160)?;
    let mut found: Option<u64> = None;
    for i in 0..100usize {
        let oid = le64(&best, 184 + i * 8)?;
        if oid == 0 {
            continue;
        }
        let paddr = omap_lookup(file, size, omap, oid, xid)?;
        let vol = read_object(file, size, paddr)?;
        if &vol[32..36] != b"APSB"
            || le64(&vol, 8)? != oid
            || le64(&vol, 16)? > xid
            || le32(&vol, 24)? != TYPE_FS
        {
            return Err(EINVAL);
        }
        if le16(&vol, 964)? == XART_ROLE {
            if found
                .replace(xart_extent(
                    file,
                    size,
                    &vol,
                    le64(&vol, 16)?,
                    writes_enabled,
                )?)
                .is_some()
            {
                return Err(ENOTSUPP);
            }
        }
    }
    found.ok_or(ENODATA)
}

/// Return the byte offset of the sole contiguous 6 MiB `.gl` file extent.
pub(crate) fn locate(file: &shim::StoreFile, writes_enabled: bool) -> Result<u64> {
    locate_io(file, writes_enabled)
}

/// In-kernel APFS [`crate::xart_store::ExtentResolver`] implementation.
pub(crate) struct ApfsExtentResolver;

impl crate::xart_store::ExtentResolver<shim::StoreFile> for ApfsExtentResolver {
    fn resolve_extent(&self, file: &shim::StoreFile, writes_enabled: bool) -> Result<u64> {
        locate(file, writes_enabled)
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_xart_apfs)]
mod tests {
    use super::*;

    const TEST_XID: u64 = 42;
    const TEST_TOTAL_BLOCKS: u64 = 2048;
    const TEST_DESC_BASE: u64 = 1;
    const TEST_DESC_COUNT: u64 = 4;
    const TEST_CPM_PADDR: u64 = 1;
    const TEST_SB_PADDR: u64 = 2;
    const TEST_CONTAINER_OMAP_PADDR: u64 = 5;
    const TEST_CONTAINER_OMAP_TREE_PADDR: u64 = 6;
    const TEST_VOL_OID: u64 = 100;
    const TEST_VOL_PADDR: u64 = 7;
    const TEST_VOL_OMAP_PADDR: u64 = 8;
    const TEST_VOL_OMAP_TREE_PADDR: u64 = 9;
    const TEST_FS_ROOT_OID: u64 = 200;
    const TEST_FS_ROOT_PADDR: u64 = 10;
    const TEST_EXTREF_PADDR: u64 = 11;
    const TEST_GL_INO: u64 = 16;
    const TEST_GL_PRIVATE_ID: u64 = 17;
    const TEST_GL_EXTENT_PADDR: u64 = 100;

    struct SparseImage {
        total_blocks: u64,
        blocks: KVec<(u64, KVec<u8>)>,
    }

    impl SparseImage {
        fn new(total_blocks: u64) -> Result<Self> {
            Ok(Self {
                total_blocks,
                blocks: KVec::new(),
            })
        }

        fn set_block(&mut self, paddr: u64, mut block: KVec<u8>) -> Result<()> {
            let sum = checksum(&block)?;
            put64(&mut block, 0, sum);
            for (existing_paddr, existing_data) in self.blocks.iter_mut() {
                if *existing_paddr == paddr {
                    *existing_data = block;
                    return Ok(());
                }
            }
            self.blocks.push((paddr, block), GFP_KERNEL)?;
            Ok(())
        }
    }

    impl ApfsIo for SparseImage {
        fn size(&self) -> Result<u64> {
            Ok(self.total_blocks * BLOCK as u64)
        }

        fn read_block_exact(&self, offset: u64, buf: &mut [u8]) -> Result<()> {
            if offset % BLOCK as u64 != 0 || buf.len() != BLOCK {
                return Err(EINVAL);
            }
            let paddr = offset / BLOCK as u64;
            if paddr >= self.total_blocks {
                return Err(EIO);
            }
            for (stored_paddr, stored_data) in self.blocks.iter() {
                if *stored_paddr == paddr {
                    buf.copy_from_slice(stored_data);
                    return Ok(());
                }
            }
            buf.fill(0);
            Ok(())
        }
    }

    fn zero_block() -> Result<KVec<u8>> {
        let mut b = KVec::new();
        b.resize(BLOCK, 0, GFP_KERNEL)?;
        Ok(b)
    }

    fn put16(b: &mut [u8], off: usize, v: u16) {
        b[off..off + 2].copy_from_slice(&v.to_le_bytes());
    }

    fn put32(b: &mut [u8], off: usize, v: u32) {
        b[off..off + 4].copy_from_slice(&v.to_le_bytes());
    }

    fn put64(b: &mut [u8], off: usize, v: u64) {
        b[off..off + 8].copy_from_slice(&v.to_le_bytes());
    }

    fn set_header(b: &mut [u8], oid: u64, xid: u64, otype: u32, subtype: u32) {
        put64(b, 8, oid);
        put64(b, 16, xid);
        put32(b, 24, otype);
        put32(b, 28, subtype);
    }

    fn push_bytes(dst: &mut KVec<u8>, src: &[u8]) -> Result<()> {
        for &byte in src {
            dst.push(byte, GFP_KERNEL)?;
        }
        Ok(())
    }

    fn make_btree_node(
        entries: &[(KVec<u8>, KVec<u8>)],
        flags: u16,
        fixed: bool,
    ) -> Result<KVec<u8>> {
        let mut b = zero_block()?;
        put16(&mut b, 32, flags);
        put16(&mut b, 34, 0);
        put32(&mut b, 36, entries.len() as u32);
        let stride = if fixed { 4 } else { 8 };
        let table_len = entries.len() * stride;
        put16(&mut b, 40, 0);
        put16(&mut b, 42, table_len as u16);
        let key_start = 56 + table_len;
        let val_end = BLOCK
            - if flags & NODE_ROOT != 0 {
                ROOT_INFO_SIZE
            } else {
                0
            };
        let mut ko = 0usize;
        let mut vo = 0usize;
        for (i, (k, v)) in entries.iter().enumerate() {
            b[key_start + ko..key_start + ko + k.len()].copy_from_slice(k);
            vo += v.len();
            b[val_end - vo..val_end - vo + v.len()].copy_from_slice(v);
            let at = 56 + i * stride;
            if fixed {
                put16(&mut b, at, ko as u16);
                put16(&mut b, at + 2, vo as u16);
            } else {
                put16(&mut b, at, ko as u16);
                put16(&mut b, at + 2, k.len() as u16);
                put16(&mut b, at + 4, vo as u16);
                put16(&mut b, at + 6, v.len() as u16);
            }
            ko += k.len();
        }
        Ok(b)
    }

    struct FixtureCfg {
        name: &'static [u8],
        hashed_dir: bool,
        dir_extra_byte: bool,
        dir_kind: u16,
        dir_file_id: u64,
        inode_key_type: u64,
        inode_extra_key_byte: bool,
        inode_mode: u16,
        inode_bsd_flags: u32,
        inode_internal_flags: u64,
        include_dstream: bool,
        dstream_size: u64,
        dstream_alloced_size: u64,
        dstream_crypto_id: u64,
        inode_private_id: u64,
        extent_key_type: u64,
        extent_extra_key_byte: bool,
        extent_paddr: u64,
        extent_crypto_id: u64,
        container_omap_xid: u64,
        container_omap_tree_xid: u64,
        vol_omap_xid: u64,
        vol_omap_tree_xid: u64,
        vol_omap_extra_entry: Option<(u64, u64, u64)>,
        vol_omap_flags: u32,
        vol_omap_paddr_override: Option<u64>,
        fs_node_flags: u16,
        vol_snapshots: u64,
    }

    impl FixtureCfg {
        fn valid() -> Self {
            Self {
                name: b".gl",
                hashed_dir: true,
                dir_extra_byte: false,
                dir_kind: DT_REG,
                dir_file_id: TEST_GL_INO,
                inode_key_type: REC_INODE,
                inode_extra_key_byte: false,
                inode_mode: S_IFREG | 0o600,
                inode_bsd_flags: 0,
                inode_internal_flags: 0,
                include_dstream: true,
                dstream_size: FILE_SIZE,
                dstream_alloced_size: FILE_SIZE,
                dstream_crypto_id: 0,
                inode_private_id: TEST_GL_PRIVATE_ID,
                extent_key_type: REC_FILE_EXTENT,
                extent_extra_key_byte: false,
                extent_paddr: TEST_GL_EXTENT_PADDR,
                extent_crypto_id: 0,
                container_omap_xid: TEST_XID,
                container_omap_tree_xid: TEST_XID,
                vol_omap_xid: TEST_XID,
                vol_omap_tree_xid: TEST_XID,
                vol_omap_extra_entry: None,
                vol_omap_flags: 0,
                vol_omap_paddr_override: None,
                fs_node_flags: NODE_ROOT | NODE_LEAF,
                vol_snapshots: 0,
            }
        }

        fn build(&self) -> Result<SparseImage> {
            let mut img = SparseImage::new(TEST_TOTAL_BLOCKS)?;

            // Container superblock (base at block 0 and checkpoint at TEST_SB_PADDR).
            let mut sb = zero_block()?;
            set_header(&mut sb, 1, TEST_XID, 0x8000_0000 | TYPE_NX, 0);
            sb[32..36].copy_from_slice(b"NXSB");
            put32(&mut sb, 36, BLOCK as u32);
            put64(&mut sb, 40, TEST_TOTAL_BLOCKS);
            put64(&mut sb, 56, 0);
            put64(&mut sb, 64, 2);
            put32(&mut sb, 104, TEST_DESC_COUNT as u32);
            put64(&mut sb, 112, TEST_DESC_BASE);
            put32(&mut sb, 136, 0);
            put32(&mut sb, 140, 2);
            put64(&mut sb, 160, TEST_CONTAINER_OMAP_PADDR);
            put64(&mut sb, 184, TEST_VOL_OID);
            let mut sb_copy = zero_block()?;
            sb_copy.copy_from_slice(&sb);
            img.set_block(0, sb_copy)?;
            img.set_block(TEST_SB_PADDR, sb)?;

            // Checkpoint mapping block at TEST_CPM_PADDR (zero ephemeral entries).
            let mut cpm = zero_block()?;
            set_header(
                &mut cpm,
                TEST_CPM_PADDR,
                TEST_XID,
                PHYSICAL | TYPE_CHECKPOINT_MAP,
                0,
            );
            put32(&mut cpm, 32, 1);
            put32(&mut cpm, 36, 0);
            img.set_block(TEST_CPM_PADDR, cpm)?;

            // Container omap + single-leaf tree mapping TEST_VOL_OID -> TEST_VOL_PADDR.
            let mut comap = zero_block()?;
            set_header(
                &mut comap,
                TEST_CONTAINER_OMAP_PADDR,
                self.container_omap_xid,
                PHYSICAL | TYPE_OMAP,
                0,
            );
            put32(&mut comap, 40, PHYSICAL | TYPE_BTREE);
            put64(&mut comap, 48, TEST_CONTAINER_OMAP_TREE_PADDR);
            img.set_block(TEST_CONTAINER_OMAP_PADDR, comap)?;

            let mut comap_entries = KVec::new();
            let mut k = KVec::new();
            push_bytes(&mut k, &TEST_VOL_OID.to_le_bytes())?;
            push_bytes(&mut k, &TEST_XID.to_le_bytes())?;
            let mut v = KVec::new();
            push_bytes(&mut v, &0u32.to_le_bytes())?;
            push_bytes(&mut v, &(BLOCK as u32).to_le_bytes())?;
            push_bytes(&mut v, &TEST_VOL_PADDR.to_le_bytes())?;
            comap_entries.push((k, v), GFP_KERNEL)?;
            let mut comap_tree =
                make_btree_node(&comap_entries, NODE_ROOT | NODE_LEAF | NODE_FIXED, true)?;
            set_header(
                &mut comap_tree,
                TEST_CONTAINER_OMAP_TREE_PADDR,
                self.container_omap_tree_xid,
                PHYSICAL | TYPE_BTREE,
                SUBTYPE_OMAP,
            );
            img.set_block(TEST_CONTAINER_OMAP_TREE_PADDR, comap_tree)?;

            // Volume omap + tree mapping TEST_FS_ROOT_OID -> TEST_FS_ROOT_PADDR.
            let mut vomap = zero_block()?;
            set_header(
                &mut vomap,
                TEST_VOL_OMAP_PADDR,
                self.vol_omap_xid,
                PHYSICAL | TYPE_OMAP,
                0,
            );
            put32(&mut vomap, 40, PHYSICAL | TYPE_BTREE);
            put64(&mut vomap, 48, TEST_VOL_OMAP_TREE_PADDR);
            img.set_block(TEST_VOL_OMAP_PADDR, vomap)?;

            let mut vomap_entries = KVec::new();
            let mut k = KVec::new();
            push_bytes(&mut k, &TEST_FS_ROOT_OID.to_le_bytes())?;
            push_bytes(&mut k, &TEST_XID.to_le_bytes())?;
            let mut v = KVec::new();
            push_bytes(&mut v, &self.vol_omap_flags.to_le_bytes())?;
            push_bytes(&mut v, &(BLOCK as u32).to_le_bytes())?;
            let root_paddr = self.vol_omap_paddr_override.unwrap_or(TEST_FS_ROOT_PADDR);
            push_bytes(&mut v, &root_paddr.to_le_bytes())?;
            vomap_entries.push((k, v), GFP_KERNEL)?;
            if let Some((extra_oid, extra_xid, extra_paddr)) = self.vol_omap_extra_entry {
                let mut ek = KVec::new();
                push_bytes(&mut ek, &extra_oid.to_le_bytes())?;
                push_bytes(&mut ek, &extra_xid.to_le_bytes())?;
                let mut ev = KVec::new();
                push_bytes(&mut ev, &0u32.to_le_bytes())?;
                push_bytes(&mut ev, &(BLOCK as u32).to_le_bytes())?;
                push_bytes(&mut ev, &extra_paddr.to_le_bytes())?;
                vomap_entries.push((ek, ev), GFP_KERNEL)?;
            }
            let mut vomap_tree =
                make_btree_node(&vomap_entries, NODE_ROOT | NODE_LEAF | NODE_FIXED, true)?;
            set_header(
                &mut vomap_tree,
                TEST_VOL_OMAP_TREE_PADDR,
                self.vol_omap_tree_xid,
                PHYSICAL | TYPE_BTREE,
                SUBTYPE_OMAP,
            );
            img.set_block(TEST_VOL_OMAP_TREE_PADDR, vomap_tree)?;

            // Extentref tree for write-ownership validation.
            let mut extref_entries = KVec::new();
            let mut ek = KVec::new();
            push_bytes(&mut ek, &((2u64 << 60) | self.extent_paddr).to_le_bytes())?;
            let mut ev = KVec::new();
            push_bytes(
                &mut ev,
                &((1u64 << 60) | (FILE_SIZE / BLOCK as u64)).to_le_bytes(),
            )?;
            push_bytes(&mut ev, &self.inode_private_id.to_le_bytes())?;
            push_bytes(&mut ev, &1u32.to_le_bytes())?;
            extref_entries.push((ek, ev), GFP_KERNEL)?;
            let mut extref_tree = make_btree_node(&extref_entries, NODE_ROOT | NODE_LEAF, false)?;
            set_header(
                &mut extref_tree,
                TEST_EXTREF_PADDR,
                TEST_XID,
                PHYSICAL | TYPE_BTREE,
                SUBTYPE_EXTENTREF,
            );
            img.set_block(TEST_EXTREF_PADDR, extref_tree)?;

            // Volume superblock (APSB) with XART_ROLE.
            let mut vol = zero_block()?;
            set_header(&mut vol, TEST_VOL_OID, TEST_XID, TYPE_FS, 0);
            vol[32..36].copy_from_slice(b"APSB");
            put64(
                &mut vol,
                56,
                if self.hashed_dir {
                    INCOMPAT_CASE_INSENSITIVE
                } else {
                    0
                },
            );
            put32(&mut vol, 116, TYPE_BTREE);
            put64(&mut vol, 128, TEST_VOL_OMAP_PADDR);
            put64(&mut vol, 136, TEST_FS_ROOT_OID);
            put64(&mut vol, 144, TEST_EXTREF_PADDR);
            put64(&mut vol, 216, self.vol_snapshots);
            put64(&mut vol, 264, FS_UNENCRYPTED);
            put16(&mut vol, 964, XART_ROLE);
            img.set_block(TEST_VOL_PADDR, vol)?;

            // FS root tree containing dir entry, inode, and file extent.
            let mut fs_entries = KVec::new();

            // 1) REC_DIR entry in ROOT_DIR.
            let mut dk = KVec::new();
            push_bytes(
                &mut dk,
                &((REC_DIR << KEY_TYPE_SHIFT) | ROOT_DIR).to_le_bytes(),
            )?;
            let name_len = (self.name.len() + 1) as u32;
            if self.hashed_dir {
                push_bytes(&mut dk, &name_len.to_le_bytes())?;
            } else {
                push_bytes(&mut dk, &(name_len as u16).to_le_bytes())?;
            }
            push_bytes(&mut dk, self.name)?;
            dk.push(0, GFP_KERNEL)?;
            if self.dir_extra_byte {
                dk.push(0, GFP_KERNEL)?;
            }
            let mut dv = KVec::new();
            push_bytes(&mut dv, &self.dir_file_id.to_le_bytes())?;
            push_bytes(&mut dv, &0u64.to_le_bytes())?;
            push_bytes(&mut dv, &self.dir_kind.to_le_bytes())?;
            fs_entries.push((dk, dv), GFP_KERNEL)?;

            // 2) REC_INODE entry for TEST_GL_INO.
            let mut ik = KVec::new();
            push_bytes(
                &mut ik,
                &((self.inode_key_type << KEY_TYPE_SHIFT) | TEST_GL_INO).to_le_bytes(),
            )?;
            if self.inode_extra_key_byte {
                ik.push(0, GFP_KERNEL)?;
            }
            let mut iv = KVec::new();
            iv.resize(INODE_XFIELDS, 0, GFP_KERNEL)?;
            put64(&mut iv, 0, ROOT_DIR);
            put64(&mut iv, 8, self.inode_private_id);
            put64(&mut iv, 48, self.inode_internal_flags);
            put32(&mut iv, 68, self.inode_bsd_flags);
            put16(&mut iv, 80, self.inode_mode);
            if self.include_dstream {
                // xf_blob_t: count=1, used=40; x_field_t: type=8, flags=0, size=40.
                push_bytes(&mut iv, &1u16.to_le_bytes())?;
                push_bytes(&mut iv, &40u16.to_le_bytes())?;
                iv.push(XFIELD_DSTREAM, GFP_KERNEL)?;
                iv.push(0, GFP_KERNEL)?;
                push_bytes(&mut iv, &40u16.to_le_bytes())?;
                push_bytes(&mut iv, &self.dstream_size.to_le_bytes())?;
                push_bytes(&mut iv, &self.dstream_alloced_size.to_le_bytes())?;
                push_bytes(&mut iv, &self.dstream_crypto_id.to_le_bytes())?;
                push_bytes(&mut iv, &0u64.to_le_bytes())?;
                push_bytes(&mut iv, &0u64.to_le_bytes())?;
            } else {
                push_bytes(&mut iv, &0u16.to_le_bytes())?;
                push_bytes(&mut iv, &0u16.to_le_bytes())?;
            }
            fs_entries.push((ik, iv), GFP_KERNEL)?;

            // 3) REC_FILE_EXTENT entry for TEST_GL_PRIVATE_ID.
            let mut fk = KVec::new();
            push_bytes(
                &mut fk,
                &((self.extent_key_type << KEY_TYPE_SHIFT) | TEST_GL_PRIVATE_ID).to_le_bytes(),
            )?;
            push_bytes(&mut fk, &0u64.to_le_bytes())?;
            if self.extent_extra_key_byte {
                fk.push(0, GFP_KERNEL)?;
            }
            let mut fv = KVec::new();
            push_bytes(&mut fv, &FILE_SIZE.to_le_bytes())?;
            push_bytes(&mut fv, &self.extent_paddr.to_le_bytes())?;
            push_bytes(&mut fv, &self.extent_crypto_id.to_le_bytes())?;
            fs_entries.push((fk, fv), GFP_KERNEL)?;

            let mut fs_root = make_btree_node(&fs_entries, self.fs_node_flags, false)?;
            set_header(
                &mut fs_root,
                TEST_FS_ROOT_OID,
                TEST_XID,
                TYPE_BTREE,
                SUBTYPE_FSTREE,
            );
            img.set_block(TEST_FS_ROOT_PADDR, fs_root)?;

            Ok(img)
        }
    }

    #[test]
    fn valid_gigalocker_ro_and_rw() -> Result<()> {
        let img = FixtureCfg::valid().build()?;
        let expected = TEST_GL_EXTENT_PADDR * BLOCK as u64;
        assert_eq!(locate_io(&img, false), Ok(expected));
        assert_eq!(locate_io(&img, true), Ok(expected));

        // UUID-prefixed `.gl` name and case-sensitive (unhashed) volume work too.
        let mut cfg = FixtureCfg::valid();
        cfg.name = b"01234567-89ab-cdef-0123-456789abcdef.gl";
        cfg.hashed_dir = false;
        let img2 = cfg.build()?;
        assert_eq!(locate_io(&img2, true), Ok(expected));
        Ok(())
    }

    #[test]
    fn rejects_zero_paddr_in_extent_and_omap() -> Result<()> {
        let mut cfg = FixtureCfg::valid();
        cfg.extent_paddr = 0;
        let img = cfg.build()?;
        assert_eq!(locate_io(&img, false), Err(ENOTSUPP));
        assert_eq!(locate_io(&img, true), Err(ENOTSUPP));

        let mut cfg2 = FixtureCfg::valid();
        cfg2.vol_omap_paddr_override = Some(0);
        let img2 = cfg2.build()?;
        assert_eq!(locate_io(&img2, false), Err(EINVAL));
        Ok(())
    }

    #[test]
    fn rejects_encrypted_or_deleted_omap_and_unsupported_node_flags() -> Result<()> {
        let mut cfg = FixtureCfg::valid();
        cfg.vol_omap_flags = OMAP_ENCRYPTED;
        assert_eq!(locate_io(&cfg.build()?, false), Err(ENOTSUPP));

        let mut cfg2 = FixtureCfg::valid();
        cfg2.vol_omap_flags = OMAP_DELETED;
        assert_eq!(locate_io(&cfg2.build()?, false), Err(ENOTSUPP));

        let mut cfg3 = FixtureCfg::valid();
        cfg3.fs_node_flags = NODE_ROOT | NODE_LEAF | NODE_HASHED;
        assert_eq!(locate_io(&cfg3.build()?, false), Err(ENOTSUPP));

        let mut cfg4 = FixtureCfg::valid();
        cfg4.fs_node_flags = NODE_ROOT | NODE_LEAF | NODE_NOHEADER;
        assert_eq!(locate_io(&cfg4.build()?, false), Err(ENOTSUPP));
        Ok(())
    }

    #[test]
    fn rejects_bad_inode_type_flags_and_dstream() -> Result<()> {
        // Non-regular inode (symlink).
        let mut cfg = FixtureCfg::valid();
        cfg.inode_mode = 0o120777;
        assert_eq!(locate_io(&cfg.build()?, false), Err(ENOTSUPP));

        // Compressed inode.
        let mut cfg2 = FixtureCfg::valid();
        cfg2.inode_bsd_flags = UF_COMPRESSED;
        assert_eq!(locate_io(&cfg2.build()?, false), Err(ENOTSUPP));

        // Sparse inode.
        let mut cfg3 = FixtureCfg::valid();
        cfg3.inode_internal_flags = INODE_IS_SPARSE;
        assert_eq!(locate_io(&cfg3.build()?, false), Err(ENOTSUPP));

        // Encrypted XFIELD_DSTREAM.
        let mut cfg4 = FixtureCfg::valid();
        cfg4.dstream_crypto_id = 7;
        assert_eq!(locate_io(&cfg4.build()?, false), Err(ENOTSUPP));

        // Mismatched XFIELD_DSTREAM size.
        let mut cfg5 = FixtureCfg::valid();
        cfg5.dstream_size = FILE_SIZE - BLOCK as u64;
        assert_eq!(locate_io(&cfg5.build()?, false), Err(ENOTSUPP));

        // Missing XFIELD_DSTREAM.
        let mut cfg6 = FixtureCfg::valid();
        cfg6.include_dstream = false;
        assert_eq!(locate_io(&cfg6.build()?, false), Err(EINVAL));
        Ok(())
    }

    #[test]
    fn rejects_bad_dir_type_key_lengths_and_rw_ownership() -> Result<()> {
        // Non-regular directory entry type.
        let mut cfg = FixtureCfg::valid();
        cfg.dir_kind = 10;
        assert_eq!(locate_io(&cfg.build()?, false), Err(ENOTSUPP));

        // Trailing bytes in directory key.
        let mut cfg2 = FixtureCfg::valid();
        cfg2.dir_extra_byte = true;
        assert_eq!(locate_io(&cfg2.build()?, false), Err(EINVAL));

        // Oversized inode key.
        let mut cfg3 = FixtureCfg::valid();
        cfg3.inode_extra_key_byte = true;
        assert_eq!(locate_io(&cfg3.build()?, false), Err(EINVAL));

        // Oversized extent key.
        let mut cfg4 = FixtureCfg::valid();
        cfg4.extent_extra_key_byte = true;
        assert_eq!(locate_io(&cfg4.build()?, false), Err(EINVAL));

        // Encrypted extent.
        let mut cfg5 = FixtureCfg::valid();
        cfg5.extent_crypto_id = 1;
        assert_eq!(locate_io(&cfg5.build()?, false), Err(ENOTSUPP));

        // Snapshotted volume still works read-only, fails closed for writes.
        let mut cfg6 = FixtureCfg::valid();
        cfg6.vol_snapshots = 1;
        let img6 = cfg6.build()?;
        assert_eq!(
            locate_io(&img6, false),
            Ok(TEST_GL_EXTENT_PADDR * BLOCK as u64)
        );
        assert_eq!(locate_io(&img6, true), Err(ENOTSUPP));
        Ok(())
    }

    #[test]
    fn rejects_ids_that_spill_into_the_key_type() -> Result<()> {
        // The directory entry's inode number carries type bits 0x4, so its
        // inode lookup would match a type 0x7 (REC_INODE | 0x4) record.
        let mut cfg = FixtureCfg::valid();
        cfg.dir_file_id = (0x4 << KEY_TYPE_SHIFT) | TEST_GL_INO;
        cfg.inode_key_type = REC_INODE | 0x4;
        let img = cfg.build()?;
        assert_eq!(locate_io(&img, false), Err(EINVAL));
        assert_eq!(locate_io(&img, true), Err(EINVAL));

        // The inode's private ID carries type bit 0x1, so its extent lookup
        // would match a REC_DIR (REC_FILE_EXTENT | 0x1) record.
        let mut cfg2 = FixtureCfg::valid();
        cfg2.inode_private_id = (0x1 << KEY_TYPE_SHIFT) | TEST_GL_PRIVATE_ID;
        cfg2.extent_key_type = REC_DIR;
        let img2 = cfg2.build()?;
        assert_eq!(locate_io(&img2, false), Err(EINVAL));
        assert_eq!(locate_io(&img2, true), Err(EINVAL));

        // Type bits that are already set in the key type alias instead: the
        // inode number with bit 60 still builds a REC_INODE key, and the
        // private ID with bit 63 still builds a REC_FILE_EXTENT key, each
        // for the valid record with the low 60 bits.
        let mut cfg3 = FixtureCfg::valid();
        cfg3.dir_file_id = (0x1 << KEY_TYPE_SHIFT) | TEST_GL_INO;
        let img3 = cfg3.build()?;
        assert_eq!(locate_io(&img3, false), Err(EINVAL));
        assert_eq!(locate_io(&img3, true), Err(EINVAL));

        let mut cfg4 = FixtureCfg::valid();
        cfg4.inode_private_id = (0x8 << KEY_TYPE_SHIFT) | TEST_GL_PRIVATE_ID;
        let img4 = cfg4.build()?;
        assert_eq!(locate_io(&img4, false), Err(EINVAL));
        assert_eq!(locate_io(&img4, true), Err(EINVAL));
        Ok(())
    }

    #[test]
    fn rejects_future_omap_xid_unordered_or_duplicate_omap_keys_and_bad_alloced_size() -> Result<()>
    {
        // Future-xid container omap and container omap tree.
        let mut cfg = FixtureCfg::valid();
        cfg.container_omap_xid = TEST_XID + 1;
        assert_eq!(locate_io(&cfg.build()?, false), Err(EINVAL));

        let mut cfg2 = FixtureCfg::valid();
        cfg2.container_omap_tree_xid = TEST_XID + 1;
        assert_eq!(locate_io(&cfg2.build()?, false), Err(EINVAL));

        // Future-xid volume omap and volume omap tree.
        let mut cfg3 = FixtureCfg::valid();
        cfg3.vol_omap_xid = TEST_XID + 1;
        assert_eq!(locate_io(&cfg3.build()?, false), Err(EINVAL));

        let mut cfg4 = FixtureCfg::valid();
        cfg4.vol_omap_tree_xid = TEST_XID + 1;
        assert_eq!(locate_io(&cfg4.build()?, false), Err(EINVAL));

        // Duplicate (oid, xid) entry in OMAP leaf pointing at a conflicting block.
        let mut cfg5 = FixtureCfg::valid();
        cfg5.vol_omap_extra_entry = Some((TEST_FS_ROOT_OID, TEST_XID, TEST_FS_ROOT_PADDR + 1));
        assert_eq!(locate_io(&cfg5.build()?, false), Err(EINVAL));

        // Unsorted OMAP leaf entries (lower oid or lower xid for same oid).
        let mut cfg6 = FixtureCfg::valid();
        cfg6.vol_omap_extra_entry = Some((TEST_FS_ROOT_OID - 1, TEST_XID, TEST_FS_ROOT_PADDR + 1));
        assert_eq!(locate_io(&cfg6.build()?, false), Err(EINVAL));

        let mut cfg7 = FixtureCfg::valid();
        cfg7.vol_omap_extra_entry = Some((TEST_FS_ROOT_OID, TEST_XID - 1, TEST_FS_ROOT_PADDR + 1));
        assert_eq!(locate_io(&cfg7.build()?, false), Err(EINVAL));

        // Strictly ascending extra OMAP entry remains valid.
        let mut cfg8 = FixtureCfg::valid();
        cfg8.vol_omap_extra_entry = Some((TEST_FS_ROOT_OID + 1, TEST_XID, TEST_FS_ROOT_PADDR + 1));
        assert_eq!(
            locate_io(&cfg8.build()?, false),
            Ok(TEST_GL_EXTENT_PADDR * BLOCK as u64)
        );

        // Mismatched XFIELD_DSTREAM alloced_size (< FILE_SIZE and > FILE_SIZE).
        let mut cfg9 = FixtureCfg::valid();
        cfg9.dstream_alloced_size = FILE_SIZE - BLOCK as u64;
        assert_eq!(locate_io(&cfg9.build()?, false), Err(ENOTSUPP));
        assert_eq!(locate_io(&cfg9.build()?, true), Err(ENOTSUPP));

        let mut cfg10 = FixtureCfg::valid();
        cfg10.dstream_alloced_size = FILE_SIZE + BLOCK as u64;
        assert_eq!(locate_io(&cfg10.build()?, false), Err(ENOTSUPP));
        assert_eq!(locate_io(&cfg10.build()?, true), Err(ENOTSUPP));
        Ok(())
    }
}
