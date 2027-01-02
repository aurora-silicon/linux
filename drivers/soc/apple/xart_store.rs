// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj

//! Device-wide xART gigalocker record store.
//!
//! The APFS locator identifies the existing `.gl` file's physical extent.
//! This module validates records and serves SEP reads from that extent. It
//! never creates storage. Writes are opt-in and require narrow APFS checks
//! for an unshared, unsnapshotted extent.

use crate::shim;
use kernel::prelude::*;

/// The raw-extent owner opens this whole partition (the iBoot system container,
/// where the gigalocker lives) on the internal ANS NVMe disk and serves the
/// gigalocker window directly.
pub(crate) const OWNER_LABEL: &CStr = c"iBootSystemContainer";

const BLOCK_SIZE: usize = 0x1000;
const SLOT_SIZE: usize = 0x9000;
const HEADER_SIZE: usize = 0x22;
const DELETE_SIZE: usize = BLOCK_SIZE;
/// The current `.gl` format occupies one contiguous six-MiB APFS file extent.
/// Unsupported layouts fail closed in `xart_apfs::locate`.
const STORE_SIZE: u64 = 0x600000;
const MAX_SLOTS: usize = 4096;

pub(crate) const MAX_VALUE: usize = 0x8000;

const KEY_KIND: usize = 0x01;
const KEY_UUID: usize = 0x02;
const LENGTH: usize = 0x12;
const CRC: usize = 0x16;
const REVISION: usize = 0x1a;
const PAYLOAD: usize = HEADER_SIZE;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Key {
    pub(crate) kind: u8,
    pub(crate) uuid: [u8; 16],
}

impl Key {
    pub(crate) const fn new(kind: u8, uuid: [u8; 16]) -> Key {
        Key { kind, uuid }
    }

    pub(crate) const fn root(kind: u8) -> Key {
        Key {
            kind,
            uuid: [0; 16],
        }
    }
}

pub(crate) trait XartIo {
    fn size(&self) -> Result<u64>;
    fn read_block_exact(&self, offset: u64, buf: &mut [u8]) -> Result<()>;
    fn write_block_exact(&self, offset: u64, buf: &[u8]) -> Result<()>;
    fn sync(&self) -> Result<()>;
}

/// Resolves the physical byte offset of the xART gigalocker (`.gl`) extent
/// within the backing container block device.
///
/// When `writes_enabled` is true, an implementation must verify that the
/// returned extent is exclusively owned (unshared, with no snapshots or
/// pending revert) before permitting writes to land there.
///
/// The in-kernel APFS resolver (`xart_apfs::ApfsExtentResolver`) implements
/// this trait when `CONFIG_APPLE_SEP_XART_APFS` is enabled. A future upstream
/// submission can provide an alternate resolver or omit in-kernel APFS parsing
/// without touching core xART store logic.
pub(crate) trait ExtentResolver<I: XartIo = shim::StoreFile> {
    fn resolve_extent(&self, file: &I, writes_enabled: bool) -> Result<u64>;
}

/// Fail-closed resolver used when `CONFIG_APPLE_SEP_XART_APFS` is disabled.
#[cfg_attr(
    all(CONFIG_APPLE_SEP_XART_APFS, not(CONFIG_APPLE_SEP_KUNIT_TEST)),
    allow(dead_code)
)]
pub(crate) struct DisabledExtentResolver;

impl<I: XartIo> ExtentResolver<I> for DisabledExtentResolver {
    fn resolve_extent(&self, _file: &I, _writes_enabled: bool) -> Result<u64> {
        Err(EOPNOTSUPP)
    }
}

impl XartIo for shim::StoreFile {
    fn size(&self) -> Result<u64> {
        shim::StoreFile::size(self)
    }

    fn read_block_exact(&self, offset: u64, buf: &mut [u8]) -> Result<()> {
        shim::StoreFile::read_block_exact(self, offset, buf)
    }

    fn write_block_exact(&self, offset: u64, buf: &[u8]) -> Result<()> {
        shim::StoreFile::write_block_exact(self, offset, buf)
    }

    fn sync(&self) -> Result<()> {
        shim::StoreFile::sync(self)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum SlotState {
    Free,
    Live,
    PendingDelete,
}

#[derive(Clone, Copy)]
struct Slot {
    state: SlotState,
    key: Key,
    len: u32,
    crc: u32,
    revision: u64,
}

impl Slot {
    const FREE: Slot = Slot {
        state: SlotState::Free,
        key: Key::root(0),
        len: 0,
        crc: 0,
        revision: 0,
    };

    fn is_free(&self) -> bool {
        self.state == SlotState::Free
    }

    fn is_live(&self) -> bool {
        self.state == SlotState::Live
    }

    fn matches(&self, key: &Key) -> bool {
        self.is_live() && self.key == *key
    }

    fn mark_pending_delete(&mut self) {
        self.state = SlotState::PendingDelete;
    }
}

pub(crate) struct Store<I: XartIo = shim::StoreFile> {
    file: I,
    /// Byte offset of the APFS-resolved gigalocker extent in the container.
    base: u64,
    slots: KVec<Slot>,
    revision: u64,
    revision_at_load: u64,
    writes_enabled: bool,
    valid_records: usize,
    malformed_records: usize,
    duplicate_records: usize,
    repaired_records: usize,
    /// Set with `xart_guard`: refuses writes to records Linux did not create.
    guard: Option<crate::xart_guard::Guard>,
    /// Live keys whose reads were delivered to the enclave while this store is
    /// read-only (initrd bring-up or read-only retry before `finish_attach()`).
    /// Writable stores leave this empty and forward directly to `guard`.
    delivered_reads: crate::xart_guard::DeliveredReads,
}

fn le32(bytes: &[u8], off: usize) -> u32 {
    u32::from_le_bytes([bytes[off], bytes[off + 1], bytes[off + 2], bytes[off + 3]])
}

fn le64(bytes: &[u8], off: usize) -> u64 {
    u64::from_le_bytes([
        bytes[off],
        bytes[off + 1],
        bytes[off + 2],
        bytes[off + 3],
        bytes[off + 4],
        bytes[off + 5],
        bytes[off + 6],
        bytes[off + 7],
    ])
}

fn valid_key(key: &Key) -> bool {
    (1..=4).contains(&key.kind) && (key.kind > 2 || key.uuid == [0; 16])
}

impl Store {
    /// Opens the iBoot system container, resolves `.gl` through the default
    /// [`ExtentResolver`], then validates the record store at exactly that
    /// extent. A nonzero start sector is an assertion against the resolved
    /// extent, never an override of it.
    pub(crate) fn open_owner(writes_enabled: bool, start_sector: u64) -> Result<Store> {
        let resolver = crate::sep_apfs::default_extent_resolver();
        Self::open_owner_with(&resolver, writes_enabled, start_sector)
    }

    /// Opens the iBoot system container using an explicit [`ExtentResolver`].
    pub(crate) fn open_owner_with<R: ExtentResolver<shim::StoreFile>>(
        resolver: &R,
        writes_enabled: bool,
        start_sector: u64,
    ) -> Result<Store> {
        let file = shim::StoreFile::open_internal_block(OWNER_LABEL, writes_enabled)?;
        Self::open_resolved(file, resolver, writes_enabled, start_sector)
    }

    /// Opens a caller-selected block mapping at offset zero.
    ///
    /// The separate xART self-test module uses this entry point with its fixed
    /// loop-only mapper name, so it can execute the real parser and write
    /// ordering without enabling SEP.
    #[allow(dead_code)]
    pub(crate) fn open_at(path: &CStr, writes_enabled: bool) -> Result<Store> {
        Self::open_based(path, writes_enabled, 0)
    }

    /// Opens `path` and serves the [`STORE_SIZE`] window starting at byte
    /// `base`. The window must be block-aligned and fit within the device; the
    /// logical store is always exactly [`STORE_SIZE`], so a larger backing
    /// device (the raw container) serves only its gigalocker extent.
    ///
    /// The block handle's writability equals `writes_enabled`, and repair runs
    /// when writes are enabled. The APFS owner is always read-only.
    fn open_based(path: &CStr, writes_enabled: bool, base: u64) -> Result<Store> {
        let file = shim::StoreFile::open_block(path, writes_enabled)?;
        Self::open_file(file, writes_enabled, base)
    }

}

impl<I: XartIo> Store<I> {
    /// Resolves the gigalocker extent through `resolver`, checks any caller
    /// `start_sector` assertion against it, and opens the validated store on
    /// the same handle.
    fn open_resolved<R: ExtentResolver<I>>(
        file: I,
        resolver: &R,
        arm_writes: bool,
        start_sector: u64,
    ) -> Result<Store<I>> {
        let base = resolver.resolve_extent(&file, arm_writes)?;
        if start_sector != 0 && start_sector.checked_mul(512).ok_or(EINVAL)? != base {
            return Err(EINVAL);
        }
        Self::open_file(file, arm_writes, base)
    }

    /// Complete record validation using the same handle with which APFS
    /// ownership was resolved, avoiding a close/reopen window.
    fn open_file(file: I, arm_writes: bool, base: u64) -> Result<Store<I>> {
        let size = file.size()?;
        if base % BLOCK_SIZE as u64 != 0 || STORE_SIZE % BLOCK_SIZE as u64 != 0 {
            return Err(EINVAL);
        }
        let end = base.checked_add(STORE_SIZE).ok_or(EINVAL)?;
        if end > size {
            return Err(EINVAL);
        }
        let count = (STORE_SIZE / SLOT_SIZE as u64) as usize;
        if count == 0 || count > MAX_SLOTS {
            return Err(EINVAL);
        }

        let mut slots = KVec::with_capacity(count, GFP_KERNEL)?;
        for _ in 0..count {
            slots.push(Slot::FREE, GFP_KERNEL)?;
        }
        let mut store = Store {
            file,
            base,
            slots,
            revision: 0,
            revision_at_load: 0,
            // Discovery is always read-only. Do not arm even repair writes
            // until the required root records have validated.
            writes_enabled: false,
            valid_records: 0,
            malformed_records: 0,
            duplicate_records: 0,
            repaired_records: 0,
            guard: None,
            delivered_reads: crate::xart_guard::DeliveredReads::new(),
        };
        store.scan()?;
        // Serving an empty or unrelated 6 MiB mapping is the failure mode that
        // originally desynchronised SEP's anti-replay state. This Linux driver is never
        // the authority that provisions a blank device-wide store. Require
        // both existing root families before any mailbox registration can run.
        if store.find(&Key::root(1)).is_none() || store.find(&Key::root(2)).is_none() {
            return Err(ENODATA);
        }
        if arm_writes && (store.malformed_records != 0 || store.duplicate_records != 0) {
            return Err(EIO);
        }
        store.writes_enabled = arm_writes;
        if arm_writes {
            store.repair_disk()?;
        }
        store.revision_at_load = store.revision;
        Ok(store)
    }

    fn slot_offset(slot: usize) -> u64 {
        (slot * SLOT_SIZE) as u64
    }

    fn scan(&mut self) -> Result<()> {
        let mut raw = KVec::with_capacity(SLOT_SIZE, GFP_KERNEL)?;
        raw.resize(SLOT_SIZE, 0, GFP_KERNEL)?;

        for idx in 0..self.slots.len() {
            self.file
                .read_block_exact(self.base + Self::slot_offset(idx), &mut raw)?;
            let kind = raw[KEY_KIND];
            if kind == 0 {
                continue;
            }

            let mut uuid = [0u8; 16];
            uuid.copy_from_slice(&raw[KEY_UUID..KEY_UUID + 16]);
            let key = Key { kind, uuid };
            let len = le32(&raw, LENGTH) as usize;
            let crc = le32(&raw, CRC);
            let revision = le64(&raw, REVISION);
            let valid = valid_key(&key)
                && (1..=MAX_VALUE).contains(&len)
                && crc32_ieee(&raw[PAYLOAD..PAYLOAD + len.min(MAX_VALUE)]) == crc;

            if !valid {
                self.malformed_records += 1;
                continue;
            }

            self.revision = self.revision.max(revision);
            let candidate = Slot {
                state: SlotState::Live,
                key,
                len: len as u32,
                crc,
                revision,
            };

            if let Some(old) = self.find(&key) {
                self.duplicate_records += 1;
                // Equal revisions keep the later physical slot: the forward
                // scan resolves a tie to the last writer.
                if revision >= self.slots[old].revision {
                    self.slots[old] = Slot::FREE;
                    self.slots[idx] = candidate;
                }
            } else {
                self.slots[idx] = candidate;
            }
        }

        self.valid_records = self.live_count();
        Ok(())
    }

    fn live_count(&self) -> usize {
        self.slots.iter().filter(|slot| slot.is_live()).count()
    }

    /// Removes malformed records and duplicate losers only after the mapping
    /// has passed its complete read-only scan and both root records exist.
    fn repair_disk(&mut self) -> Result<()> {
        let mut header = KVec::with_capacity(DELETE_SIZE, GFP_KERNEL)?;
        header.resize(DELETE_SIZE, 0, GFP_KERNEL)?;

        for idx in 0..self.slots.len() {
            if self.slots[idx].is_live() {
                continue;
            }
            self.file
                .read_block_exact(self.base + Self::slot_offset(idx), &mut header)?;
            if header[KEY_KIND] != 0 {
                self.delete_slot(idx)?;
                self.repaired_records += 1;
            }
        }
        Ok(())
    }

    fn find(&self, key: &Key) -> Option<usize> {
        let mut best: Option<usize> = None;
        for (idx, slot) in self.slots.iter().enumerate() {
            if !slot.matches(key) {
                continue;
            }
            if best.is_none_or(|old| slot.revision >= self.slots[old].revision) {
                best = Some(idx);
            }
        }
        best
    }

    /// Slots that hold nothing. `write()` puts a new record in one of them and
    /// keeps another free.
    pub(crate) fn free_slots(&self) -> usize {
        self.slots.iter().filter(|slot| slot.is_free()).count()
    }

    fn find_free(&self, skip: usize) -> Option<usize> {
        self.slots
            .iter()
            .enumerate()
            .filter(|(_, slot)| slot.is_free())
            .nth(skip)
            .map(|(idx, _)| idx)
    }

    fn write_zero_block(&self, slot: usize) -> Result<()> {
        let mut zero = KVec::with_capacity(DELETE_SIZE, GFP_KERNEL)?;
        zero.resize(DELETE_SIZE, 0, GFP_KERNEL)?;
        self.file
            .write_block_exact(self.base + Self::slot_offset(slot), &zero)
    }

    fn delete_slot(&self, slot: usize) -> Result<()> {
        self.write_zero_block(slot)?;
        self.file.sync()
    }

    /// Zeroes and syncs every `PendingDelete` slot, always rewriting the zero
    /// header block before `sync()` so a failed buffered writeback is retried
    /// cleanly.
    fn flush_pending_deletes(&mut self) -> Result<()> {
        let mut first_err: Option<Error> = None;
        for idx in 0..self.slots.len() {
            if self.slots[idx].state != SlotState::PendingDelete {
                continue;
            }
            match self.delete_slot(idx) {
                Ok(()) => self.slots[idx] = Slot::FREE,
                Err(e) => {
                    if first_err.is_none() {
                        first_err = Some(e);
                    }
                }
            }
        }
        match first_err {
            Some(e) => Err(e),
            None => Ok(()),
        }
    }

    fn read_record(&self, key: &Key) -> Result<Option<KVec<u8>>> {
        if !valid_key(key) {
            return Err(EINVAL);
        }
        let Some(idx) = self.find(key) else {
            return Ok(None);
        };
        let slot = self.slots[idx];
        let mut raw = KVec::with_capacity(SLOT_SIZE, GFP_KERNEL)?;
        raw.resize(SLOT_SIZE, 0, GFP_KERNEL)?;
        self.file
            .read_block_exact(self.base + Self::slot_offset(idx), &mut raw)?;

        let mut uuid = [0u8; 16];
        uuid.copy_from_slice(&raw[KEY_UUID..KEY_UUID + 16]);
        let disk_key = Key {
            kind: raw[KEY_KIND],
            uuid,
        };
        let len = le32(&raw, LENGTH) as usize;
        if disk_key != *key
            || len != slot.len as usize
            || le32(&raw, CRC) != slot.crc
            || le64(&raw, REVISION) != slot.revision
            || crc32_ieee(&raw[PAYLOAD..PAYLOAD + len]) != slot.crc
        {
            return Err(EIO);
        }

        let mut value = KVec::with_capacity(len, GFP_KERNEL)?;
        value.extend_from_slice(&raw[PAYLOAD..PAYLOAD + len], GFP_KERNEL)?;
        Ok(Some(value))
    }

    pub(crate) fn read(&self, key: &Key) -> Result<Option<KVec<u8>>> {
        self.read_record(key)
    }

    pub(crate) fn note_read_delivered(&mut self, key: &Key) {
        if !self.writes_enabled {
            let live = self.find(key).is_some();
            self.delivered_reads.record(key, live);
        }
        if let Some(guard) = self.guard.as_mut() {
            guard.note_read(key);
        }
    }

    /// Returns and clears the keys whose reads were delivered through this
    /// read-only store, so `finish_attach()` can hand them to the reopened store.
    pub(crate) fn take_delivered_reads(&mut self) -> crate::xart_guard::DeliveredReads {
        self.delivered_reads.take()
    }

    /// Replays keys whose reads were delivered before this store was reopened.
    /// Writable stores forward directly to `guard` (no-op when unguarded) and
    /// never populate `delivered_reads`; read-only fallback stores retain live
    /// keys for a later `finish_attach()` retry.
    pub(crate) fn replay_delivered_reads(&mut self, prior: &crate::xart_guard::DeliveredReads) {
        for key in prior.as_slice() {
            self.note_read_delivered(key);
        }
    }

    pub(crate) fn write(&mut self, key: &Key, value: &[u8]) -> Result<()> {
        if !self.writes_enabled {
            return Err(EROFS);
        }
        if !valid_key(key) || value.is_empty() || value.len() > MAX_VALUE {
            return Err(EINVAL);
        }

        if let Some(guard) = self.guard.as_mut() {
            guard.check(key, true)?;
            if let Some(why) = guard.take_save_previous() {
                self.save_previous(key, why)?;
            }
        }

        // Flush any slots left pending deletion by an earlier I/O error before
        // allocating a fresh slot and writing a new record.
        self.flush_pending_deletes()?;

        let old = self.find(key);
        // A new key skips the first free slot; a replacement reuses it.
        let fresh = self.find_free(usize::from(old.is_none())).ok_or(ENOSPC)?;
        let revision = self.revision.checked_add(1).ok_or(EINVAL)?;
        let crc = crc32_ieee(value);

        let mut raw = KVec::with_capacity(SLOT_SIZE, GFP_KERNEL)?;
        raw.resize(SLOT_SIZE, 0, GFP_KERNEL)?;
        raw[KEY_KIND] = key.kind;
        raw[KEY_UUID..KEY_UUID + 16].copy_from_slice(&key.uuid);
        raw[LENGTH..LENGTH + 4].copy_from_slice(&(value.len() as u32).to_le_bytes());
        raw[CRC..CRC + 4].copy_from_slice(&crc.to_le_bytes());
        raw[REVISION..REVISION + 8].copy_from_slice(&revision.to_le_bytes());
        raw[PAYLOAD..PAYLOAD + value.len()].copy_from_slice(value);

        // The new record becomes authoritative only after its complete slot is
        // durable. If writing or syncing `fresh` fails, keep `old` live and
        // track `fresh` as `PendingDelete` (advancing `self.revision`) so a
        // partial or unacknowledged write on the block device is never reused
        // or left stale before being explicitly zeroed and synced.
        self.revision = revision;
        if let Err(e) = self
            .file
            .write_block_exact(self.base + Self::slot_offset(fresh), &raw)
            .and_then(|()| self.file.sync())
        {
            self.slots[fresh].mark_pending_delete();
            return Err(e);
        }

        self.slots[fresh] = Slot {
            state: SlotState::Live,
            key: *key,
            len: value.len() as u32,
            crc,
            revision,
        };
        if let Some(old) = old {
            self.slots[old].mark_pending_delete();
        }
        self.valid_records = self.live_count();

        self.flush_pending_deletes()?;
        Ok(())
    }

    /// Saves the current value of `key` before the guard lets the enclave
    /// rewrite it, and logs the rewrite. Refuses it when that fails.
    fn save_previous(&mut self, key: &Key, why: crate::xart_guard::Rewrite) -> Result<()> {
        let saved = match self.read_record(key) {
            Ok(Some(value)) => crate::xart_guard::save_previous(key, &value),
            Ok(None) => Err(ENOENT),
            Err(e) => Err(e),
        };
        match saved {
            Ok(()) => {
                pr_notice_ratelimited!(
                    "xART guard: allowed one rewrite of kind-{} record {} {}; its previous value is in {}\n",
                    key.kind,
                    crate::xart_guard::Id(&key.uuid),
                    why.describe(),
                    crate::xart_guard::PREVIOUS_PATH
                );
                Ok(())
            }
            Err(e) => {
                if let Some(guard) = self.guard.as_mut() {
                    guard.refuse_unsaved(key, why, e);
                }
                Err(EPERM)
            }
        }
    }

    pub(crate) fn delete(&mut self, key: &Key) -> Result<bool> {
        if !valid_key(key) {
            return Err(EINVAL);
        }
        let Some(idx) = self.find(key) else {
            if self.writes_enabled {
                self.flush_pending_deletes()?;
            }
            return Ok(false);
        };
        if !self.writes_enabled {
            return Err(EROFS);
        }
        if let Some(guard) = self.guard.as_mut() {
            guard.check(key, false)?;
        }

        // Flush any older `PendingDelete` copies before removing the live slot
        // so a crash or error cannot leave an older revision behind as the sole
        // surviving copy and resurrect the deleted key on the next boot.
        self.flush_pending_deletes()?;

        // Keep `idx` in `PendingDelete` until both the zero block write and the
        // follow-up `sync()` succeed so a failed buffered writeback never frees
        // the slot early or lets a retry return `Ok(false)` unsynced.
        self.slots[idx].mark_pending_delete();
        self.valid_records = self.live_count();
        self.flush_pending_deletes()?;
        Ok(true)
    }

    /// Whether this store accepts writes: it was opened for writing (every
    /// open but the key-store-only initrd phase's) and APFS proved the extent
    /// writable.
    pub(crate) fn writes_enabled(&self) -> bool {
        self.writes_enabled
    }

    /// Every live record's key, for the guard's view of what predates it.
    pub(crate) fn live_keys(&self) -> Result<KVec<Key>> {
        let mut keys = KVec::new();
        for slot in self.slots.iter().filter(|slot| slot.is_live()) {
            keys.push(slot.key, GFP_KERNEL)?;
        }
        Ok(keys)
    }

    /// From now on, refuses the enclave's writes to records Linux did not
    /// create. See [`crate::xart_guard`].
    pub(crate) fn set_guard(&mut self, level: u8) -> Result<()> {
        let keys = self.live_keys()?;
        let mut guard = crate::xart_guard::Guard::open(level, keys);
        let prior = self.delivered_reads.take();
        guard.note_reads(prior.as_slice());
        self.guard = Some(guard);
        Ok(())
    }

    /// Entries in the guard's list now, or `None` without a guarded list.
    pub(crate) fn guard_listed_now(&self) -> Option<u64> {
        self.guard.as_ref().and_then(|guard| guard.listed_now())
    }

    /// Entries in the guard's list at load, or `None` without a guarded list.
    pub(crate) fn guard_listed_at_load(&self) -> Option<u64> {
        self.guard.as_ref().and_then(|guard| guard.listed_at_load())
    }

    /// Store's max revision now, or `None` when writes are disabled.
    pub(crate) fn revision_now(&self) -> Option<u64> {
        self.writes_enabled.then_some(self.revision)
    }

    /// Store's max revision at load, or `None` when writes are disabled.
    pub(crate) fn revision_at_load(&self) -> Option<u64> {
        self.writes_enabled.then_some(self.revision_at_load)
    }

    /// The guard's effective level and whether its list was loaded, or
    /// `None` when no guard runs.
    pub(crate) fn guard_state(&self) -> Option<(u8, bool)> {
        self.guard
            .as_ref()
            .map(|guard| (guard.effective_level(), guard.list_loaded()))
    }

    /// The enclave's requests the guard refused since it was set, 0 without one.
    pub(crate) fn guard_refusals(&self) -> usize {
        self.guard.as_ref().map_or(0, |guard| guard.refusals())
    }

    /// Byte offset of the APFS-resolved gigalocker extent in the container.
    pub(crate) fn base(&self) -> u64 {
        self.base
    }

    pub(crate) fn summary(&self) -> (usize, usize, u64, usize, usize, usize, bool) {
        (
            self.slots.len(),
            self.valid_records,
            self.revision,
            self.malformed_records,
            self.duplicate_records,
            self.repaired_records,
            self.writes_enabled,
        )
    }
}

/// Reflected CRC-32/ISO-HDLC (the IEEE CRC-32 used in gigalocker records).
pub(crate) const fn crc32_ieee(data: &[u8]) -> u32 {
    let mut crc = 0xffff_ffffu32;
    let mut i = 0;
    while i < data.len() {
        crc ^= data[i] as u32;
        let mut bit = 0;
        while bit < 8 {
            crc = if crc & 1 != 0 {
                (crc >> 1) ^ 0xedb8_8320
            } else {
                crc >> 1
            };
            bit += 1;
        }
        i += 1;
    }
    crc ^ 0xffff_ffff
}

static_assert!(crc32_ieee(b"123456789") == 0xcbf4_3926);

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_xart_store)]
mod tests {
    use super::*;
    use kernel::sync::{Arc, Mutex};

    struct MemState {
        durable: KVec<Option<KVec<u8>>>,
        staged: KVec<Option<KVec<u8>>>,
        write_calls: usize,
        sync_calls: usize,
        fail_write_at: Option<usize>,
        fail_sync_at: Option<usize>,
        persist_on_sync_fail: bool,
    }

    #[derive(Clone)]
    struct MemoryBlock {
        inner: Arc<Mutex<MemState>>,
    }

    impl MemoryBlock {
        fn new() -> Result<Self> {
            let num_slots = (STORE_SIZE / SLOT_SIZE as u64) as usize + 1;
            let mut durable = KVec::with_capacity(num_slots, GFP_KERNEL)?;
            let mut staged = KVec::with_capacity(num_slots, GFP_KERNEL)?;
            for _ in 0..num_slots {
                durable.push(None, GFP_KERNEL)?;
                staged.push(None, GFP_KERNEL)?;
            }
            let inner = Arc::pin_init(
                kernel::new_mutex!(MemState {
                    durable,
                    staged,
                    write_calls: 0,
                    sync_calls: 0,
                    fail_write_at: None,
                    fail_sync_at: None,
                    persist_on_sync_fail: false,
                }),
                GFP_KERNEL,
            )?;
            Ok(Self { inner })
        }

        fn seed_record(&self, slot: usize, key: Key, value: &[u8], revision: u64) -> Result<()> {
            let mut raw = KVec::with_capacity(SLOT_SIZE, GFP_KERNEL)?;
            raw.resize(SLOT_SIZE, 0, GFP_KERNEL)?;
            let crc = crc32_ieee(value);
            raw[KEY_KIND] = key.kind;
            raw[KEY_UUID..KEY_UUID + 16].copy_from_slice(&key.uuid);
            raw[LENGTH..LENGTH + 4].copy_from_slice(&(value.len() as u32).to_le_bytes());
            raw[CRC..CRC + 4].copy_from_slice(&crc.to_le_bytes());
            raw[REVISION..REVISION + 8].copy_from_slice(&revision.to_le_bytes());
            raw[PAYLOAD..PAYLOAD + value.len()].copy_from_slice(value);
            let mut st = self.inner.lock();
            st.durable[slot] = Some(raw);
            st.staged[slot] = None;
            Ok(())
        }

        fn set_fail_write_at(&self, call: Option<usize>) {
            let mut st = self.inner.lock();
            st.write_calls = 0;
            st.fail_write_at = call;
        }

        fn set_fail_sync_at(&self, call: Option<usize>) {
            let mut st = self.inner.lock();
            st.sync_calls = 0;
            st.fail_sync_at = call;
        }

        fn set_persist_on_sync_fail(&self, persist: bool) {
            let mut st = self.inner.lock();
            st.persist_on_sync_fail = persist;
        }

        fn slot_kind(&self, slot: usize) -> u8 {
            let st = self.inner.lock();
            st.durable[slot]
                .as_ref()
                .map_or(0, |buf| buf[KEY_KIND])
        }

        /// Returns a fresh backing store containing only durable writes,
        /// modeling a reboot that drops any unsynced page-cache pages.
        fn snapshot_durable(&self) -> Result<Self> {
            let snap = Self::new()?;
            let st = self.inner.lock();
            let mut dst = snap.inner.lock();
            for idx in 0..st.durable.len() {
                if let Some(src) = st.durable[idx].as_ref() {
                    let mut copy = KVec::with_capacity(src.len(), GFP_KERNEL)?;
                    copy.extend_from_slice(src.as_slice(), GFP_KERNEL)?;
                    dst.durable[idx] = Some(copy);
                }
            }
            drop(dst);
            drop(st);
            Ok(snap)
        }
    }

    impl XartIo for MemoryBlock {
        fn size(&self) -> Result<u64> {
            Ok(STORE_SIZE)
        }

        fn read_block_exact(&self, offset: u64, buf: &mut [u8]) -> Result<()> {
            let end = offset.checked_add(buf.len() as u64).ok_or(EINVAL)?;
            if end > STORE_SIZE {
                return Err(EINVAL);
            }
            let st = self.inner.lock();
            let mut pos = 0usize;
            while pos < buf.len() {
                let abs = offset as usize + pos;
                let slot = abs / SLOT_SIZE;
                let off = abs % SLOT_SIZE;
                let chunk = (SLOT_SIZE - off).min(buf.len() - pos);
                let backing = st.staged[slot].as_ref().or(st.durable[slot].as_ref());
                match backing {
                    Some(data) => buf[pos..pos + chunk].copy_from_slice(&data[off..off + chunk]),
                    None => buf[pos..pos + chunk].fill(0),
                }
                pos += chunk;
            }
            Ok(())
        }

        fn write_block_exact(&self, offset: u64, buf: &[u8]) -> Result<()> {
            let end = offset.checked_add(buf.len() as u64).ok_or(EINVAL)?;
            if end > STORE_SIZE {
                return Err(EINVAL);
            }
            let mut st = self.inner.lock();
            st.write_calls += 1;
            if st.fail_write_at == Some(st.write_calls) {
                return Err(EIO);
            }
            let mut pos = 0usize;
            while pos < buf.len() {
                let abs = offset as usize + pos;
                let slot = abs / SLOT_SIZE;
                let off = abs % SLOT_SIZE;
                let chunk = (SLOT_SIZE - off).min(buf.len() - pos);
                if st.staged[slot].is_none() {
                    let mut page = KVec::with_capacity(SLOT_SIZE, GFP_KERNEL)?;
                    if let Some(dur) = st.durable[slot].as_ref() {
                        page.extend_from_slice(dur.as_slice(), GFP_KERNEL)?;
                    } else {
                        page.resize(SLOT_SIZE, 0, GFP_KERNEL)?;
                    }
                    st.staged[slot] = Some(page);
                }
                if let Some(data) = st.staged[slot].as_mut() {
                    data[off..off + chunk].copy_from_slice(&buf[pos..pos + chunk]);
                }
                pos += chunk;
            }
            Ok(())
        }

        fn sync(&self) -> Result<()> {
            let mut st = self.inner.lock();
            st.sync_calls += 1;
            let failed = st.fail_sync_at == Some(st.sync_calls);
            if failed && !st.persist_on_sync_fail {
                // Model Linux buffered block writeback errors, which drop
                // failed dirty pages and report the error once.
                for slot in st.staged.iter_mut() {
                    *slot = None;
                }
                return Err(EIO);
            }
            for idx in 0..st.staged.len() {
                if let Some(page) = st.staged[idx].take() {
                    st.durable[idx] = Some(page);
                }
            }
            if failed {
                return Err(EIO);
            }
            Ok(())
        }
    }

    fn seeded_disk(k: Key, val: &[u8]) -> Result<MemoryBlock> {
        let disk = MemoryBlock::new()?;
        disk.seed_record(0, Key::root(1), b"root1", 1)?;
        disk.seed_record(1, Key::root(2), b"root2", 2)?;
        disk.seed_record(2, k, val, 10)?;
        Ok(disk)
    }

    #[test]
    fn free_slots_are_those_a_write_may_use() {
        let key = Key::new(3, [0x11; 16]);
        let disk = seeded_disk(key, b"old-value").unwrap();
        let mut store = Store::open_file(disk.clone(), true, 0).unwrap();
        let all = store.slots.len();
        assert_eq!(store.free_slots(), all - 3);

        store.write(&key, b"new-value").unwrap();
        assert_eq!(store.free_slots(), all - 3);
        store.write(&Key::new(3, [0x22; 16]), b"another").unwrap();
        assert_eq!(store.free_slots(), all - 4);

        // The superseded slot could not be cleared, so nothing may reuse it.
        disk.set_fail_write_at(Some(2));
        assert!(store.write(&key, b"third-value").is_err());
        assert_eq!(store.free_slots(), all - 5);
    }

    #[test]
    fn test_write_delete_old_error_retried_and_reopens_writable() {
        let key = Key::new(3, [0x11; 16]);
        let key2 = Key::new(3, [0x22; 16]);
        let disk = seeded_disk(key, b"old-value").unwrap();
        let mut store = Store::open_file(disk.clone(), true, 0).unwrap();

        // Fail the 2nd write_block_exact (zeroing the superseded slot 2).
        disk.set_fail_write_at(Some(2));
        assert!(store.write(&key, b"new-value").is_err());

        // Replacement is durable and live; old slot 2 is PendingDelete, not Free.
        assert_eq!(store.read(&key).unwrap().unwrap().as_slice(), b"new-value");
        assert_eq!(store.slots[2].state, SlotState::PendingDelete);
        assert_eq!(store.summary().1, 3);
        assert_eq!(store.summary().2, 11);
        assert_ne!(disk.slot_kind(2), 0);

        // Reopening writable right now fails closed due to the duplicate on disk.
        assert!(Store::open_file(disk.snapshot_durable().unwrap(), true, 0).is_err());

        // Once storage recovers, the next write flushes PendingDelete slot 2.
        disk.set_fail_write_at(None);
        assert!(store.write(&key2, b"second-key").is_ok());
        assert_eq!(store.slots[2].state, SlotState::Free);
        assert_eq!(disk.slot_kind(2), 0);

        let reopened = Store::open_file(disk.snapshot_durable().unwrap(), true, 0).unwrap();
        let (_, valid, rev, malformed, dups, _, writable) = reopened.summary();
        assert!(writable);
        assert_eq!(valid, 4);
        assert_eq!(rev, 12);
        assert_eq!(malformed, 0);
        assert_eq!(dups, 0);
        assert_eq!(reopened.read(&key).unwrap().unwrap().as_slice(), b"new-value");
        assert_eq!(reopened.read(&key2).unwrap().unwrap().as_slice(), b"second-key");
    }

    #[test]
    fn test_write_sync_error_drops_dirty_pages_and_preserves_old_key() {
        let key = Key::new(3, [0x33; 16]);
        let key2 = Key::new(3, [0x34; 16]);
        let disk = seeded_disk(key, b"v1").unwrap();
        let mut store = Store::open_file(disk.clone(), true, 0).unwrap();

        // Fail the 1st sync() after writing fresh slot 3; buffered writeback
        // drops the unsynced dirty pages for slot 3.
        disk.set_fail_sync_at(Some(1));
        assert!(store.write(&key, b"v2").is_err());

        // Old slot 2 stays Live and readable; slot 3 is PendingDelete (not Free)
        // and revision advanced so no future write collides with rev 11.
        assert_eq!(store.slots[2].state, SlotState::Live);
        assert_eq!(store.slots[3].state, SlotState::PendingDelete);
        assert_eq!(store.summary().1, 3);
        assert_eq!(store.summary().2, 11);
        assert_ne!(disk.slot_kind(2), 0);
        assert_eq!(disk.slot_kind(3), 0);
        assert_eq!(store.read(&key).unwrap().unwrap().as_slice(), b"v1");

        // Writing an unrelated key zeroes PendingDelete slot 3 and must NOT
        // zero old slot 2, preserving `key = v1` across reboot.
        disk.set_fail_sync_at(None);
        assert!(store.write(&key2, b"other").is_ok());
        assert_eq!(store.slots[2].state, SlotState::Live);
        assert_eq!(store.slots[3].state, SlotState::Free);
        assert_ne!(disk.slot_kind(2), 0);

        let reopened = Store::open_file(disk.snapshot_durable().unwrap(), true, 0).unwrap();
        let (_, valid, rev, malformed, dups, _, writable) = reopened.summary();
        assert!(writable);
        assert_eq!(valid, 4);
        assert_eq!(rev, 12);
        assert_eq!(malformed, 0);
        assert_eq!(dups, 0);
        assert_eq!(reopened.read(&key).unwrap().unwrap().as_slice(), b"v1");
        assert_eq!(reopened.read(&key2).unwrap().unwrap().as_slice(), b"other");

        // Replacing `key` afterward commits v3 cleanly.
        assert!(store.write(&key, b"v3").is_ok());
        let reopened2 = Store::open_file(disk.snapshot_durable().unwrap(), true, 0).unwrap();
        assert!(reopened2.writes_enabled());
        assert_eq!(reopened2.summary().4, 0);
        assert_eq!(reopened2.read(&key).unwrap().unwrap().as_slice(), b"v3");
    }

    #[test]
    fn test_write_sync_error_after_persist_cleans_unacked_slot() {
        let key = Key::new(3, [0x35; 16]);
        let key2 = Key::new(3, [0x36; 16]);
        let disk = seeded_disk(key, b"v1").unwrap();
        let mut store = Store::open_file(disk.clone(), true, 0).unwrap();

        // Model a cache-flush error where slot 3 actually reached disk before
        // sync() returned EIO.
        disk.set_persist_on_sync_fail(true);
        disk.set_fail_sync_at(Some(1));
        assert!(store.write(&key, b"v2").is_err());

        assert_eq!(store.slots[2].state, SlotState::Live);
        assert_eq!(store.slots[3].state, SlotState::PendingDelete);
        assert_ne!(disk.slot_kind(2), 0);
        assert_ne!(disk.slot_kind(3), 0);
        assert_eq!(store.read(&key).unwrap().unwrap().as_slice(), b"v1");

        // Next write clears the unacknowledged slot 3 before writing key2.
        disk.set_persist_on_sync_fail(false);
        disk.set_fail_sync_at(None);
        assert!(store.write(&key2, b"other").is_ok());
        assert_eq!(store.slots[3].state, SlotState::Free);
        assert_eq!(disk.slot_kind(3), 0);

        let reopened = Store::open_file(disk.snapshot_durable().unwrap(), true, 0).unwrap();
        assert!(reopened.writes_enabled());
        assert_eq!(reopened.summary().4, 0);
        assert_eq!(reopened.read(&key).unwrap().unwrap().as_slice(), b"v1");
        assert_eq!(reopened.read(&key2).unwrap().unwrap().as_slice(), b"other");
    }

    #[test]
    fn test_delete_old_sync_error_rewrites_zero_block_on_retry() {
        let key = Key::new(3, [0x44; 16]);
        let key2 = Key::new(3, [0x55; 16]);
        let disk = seeded_disk(key, b"v1").unwrap();
        let mut store = Store::open_file(disk.clone(), true, 0).unwrap();

        // 1st sync (fresh v2) succeeds; 2nd sync (delete_slot(old)) fails and
        // drops the dirty zero block so slot 2 still holds v1 on disk.
        disk.set_fail_sync_at(Some(2));
        assert!(store.write(&key, b"v2").is_err());
        assert_eq!(store.slots[2].state, SlotState::PendingDelete);
        assert_ne!(disk.slot_kind(2), 0);
        assert_eq!(store.read(&key).unwrap().unwrap().as_slice(), b"v2");

        // Recovery rewrites the zero block to slot 2 and syncs it cleanly.
        disk.set_fail_sync_at(None);
        assert!(store.write(&key2, b"extra").is_ok());
        assert_eq!(store.slots[2].state, SlotState::Free);
        assert_eq!(disk.slot_kind(2), 0);

        let reopened = Store::open_file(disk.snapshot_durable().unwrap(), true, 0).unwrap();
        assert!(reopened.writes_enabled());
        assert_eq!(reopened.summary().4, 0);
        assert_eq!(reopened.read(&key).unwrap().unwrap().as_slice(), b"v2");
        assert_eq!(reopened.read(&key2).unwrap().unwrap().as_slice(), b"extra");
    }

    #[test]
    fn test_delete_flushes_pending_old_before_zeroing_live() {
        let key = Key::new(3, [0x61; 16]);
        let disk = seeded_disk(key, b"v1").unwrap();
        let mut store = Store::open_file(disk.clone(), true, 0).unwrap();

        // Leave slot 2 (v1) PendingDelete on disk while slot 3 (v2) is Live.
        disk.set_fail_sync_at(Some(2));
        assert!(store.write(&key, b"v2").is_err());
        assert_eq!(store.slots[2].state, SlotState::PendingDelete);
        assert_eq!(store.slots[3].state, SlotState::Live);
        assert_ne!(disk.slot_kind(2), 0);
        assert_ne!(disk.slot_kind(3), 0);

        // If flushing PendingDelete slot 2 fails, delete() must fail before
        // touching Live slot 3 so stale v1 can never become the sole survivor.
        disk.set_fail_sync_at(None);
        disk.set_fail_write_at(Some(1));
        assert!(store.delete(&key).is_err());
        assert_eq!(store.slots[2].state, SlotState::PendingDelete);
        assert_eq!(store.slots[3].state, SlotState::Live);
        assert_ne!(disk.slot_kind(2), 0);
        assert_ne!(disk.slot_kind(3), 0);

        // If clearing slot 2 succeeds (1st sync) and clearing slot 3 fails
        // (2nd sync), slot 2 is already durably zeroed and cannot resurrect v1.
        disk.set_fail_write_at(None);
        disk.set_fail_sync_at(Some(2));
        assert!(store.delete(&key).is_err());
        assert_eq!(store.slots[2].state, SlotState::Free);
        assert_eq!(disk.slot_kind(2), 0);
        assert_eq!(store.slots[3].state, SlotState::PendingDelete);

        // Retrying delete() finishes clearing slot 3 via the None branch.
        disk.set_fail_sync_at(None);
        assert_eq!(store.delete(&key).unwrap(), false);
        assert_eq!(store.slots[3].state, SlotState::Free);
        assert_eq!(disk.slot_kind(3), 0);

        let reopened = Store::open_file(disk.snapshot_durable().unwrap(), true, 0).unwrap();
        assert!(reopened.writes_enabled());
        assert_eq!(reopened.summary().4, 0);
        assert!(reopened.read(&key).unwrap().is_none());
    }

    #[test]
    fn test_delete_sync_error_keeps_pending_and_retries_on_none_branch() {
        let key = Key::new(3, [0x66; 16]);
        let disk = seeded_disk(key, b"to-delete").unwrap();
        let mut store = Store::open_file(disk.clone(), true, 0).unwrap();

        // Zero block write succeeds; follow-up sync() fails and drops the dirty
        // zero block so slot 2 still holds the record on disk.
        disk.set_fail_sync_at(Some(1));
        assert!(store.delete(&key).is_err());

        // Slot 2 must stay PendingDelete (not reusable by find_free).
        assert_ne!(disk.slot_kind(2), 0);
        assert_eq!(store.slots[2].state, SlotState::PendingDelete);
        assert_ne!(store.find_free(0), Some(2));
        assert_eq!(store.summary().1, 2);
        assert!(store.read(&key).unwrap().is_none());

        // Retrying delete() while sync() still fails must return Err, not Ok(false).
        disk.set_fail_sync_at(Some(1));
        assert!(store.delete(&key).is_err());
        assert_eq!(store.slots[2].state, SlotState::PendingDelete);
        assert_ne!(disk.slot_kind(2), 0);

        // Once storage recovers, retrying delete() rewrites the zero block and
        // syncs slot 2 before returning Ok(false).
        disk.set_fail_sync_at(None);
        assert_eq!(store.delete(&key).unwrap(), false);
        assert_eq!(store.slots[2].state, SlotState::Free);
        assert_eq!(disk.slot_kind(2), 0);

        let reopened_deleted = Store::open_file(disk.snapshot_durable().unwrap(), true, 0).unwrap();
        assert!(reopened_deleted.writes_enabled());
        assert_eq!(reopened_deleted.summary().4, 0);
        assert!(reopened_deleted.read(&key).unwrap().is_none());

        assert!(store.write(&key, b"recreated").is_ok());
        let reopened = Store::open_file(disk.snapshot_durable().unwrap(), true, 0).unwrap();
        assert!(reopened.writes_enabled());
        assert_eq!(reopened.summary().4, 0);
        assert_eq!(reopened.read(&key).unwrap().unwrap().as_slice(), b"recreated");
    }

    struct FixedExtentResolver(u64);

    impl<I: XartIo> ExtentResolver<I> for FixedExtentResolver {
        fn resolve_extent(&self, _file: &I, _writes_enabled: bool) -> Result<u64> {
            Ok(self.0)
        }
    }

    #[test]
    fn test_extent_resolver_boundary_and_disabled_fallback() {
        let key = Key::new(3, [0x77; 16]);
        let disk = seeded_disk(key, b"resolved").unwrap();

        // Disabled resolver fails closed with EOPNOTSUPP.
        assert_eq!(
            Store::open_resolved(disk.clone(), &DisabledExtentResolver, false, 0).err(),
            Some(EOPNOTSUPP)
        );
        assert_eq!(
            Store::open_resolved(disk.clone(), &DisabledExtentResolver, true, 0).err(),
            Some(EOPNOTSUPP)
        );

        // Fixed resolver opens cleanly at base 0 and enforces start_sector assertion.
        let store = Store::open_resolved(disk.clone(), &FixedExtentResolver(0), false, 0).unwrap();
        assert_eq!(store.base(), 0);
        assert_eq!(store.read(&key).unwrap().unwrap().as_slice(), b"resolved");

        assert_eq!(
            Store::open_resolved(disk, &FixedExtentResolver(0), false, 8).err(),
            Some(EINVAL)
        );
    }

    #[test]
    fn test_revision_accessors_track_load_vs_writes_and_readonly() {
        let key = Key::new(3, [0x88; 16]);
        let disk = seeded_disk(key, b"rev-init").unwrap();

        let ro = Store::open_file(disk.clone(), false, 0).unwrap();
        assert_eq!(ro.revision_at_load(), None);
        assert_eq!(ro.revision_now(), None);

        let mut rw = Store::open_file(disk.clone(), true, 0).unwrap();
        let initial = rw.revision_at_load().unwrap();
        assert_eq!(rw.revision_now(), Some(initial));

        // Writing advances revision_now without altering revision_at_load.
        assert!(rw.write(&key, b"rev-updated").is_ok());
        assert_eq!(rw.revision_at_load(), Some(initial));
        assert_eq!(rw.revision_now(), Some(initial + 1));

        // Reopening observes the persisted revision at load.
        let reopened = Store::open_file(disk.snapshot_durable().unwrap(), true, 0).unwrap();
        assert_eq!(reopened.revision_at_load(), Some(initial + 1));
        assert_eq!(reopened.revision_now(), Some(initial + 1));
    }
}
