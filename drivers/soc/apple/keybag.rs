// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj

//! Host-side persistence for the key bag.
//!
//! `0x02` copies the bag out enclave-wrapped, `0x03` reloads it. NEVER create a
//! second bag while a stored blob exists — it orphans the previous one in the
//! enclave with no recovery; [`NoStoredKeyBag`] enforces this by type.

use crate::shim;
use crate::store::crc16_ccitt_false;
use crate::xart_guard::Unfinished;
use kernel::prelude::*;

pub(crate) const KEYBAG_PATH: &CStr = c"/var/lib/aurora-sep-keybag.bin";

kernel::sync::global_lock! {
    // SAFETY: `init_record_lock` runs in module init, before the driver is
    // registered and so before any record can be read or written.
    unsafe(uninit) static RECORD_LOCK: Mutex<()> = ();
}

/// Held by every read and every write of a record, a writer's across any read
/// it checks first. Each writer rewrites the same file in place (a rewrite
/// truncates it, the key-store field is written into it), so a reader must not
/// see a record half rewritten, and a check and the write it allows must not be
/// split by another writer: two field bytes written into a record that a
/// rewrite has just turned into an intent or a refusal would make it unreadable.
type RecordGuard = kernel::sync::GlobalGuard<RECORD_LOCK>;

/// Initializes the lock that serializes record reads and writes.
///
/// # Safety
///
/// Call exactly once, in module init, before the driver is registered.
pub(crate) unsafe fn init_record_lock() {
    // SAFETY: The caller calls this once, before any record is read or written.
    unsafe { RECORD_LOCK.init() };
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum Slot {
    Identity,
}

impl Slot {
    pub(crate) fn path(self) -> &'static CStr {
        match self {
            Slot::Identity => KEYBAG_PATH,
        }
    }
}

const MAGIC: [u8; 16] = *b"APPLE-SEP-KBAG01";
/// v2 stores the bag secret; a v1 record is refused, not reinterpreted.
const VERSION: u32 = 2;

/// Written before CREATE_KEYBAG is sent: until it is replaced, a bag may
/// exist unnamed.
const STATE_INTENT: u32 = 0;
const STATE_COMMITTED: u32 = 1;
/// Create refused by the enclave: nothing exists, retry allowed (unlike an
/// intent record, where a bag may exist unnamed — block retry).
const STATE_REFUSED: u32 = 2;
/// UUID field is the bag's own, read back via `0x06`; state 1 holds the
/// host-generated one, and for an identity bag these differ.
const STATE_COMMITTED_BAG_UUID: u32 = 3;

/// Only an `AsGenerated` UUID may be repaired on a mismatch; adopting one for a
/// read-back record would point it at a different bag and strand the real one.
pub(crate) use crate::keybag_identity::{SnapshotIdentity, UuidProvenance};

impl UuidProvenance {
    fn state(self) -> u32 {
        match self {
            Self::AsGenerated => STATE_COMMITTED,
            Self::ReadBackFromBag => STATE_COMMITTED_BAG_UUID,
        }
    }

    fn from_state(state: u32) -> Option<Self> {
        match state {
            STATE_COMMITTED => Some(Self::AsGenerated),
            STATE_COMMITTED_BAG_UUID => Some(Self::ReadBackFromBag),
            _ => None,
        }
    }
}

const OFF_VERSION: usize = 0x10;
const OFF_STATE: usize = 0x14;
const OFF_LEN: usize = 0x18;
const OFF_CRC: usize = 0x1c;
/// The key store a committed bag was made by (see [`decode_key_store`]), in
/// the two bytes after the 16-bit CRC.
const OFF_KEY_STORE: usize = 0x1e;
const OFF_UUID: usize = 0x20;
const OFF_SECRET_LEN: usize = 0x30;
const HEADER: usize = 0x34;

static_assert!(OFF_VERSION == MAGIC.len());
static_assert!(OFF_STATE == OFF_VERSION + 4);
static_assert!(OFF_LEN == OFF_STATE + 4);
static_assert!(OFF_CRC == OFF_LEN + 4);
static_assert!(OFF_KEY_STORE == OFF_CRC + 2);
static_assert!(OFF_UUID == OFF_KEY_STORE + 2);
static_assert!(OFF_SECRET_LEN == OFF_UUID + UUID_LEN);
static_assert!(HEADER == OFF_SECRET_LEN + 4);

pub(crate) const UUID_LEN: usize = 16;

const MAX_WRAPPED: usize = crate::store::MAX_VALUE;

/// The key-store field: the first word of the CREATE_KEYBAG of the profile
/// whose key store made the bag (2 for 13.5, 5 for variant 5), whatever form
/// the create that succeeded took, then its bitwise complement; two zero
/// bytes when it was not recorded (records from earlier drivers). It is
/// outside the CRC, so earlier drivers, which never read these bytes in a
/// committed record, still accept it. A pair that is neither is refused.
fn decode_key_store(field: [u8; 2]) -> Result<Option<u32>> {
    match field {
        [0, 0] => Ok(None),
        [variant, check] if variant != 0 && check == !variant => Ok(Some(u32::from(variant))),
        _ => Err(EINVAL),
    }
}

fn encode_key_store(variant: Option<u32>) -> Result<[u8; 2]> {
    match variant {
        None => Ok([0, 0]),
        Some(variant) => match u8::try_from(variant) {
            Ok(v) if v != 0 => Ok([v, !v]),
            _ => Err(EINVAL),
        },
    }
}

/// Proof the host holds no bag; create takes one by value, so it is unreachable
/// without it and unrepeatable with it.
pub(crate) struct NoStoredKeyBag {
    slot: Slot,
}

impl NoStoredKeyBag {
    pub(crate) fn slot(&self) -> Slot {
        self.slot
    }

    #[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
    pub(crate) fn for_test() -> Self {
        NoStoredKeyBag {
            slot: Slot::Identity,
        }
    }
}

pub(crate) struct StoredKeyBag {
    wrapped: KVec<u8>,
    uuid: [u8; UUID_LEN],
    secret: crate::Secret,
    provenance: UuidProvenance,
    key_store_variant: Option<u32>,
    on_initramfs: bool,
}

impl StoredKeyBag {
    /// Whether this copy was read from the initramfs: the key-store-only
    /// initrd's copy, which the real root's replaces after switch_root. Taken
    /// from the file that was read, not from the attach phase, which ends
    /// only after switch_root.
    pub(crate) fn read_from_initrd(&self) -> bool {
        self.on_initramfs
    }

    /// The key store that made the bag, as the first word of that store's own
    /// CREATE_KEYBAG (not the form the create took; see
    /// [`crate::identity_create::recorded_key_store`]), always in 1..=255;
    /// `None` for a record written before the field was kept.
    pub(crate) fn key_store_variant(&self) -> Option<u32> {
        self.key_store_variant
    }

    pub(crate) fn wrapped(&self) -> &[u8] {
        &self.wrapped
    }

    pub(crate) fn uuid(&self) -> &[u8; UUID_LEN] {
        &self.uuid
    }

    pub(crate) fn uuid_provenance(&self) -> UuidProvenance {
        self.provenance
    }

    pub(crate) fn secret(&self) -> &[u8] {
        &self.secret
    }
}

pub(crate) enum State {
    Present(StoredKeyBag),
    Absent(NoStoredKeyBag),
}

/// CRC preimage; this byte order is the on-disk contract — changing it breaks
/// records written by an earlier build.
fn checksum_input(
    state: u32,
    wrapped: &[u8],
    uuid: &[u8; UUID_LEN],
    secret: &[u8],
) -> Result<crate::Secret> {
    let mut v = KVec::new();
    v.extend_from_slice(&VERSION.to_le_bytes(), GFP_KERNEL)?;
    v.extend_from_slice(&state.to_le_bytes(), GFP_KERNEL)?;
    v.extend_from_slice(&(wrapped.len() as u32).to_le_bytes(), GFP_KERNEL)?;
    v.extend_from_slice(&(secret.len() as u32).to_le_bytes(), GFP_KERNEL)?;
    v.extend_from_slice(uuid, GFP_KERNEL)?;
    v.extend_from_slice(wrapped, GFP_KERNEL)?;
    v.extend_from_slice(secret, GFP_KERNEL)?;
    Ok(crate::Secret(v))
}

/// Absent only when the file is missing; every other unreadable state errors —
/// "cannot tell" must never read as "nothing here", which would orphan a bag.
/// Takes [`RECORD_LOCK`], so it never sees a record a writer is rewriting.
pub(crate) fn read(slot: Slot) -> Result<State> {
    let held = RECORD_LOCK.lock();
    read_locked(&held, slot)
}

/// [`read`], for a writer that already holds [`RECORD_LOCK`].
fn read_locked(held: &RecordGuard, slot: Slot) -> Result<State> {
    match shim::StoreFile::open_readonly(slot.path()) {
        Ok(file) => read_from(held, &file, slot),
        Err(e) if e == ENOENT => Ok(State::Absent(NoStoredKeyBag { slot })),
        Err(e) => Err(e),
    }
}

/// Decodes the record in `file`, an open copy of `slot`'s, as [`read`] does.
fn read_from(_held: &RecordGuard, file: &shim::StoreFile, slot: Slot) -> Result<State> {
    let size = file.size()?;
    if size < HEADER as u64 {
        return Err(EINVAL);
    }

    let mut head = [0u8; HEADER];
    file.read_exact(0, &mut head)?;
    if head[..MAGIC.len()] != MAGIC {
        return Err(EINVAL);
    }
    let version = u32::from_le_bytes([
        head[OFF_VERSION],
        head[OFF_VERSION + 1],
        head[OFF_VERSION + 2],
        head[OFF_VERSION + 3],
    ]);
    if version != VERSION {
        return Err(ENOTSYNC);
    }
    let state = u32::from_le_bytes([
        head[OFF_STATE],
        head[OFF_STATE + 1],
        head[OFF_STATE + 2],
        head[OFF_STATE + 3],
    ]);
    if state == STATE_REFUSED {
        let expected_crc = crc16_ccitt_false(&checksum_input(state, &[], &[0; UUID_LEN], &[])?);
        let crc = u16::from_le_bytes([head[OFF_CRC], head[OFF_CRC + 1]]);
        if size != HEADER as u64
            || crc != expected_crc
            || head[OFF_LEN..OFF_CRC].iter().any(|byte| *byte != 0)
            || head[OFF_CRC + 2..].iter().any(|byte| *byte != 0)
        {
            return Err(EINVAL);
        }
        return Ok(State::Absent(NoStoredKeyBag { slot }));
    }
    let Some(provenance) = UuidProvenance::from_state(state) else {
        // Intent or unknown state: a bag may exist unnamed; creating again would
        // orphan it permanently.
        return Err(EEXIST);
    };

    let len = u32::from_le_bytes([
        head[OFF_LEN],
        head[OFF_LEN + 1],
        head[OFF_LEN + 2],
        head[OFF_LEN + 3],
    ]) as usize;
    if len == 0 || len > MAX_WRAPPED || size < (HEADER + len) as u64 {
        return Err(EINVAL);
    }
    let crc = u16::from_le_bytes([head[OFF_CRC], head[OFF_CRC + 1]]);
    let key_store_variant = decode_key_store([head[OFF_KEY_STORE], head[OFF_KEY_STORE + 1]])?;

    let mut uuid = [0u8; UUID_LEN];
    uuid.copy_from_slice(&head[OFF_UUID..OFF_UUID + UUID_LEN]);

    let secret_len = u32::from_le_bytes([
        head[OFF_SECRET_LEN],
        head[OFF_SECRET_LEN + 1],
        head[OFF_SECRET_LEN + 2],
        head[OFF_SECRET_LEN + 3],
    ]) as usize;
    if secret_len > MAX_WRAPPED || size < (HEADER + len + secret_len) as u64 {
        return Err(EINVAL);
    }

    let mut wrapped = KVec::with_capacity(len, GFP_KERNEL)?;
    wrapped.resize(len, 0, GFP_KERNEL)?;
    file.read_exact(HEADER as u64, &mut wrapped)?;

    let mut secret_bytes = KVec::with_capacity(secret_len, GFP_KERNEL)?;
    secret_bytes.resize(secret_len, 0, GFP_KERNEL)?;
    if secret_len > 0 {
        file.read_exact((HEADER + len) as u64, &mut secret_bytes)?;
    }

    if size != (HEADER + len + secret_len) as u64 {
        return Err(EINVAL);
    }
    let secret = crate::Secret(secret_bytes);

    if crc16_ccitt_false(&checksum_input(state, &wrapped, &uuid, &secret)?) != crc {
        return Err(EINVAL);
    }

    Ok(State::Present(StoredKeyBag {
        wrapped,
        uuid,
        secret,
        provenance,
        key_store_variant,
        on_initramfs: file.on_initramfs(),
    }))
}

/// What a probe-time [`read`] of the record says, for fixing the profile (see
/// [`crate::profile::for_record_at_probe`]).
pub(crate) fn record_at_probe(read: &Result<State>) -> crate::profile::RecordAtProbe {
    use crate::profile::RecordAtProbe;
    match read {
        Ok(State::Present(stored)) => match stored.key_store_variant {
            Some(variant) => RecordAtProbe::Recorded(variant),
            None => RecordAtProbe::Unrecorded,
        },
        Ok(State::Absent(_)) => RecordAtProbe::Absent,
        Err(_) => RecordAtProbe::Unreadable,
    }
}

/// An intent's UUID field records [`Unfinished`]: `AXGI`, a kind byte
/// (`0` unguarded, `1` guarded entry count, `2` unguarded xART max revision),
/// three zero bytes, then the little-endian `u64` value. Older drivers left it
/// zero; every driver reads unknown kinds as an ambiguous intent (`EEXIST`).
const MARK_MAGIC: &[u8; 4] = b"AXGI";

fn encode_mark(unfinished: Unfinished) -> [u8; UUID_LEN] {
    let mut uuid = [0u8; UUID_LEN];
    let (kind, value) = match unfinished {
        Unfinished::Unmarked => return uuid,
        Unfinished::Unguarded => (0, 0),
        Unfinished::Guarded(entries) => (1, entries),
        Unfinished::Revision(rev) => (2, rev),
    };
    uuid[..4].copy_from_slice(MARK_MAGIC);
    uuid[4] = kind;
    uuid[8..].copy_from_slice(&value.to_le_bytes());
    uuid
}

fn decode_mark(uuid: &[u8; UUID_LEN]) -> Option<Unfinished> {
    if *uuid == [0; UUID_LEN] {
        return Some(Unfinished::Unmarked);
    }
    if &uuid[..4] != MARK_MAGIC || uuid[5..8] != [0; 3] {
        return None;
    }
    let mut value = [0u8; 8];
    value.copy_from_slice(&uuid[8..]);
    let value = u64::from_le_bytes(value);
    match uuid[4] {
        0 if value == 0 => Some(Unfinished::Unguarded),
        1 => Some(Unfinished::Guarded(value)),
        2 => Some(Unfinished::Revision(value)),
        _ => None,
    }
}

/// Records the intent, with Linux's list as it is now.
pub(crate) fn write_intent(slot: Slot, unfinished: Unfinished) -> Result<()> {
    write_record(slot, STATE_INTENT, &[], &encode_mark(unfinished), &[], None)
}

/// Decodes an intent header; an error for anything but one intact intent.
fn decode_intent(head: &[u8; HEADER]) -> Result<Unfinished> {
    let word =
        |off: usize| u32::from_le_bytes([head[off], head[off + 1], head[off + 2], head[off + 3]]);
    if head[..MAGIC.len()] != MAGIC {
        return Err(EINVAL);
    }
    if word(OFF_VERSION) != VERSION {
        return Err(ENOTSYNC);
    }
    if word(OFF_STATE) != STATE_INTENT || word(OFF_LEN) != 0 || word(OFF_SECRET_LEN) != 0 {
        return Err(EEXIST);
    }
    let mut uuid = [0u8; UUID_LEN];
    uuid.copy_from_slice(&head[OFF_UUID..OFF_UUID + UUID_LEN]);
    let crc = u16::from_le_bytes([head[OFF_CRC], head[OFF_CRC + 1]]);
    if head[OFF_CRC + 2..OFF_CRC + 4] != [0; 2]
        || crc16_ccitt_false(&checksum_input(STATE_INTENT, &[], &uuid, &[])?) != crc
    {
        return Err(EINVAL);
    }
    decode_mark(&uuid).ok_or(EEXIST)
}

/// The intent in `slot`, which [`read`] reports as `EEXIST`. Takes
/// [`RECORD_LOCK`], as [`read`] does.
pub(crate) fn unfinished(slot: Slot) -> Result<Unfinished> {
    let _held = RECORD_LOCK.lock();
    let file = shim::StoreFile::open_readonly(slot.path())?;
    if file.size()? != HEADER as u64 {
        return Err(EINVAL);
    }
    let mut head = [0u8; HEADER];
    file.read_exact(0, &mut head)?;
    decode_intent(&head)
}

/// The no-bag proof for sending an unfinished create again; the file must
/// still hold the intent that was judged.
pub(crate) fn retry_unfinished(slot: Slot, seen: Unfinished) -> Result<NoStoredKeyBag> {
    if unfinished(slot)? != seen {
        return Err(EEXIST);
    }
    Ok(NoStoredKeyBag { slot })
}

pub(crate) fn mark_refused(slot: Slot) -> Result<()> {
    write_record(slot, STATE_REFUSED, &[], &[0; UUID_LEN], &[], None)
}

/// Commits a new bag named by the UUID read back from it. `key_store_variant`
/// names the key store that made it (see [`decode_key_store`]).
pub(crate) fn write_bag_uuid(
    slot: Slot,
    wrapped: &[u8],
    uuid: &[u8; UUID_LEN],
    secret: &[u8],
    key_store_variant: u32,
) -> Result<()> {
    if wrapped.is_empty() || wrapped.len() > MAX_WRAPPED || secret.len() > MAX_WRAPPED {
        return Err(EINVAL);
    }
    write_record(
        slot,
        UuidProvenance::ReadBackFromBag.state(),
        wrapped,
        uuid,
        secret,
        Some(key_store_variant),
    )
}

/// Commits a bag named by the host-generated UUID it was created with: the
/// 13.5 enclave keeps an identity bag itself and loads it by that UUID.
/// `key_store_variant` names the key store that made it.
pub(crate) fn write_generated_uuid(
    slot: Slot,
    wrapped: &[u8],
    uuid: &[u8; UUID_LEN],
    secret: &[u8],
    key_store_variant: u32,
) -> Result<()> {
    if wrapped.is_empty() || wrapped.len() > MAX_WRAPPED || secret.len() > MAX_WRAPPED {
        return Err(EINVAL);
    }
    write_record(
        slot,
        UuidProvenance::AsGenerated.state(),
        wrapped,
        uuid,
        secret,
        Some(key_store_variant),
    )
}

/// Replaces only the wrapped blob. The enclave ratchets bag material while a bag
/// is active, so this snapshot must be re-taken at the catacomb-save commit or
/// the enclave answers a later restore empty.
pub(crate) fn replace_wrapped(
    slot: Slot,
    fresh: &[u8],
    snapshot_uuid: &[u8; UUID_LEN],
    identity: &SnapshotIdentity,
) -> Result<()> {
    if fresh.is_empty() || fresh.len() > MAX_WRAPPED {
        return Err(EINVAL);
    }
    let held = RECORD_LOCK.lock();
    let stored = match read_locked(&held, slot)? {
        State::Present(stored) => stored,
        State::Absent(_) => return Err(ENOENT),
    };
    if !identity.accepts(stored.uuid(), stored.uuid_provenance(), snapshot_uuid) {
        // Reject a different bag or changed host identity. The generated
        // Sepos13 lookup UUID is not the UUID returned by COPY_KEYBAG_UUID.
        return Err(EPERM);
    }
    write_with_header(
        &held,
        slot,
        &replaced_header(&stored, fresh)?,
        fresh,
        stored.secret(),
    )
}

/// The header for `stored` with its wrapped bag replaced by `fresh`: same
/// state, UUID, secret and key-store field.
fn replaced_header(stored: &StoredKeyBag, fresh: &[u8]) -> Result<[u8; HEADER]> {
    header(
        stored.uuid_provenance().state(),
        fresh,
        stored.uuid(),
        stored.secret(),
        stored.key_store_variant(),
    )
}

/// Records `variant` as the key store of `loaded`, a committed bag written
/// before the field was kept, once a load with that store has proven it: a
/// bag made by the 13.5 store on an M2 Pro/Max then stays on it after a
/// firmware update moves new bags to variant 5.
///
/// Only the two field bytes are written, in place. They are outside the CRC,
/// so the rest of the record stays as it is. This assumes the 512-byte block
/// that holds both is written whole (a sector on a filesystem that writes in
/// place, a transaction on a copy-on-write one): an interrupted write then
/// leaves the old zeros, and the bag loads as before. Were the field torn, it
/// would decode as damaged and the record would be refused. The record is
/// checked just before the write, on the same open file and with
/// [`RECORD_LOCK`] held across both, so no other writer can replace it between
/// them: one that is no longer `loaded` (another bag, UUID or file system), or
/// that already names a store, is left alone, and the outcome says which.
/// An error is only ever a real failure to read or write the record (an
/// intent record reads as `EEXIST`), never one of those outcomes.
pub(crate) fn record_key_store(
    slot: Slot,
    loaded: &StoredKeyBag,
    variant: u32,
) -> Result<RecordOutcome> {
    let field = encode_key_store(Some(variant))?;
    let held = RECORD_LOCK.lock();
    // One open for the check and the write: a file put in its place by path
    // meanwhile (userspace restoring or resetting it) is never written to
    // unchecked.
    let file = match shim::StoreFile::open_rw_existing(slot.path()) {
        Ok(file) => file,
        Err(e) if e == ENOENT => return Ok(RecordOutcome::Absent),
        Err(e) => return Err(e),
    };
    let current = match read_from(&held, &file, slot)? {
        State::Present(current) => current,
        State::Absent(_) => return Ok(RecordOutcome::Absent),
    };
    if current.uuid != loaded.uuid
        || current.wrapped[..] != loaded.wrapped[..]
        || current.on_initramfs != loaded.on_initramfs
    {
        return Ok(RecordOutcome::Changed);
    }
    if current.key_store_variant.is_some() {
        return Ok(RecordOutcome::AlreadyRecorded);
    }
    static_assert!(OFF_KEY_STORE / 512 == (OFF_KEY_STORE + 1) / 512);
    file.write_all(OFF_KEY_STORE as u64, &field)?;
    file.sync()?;
    Ok(RecordOutcome::Recorded)
}

/// What [`record_key_store`] did, when it could read and write the record.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum RecordOutcome {
    /// The field now names the store.
    Recorded,
    /// The record already named a store; it was left alone.
    AlreadyRecorded,
    /// The record no longer holds the loaded bag or its UUID; it was left
    /// alone.
    Changed,
    /// There is no record; nothing was created.
    Absent,
}

fn write_record(
    slot: Slot,
    state: u32,
    wrapped: &[u8],
    uuid: &[u8; UUID_LEN],
    secret: &[u8],
    key_store_variant: Option<u32>,
) -> Result<()> {
    let head = header(state, wrapped, uuid, secret, key_store_variant)?;
    write_with_header(&RECORD_LOCK.lock(), slot, &head, wrapped, secret)
}

/// Rewrites the whole record; `_held` shows the caller holds [`RECORD_LOCK`].
fn write_with_header(
    _held: &RecordGuard,
    slot: Slot,
    head: &[u8; HEADER],
    wrapped: &[u8],
    secret: &[u8],
) -> Result<()> {
    let file = shim::StoreFile::open_trunc(slot.path())?;
    // Body first, then the header that vouches for it: a crash between leaves a
    // bad checksum, which `read` refuses — the safe side.
    if !wrapped.is_empty() {
        file.write_all(HEADER as u64, wrapped)?;
    }
    if !secret.is_empty() {
        file.write_all((HEADER + wrapped.len()) as u64, secret)?;
    }
    file.write_all(0, head)?;
    file.sync()
}

fn header(
    state: u32,
    wrapped: &[u8],
    uuid: &[u8; UUID_LEN],
    secret: &[u8],
    key_store_variant: Option<u32>,
) -> Result<[u8; HEADER]> {
    let crc = crc16_ccitt_false(&checksum_input(state, wrapped, uuid, secret)?);

    let mut head = [0u8; HEADER];
    head[..MAGIC.len()].copy_from_slice(&MAGIC);
    head[OFF_VERSION..OFF_VERSION + 4].copy_from_slice(&VERSION.to_le_bytes());
    head[OFF_STATE..OFF_STATE + 4].copy_from_slice(&state.to_le_bytes());
    head[OFF_LEN..OFF_LEN + 4].copy_from_slice(&(wrapped.len() as u32).to_le_bytes());
    head[OFF_CRC..OFF_CRC + 2].copy_from_slice(&crc.to_le_bytes());
    head[OFF_KEY_STORE..OFF_KEY_STORE + 2].copy_from_slice(&encode_key_store(key_store_variant)?);
    head[OFF_UUID..OFF_UUID + UUID_LEN].copy_from_slice(uuid);
    head[OFF_SECRET_LEN..OFF_SECRET_LEN + 4].copy_from_slice(&(secret.len() as u32).to_le_bytes());
    Ok(head)
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_keybag)]
mod tests {
    use super::*;

    fn intent(unfinished: Unfinished) -> Result<[u8; HEADER]> {
        header(STATE_INTENT, &[], &encode_mark(unfinished), &[], None)
    }

    #[test]
    fn intents_round_trip() -> Result<()> {
        for unfinished in [
            Unfinished::Unmarked,
            Unfinished::Unguarded,
            Unfinished::Guarded(0),
            Unfinished::Guarded(7),
            Unfinished::Guarded(u64::MAX),
            Unfinished::Revision(0),
            Unfinished::Revision(31965),
            Unfinished::Revision(u64::MAX),
        ] {
            assert_eq!(decode_intent(&intent(unfinished)?), Ok(unfinished));
        }
        Ok(())
    }

    #[test]
    fn an_earlier_drivers_intent_is_unmarked() -> Result<()> {
        // What drivers before the mark wrote: a zero UUID.
        let head = header(STATE_INTENT, &[], &[0; UUID_LEN], &[], None)?;
        assert_eq!(decode_intent(&head), Ok(Unfinished::Unmarked));
        Ok(())
    }

    #[test]
    fn damaged_or_foreign_intents_stay_ambiguous() -> Result<()> {
        let good = intent(Unfinished::Guarded(3))?;
        // A flipped mark bit no longer matches the checksum.
        let mut flipped = good;
        flipped[OFF_UUID + 8] ^= 1;
        assert_eq!(decode_intent(&flipped), Err(EINVAL));
        // A UUID that is neither zero nor a mark, with a matching checksum.
        let mut other = [0u8; UUID_LEN];
        other[0] = 1;
        assert_eq!(
            decode_intent(&header(STATE_INTENT, &[], &other, &[], None)?),
            Err(EEXIST)
        );
        // An unguarded mark with a length is not one this driver writes.
        let mut odd = encode_mark(Unfinished::Unguarded);
        odd[8] = 1;
        assert_eq!(
            decode_intent(&header(STATE_INTENT, &[], &odd, &[], None)?),
            Err(EEXIST)
        );
        // Committed and refused records are not intents.
        let committed = header(STATE_COMMITTED, &[1], &[2; UUID_LEN], &[3], None)?;
        assert_eq!(decode_intent(&committed), Err(EEXIST));
        let refused = header(STATE_REFUSED, &[], &[0; UUID_LEN], &[], None)?;
        assert_eq!(decode_intent(&refused), Err(EEXIST));
        // Another format.
        let mut magic = good;
        magic[0] ^= 1;
        assert_eq!(decode_intent(&magic), Err(EINVAL));
        let mut version = good;
        version[OFF_VERSION] = 1;
        assert_eq!(decode_intent(&version), Err(ENOTSYNC));
        Ok(())
    }

    fn field(head: &[u8; HEADER]) -> [u8; 2] {
        [head[OFF_KEY_STORE], head[OFF_KEY_STORE + 1]]
    }

    #[test]
    fn key_store_variants_round_trip() -> Result<()> {
        for variant in [None, Some(2), Some(5), Some(0xff)] {
            let head = header(
                STATE_COMMITTED_BAG_UUID,
                &[1],
                &[2; UUID_LEN],
                &[3],
                variant,
            )?;
            assert_eq!(decode_key_store(field(&head)), Ok(variant));
        }
        // Not representable in the field.
        assert_eq!(encode_key_store(Some(0)), Err(EINVAL));
        assert_eq!(encode_key_store(Some(0x100)), Err(EINVAL));
        Ok(())
    }

    #[test]
    fn an_earlier_drivers_record_has_no_key_store() -> Result<()> {
        // Earlier drivers left the two bytes after the CRC zero.
        let head = header(STATE_COMMITTED, &[1], &[2; UUID_LEN], &[3], None)?;
        assert_eq!(field(&head), [0, 0]);
        assert_eq!(decode_key_store(field(&head)), Ok(None));
        Ok(())
    }

    #[test]
    fn the_key_store_field_leaves_the_crc_unchanged() -> Result<()> {
        // Earlier drivers check this CRC and skip the field, so they still
        // read a record that carries it.
        let without = header(STATE_COMMITTED, &[1], &[2; UUID_LEN], &[3], None)?;
        let with = header(STATE_COMMITTED, &[1], &[2; UUID_LEN], &[3], Some(5))?;
        assert_eq!(without[OFF_CRC..OFF_CRC + 2], with[OFF_CRC..OFF_CRC + 2]);
        let mut only_field = without;
        only_field[OFF_KEY_STORE..OFF_KEY_STORE + 2].copy_from_slice(&field(&with));
        assert_eq!(only_field, with);
        Ok(())
    }

    fn stored(key_store_variant: Option<u32>) -> Result<StoredKeyBag> {
        let mut wrapped = KVec::new();
        wrapped.extend_from_slice(&[1, 2, 3], GFP_KERNEL)?;
        let mut secret = KVec::new();
        secret.extend_from_slice(&[4, 5], GFP_KERNEL)?;
        Ok(StoredKeyBag {
            wrapped,
            uuid: [6; UUID_LEN],
            secret: crate::Secret(secret),
            provenance: UuidProvenance::ReadBackFromBag,
            key_store_variant,
            on_initramfs: false,
        })
    }

    #[test]
    fn probe_reads_the_record_as_it_stands() -> Result<()> {
        use crate::profile::RecordAtProbe;
        let seen = |read: Result<State>| record_at_probe(&read);
        assert_eq!(
            seen(Ok(State::Present(stored(Some(2))?))),
            RecordAtProbe::Recorded(2)
        );
        assert_eq!(
            seen(Ok(State::Present(stored(None)?))),
            RecordAtProbe::Unrecorded
        );
        assert_eq!(
            seen(Ok(State::Absent(NoStoredKeyBag::for_test()))),
            RecordAtProbe::Absent
        );
        // An error is never read as no record.
        for e in [EIO, EINVAL, ENOTSYNC, EEXIST] {
            assert_eq!(seen(Err(e)), RecordAtProbe::Unreadable);
        }
        Ok(())
    }

    #[test]
    fn replacing_the_wrapped_bag_keeps_the_key_store() -> Result<()> {
        let fresh = [7, 8, 9, 10];
        for variant in [None, Some(2), Some(5)] {
            let old = stored(variant)?;
            let head = replaced_header(&old, &fresh)?;
            assert_eq!(decode_key_store(field(&head)), Ok(variant));
            // The rest is the record of the fresh bag under the same name.
            let expected = header(
                STATE_COMMITTED_BAG_UUID,
                &fresh,
                &[6; UUID_LEN],
                &[4, 5],
                variant,
            )?;
            assert_eq!(head, expected);
        }
        Ok(())
    }

    #[test]
    fn a_damaged_key_store_field_is_refused() {
        // A flipped bit in either byte breaks the complement.
        assert_eq!(decode_key_store([5, !5 ^ 1]), Err(EINVAL));
        assert_eq!(decode_key_store([4, !5]), Err(EINVAL));
        // Half of the field cleared is neither recorded nor unrecorded.
        assert_eq!(decode_key_store([5, 0]), Err(EINVAL));
        assert_eq!(decode_key_store([0, 0xff]), Err(EINVAL));
    }
}
