// SPDX-License-Identifier: GPL-2.0-only OR MIT
//! `/dev/sep-attest-probe`: strictly read-only SEP hardware attestation probe.
//!
//! Exposes a root-only (`0o600`, `CAP_SYS_ADMIN`) character device for read-only
//! SEP hardware attestation and cross-generation probing:
//!
//! - `INFO_CMD`: reports SKS/pnon readiness, discovered `pnon` layout word, and
//!   whether an existing cached machine ref-key is loaded.
//! - `PNON_CMD`: hard-allowlists ONLY read-only boot-policy queries on `EP 0x15`:
//!   `0x3e` (`get_current_os_type`), `0x36` (`get_booted_local_policy`), and
//!   `0x26` (`get_oic`). Every other opcode is refused with `-EPERM`.
//! - `SKS_CMD`: hard-allowlists ONLY read-only SKS (`EP 0x12`, op `0x22`)
//!   attestation / public-key / negative-oracle operations:
//!   `ogss`, `oskgp`, `oskc2`, `oska`, `osks` (negative signing-oracle check),
//!   `osc`, `oa`, and `osa`.
//!
//! Safety guarantees:
//! - The kernel constructs the canonical DER `SET OF SEQUENCE` itself from
//!   validated integer enums, so `osko` (bump/commit/obliterate) and all
//!   key-creation / keybag-mutation ops are structurally impossible to emit.
//! - Zero writes to xART, keybags, or persistent SEP storage. Ref-key
//!   attestation ops (`oska`, `oa`, `osa`) only use an already-cached
//!   `machine_refkey` and never create one.

use super::*;
use crate::der::{encode_refkey_set, RefKeyValue as RV};
use crate::pnon::{Outcome as PnonOutcome, HEADER_LEN as PNON_HEADER_LEN, REQUEST_SIGNATURE};
use crate::pnon_dev::Kind as PnonKind;
use crate::refkey::REFKEY_ENVELOPE_VERSION;
use kernel::ffi::{c_int, c_long, c_uint, c_ulong, c_void};
use kernel::prelude::*;
use kernel::sync::atomic::Relaxed;
use kernel::uaccess::{UserPtr, UserSlice};

pub(crate) const DEVICE_NAME: &CStr = c"sep-attest-probe";
const DEVICE_MODE: u16 = 0o600;

/// `_IOR('A', 0, 32)`: probe readiness & endpoint metadata.
pub(crate) const INFO_CMD: u32 = 0x8020_4100;
const INFO_ARG_LEN: usize = 32;

/// `_IOWR('A', 1, 32)`: read-only `pnon` (`EP 0x15`) query (`0x3e`/`0x36`/`0x26`).
pub(crate) const PNON_CMD: u32 = 0xC020_4101;
const PNON_ARG_LEN: usize = 32;

/// `_IOWR('A', 2, 72)`: strictly allowlisted read-only `sks` (`EP 0x12`, op `0x22`) query.
pub(crate) const SKS_CMD: u32 = 0xC048_4102;
const SKS_ARG_LEN: usize = 72;

const ABI_VERSION: u32 = 1;

// Strictly allowlisted read-only `pnon` (EP 0x15) opcodes.
const PNON_OP_GET_OIC: u32 = 0x26;
const PNON_OP_GET_BOOTED_LOCAL_POLICY: u32 = 0x36;
const PNON_OP_GET_CURRENT_OS_TYPE: u32 = 0x3e;

// SKS ioctl flags.
const SKS_FLAG_HAS_SPKA: u32 = 1 << 0;
const SKS_FLAG_SKNI_TRUE: u32 = 1 << 1;
const SKS_FLAG_SKNI_FALSE: u32 = 1 << 2;
const SKS_FLAG_USE_MACHINE_REFKEY: u32 = 1 << 3;
const SKS_FLAGS_MASK: u32 =
    SKS_FLAG_HAS_SPKA | SKS_FLAG_SKNI_TRUE | SKS_FLAG_SKNI_FALSE | SKS_FLAG_USE_MACHINE_REFKEY;

const MAX_SALT_LEN: usize = 64;
const MAX_DATA_LEN: usize = 4096;
const MAX_SKS_REPLY_CAP: usize = 0x4000;
const OSKS_DIGEST_LEN: usize = 32;

/// Strictly allowlisted read-only SKS (`EP 0x12`, op `0x22`) operations.
/// Mutating operations (`osko`, `oc`, `ow`, `ouw`, etc.) have no representation.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
pub(crate) enum AllowedSksOp {
    Ogss = 1,
    Oskgp = 2,
    Oskc2 = 3,
    Oska = 4,
    Osks = 5,
    Osc = 6,
    Oa = 7,
    Osa = 8,
}

impl AllowedSksOp {
    pub(crate) const fn from_raw(raw: u32) -> Option<Self> {
        match raw {
            1 => Some(Self::Ogss),
            2 => Some(Self::Oskgp),
            3 => Some(Self::Oskc2),
            4 => Some(Self::Oska),
            5 => Some(Self::Osks),
            6 => Some(Self::Osc),
            7 => Some(Self::Oa),
            8 => Some(Self::Osa),
            _ => None,
        }
    }

    pub(crate) const fn der_name(self) -> &'static [u8] {
        match self {
            Self::Ogss => b"ogss",
            Self::Oskgp => b"oskgp",
            Self::Oskc2 => b"oskc2",
            Self::Oska => b"oska",
            Self::Osks => b"osks",
            Self::Osc => b"osc",
            Self::Oa => b"oa",
            Self::Osa => b"osa",
        }
    }

    pub(crate) const fn uses_skt_skg(self) -> bool {
        matches!(self, Self::Oskgp | Self::Oskc2 | Self::Oska | Self::Osks)
    }

    pub(crate) const fn requires_refkey(self) -> bool {
        matches!(self, Self::Oska | Self::Oa | Self::Osa)
    }
}

pub(crate) const fn pnon_op_allowed(op: u32) -> bool {
    matches!(
        op,
        PNON_OP_GET_OIC | PNON_OP_GET_BOOTED_LOCAL_POLICY | PNON_OP_GET_CURRENT_OS_TYPE
    )
}

/// Allowed system key type (`skt`) wire values for read-only probing:
/// `1 = sik`, `2 = uik`, `6 = oik`, `9 = dak`, `10 = sdak`.
pub(crate) const fn skt_allowed(skt: u32) -> bool {
    matches!(skt, 1 | 2 | 6 | 9 | 10)
}

/// Allowed system key generation (`skg`) wire values:
/// `1 = none`, `2 = committed`, `3 = proposed`.
pub(crate) const fn skg_allowed(skg: u32) -> bool {
    matches!(skg, 1 | 2 | 3)
}

fn le32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]])
}

fn le64(b: &[u8], at: usize) -> u64 {
    let mut w = [0u8; 8];
    w.copy_from_slice(&b[at..at + 8]);
    u64::from_le_bytes(w)
}

fn put_le32(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}

fn put_le_i32(b: &mut [u8], at: usize, v: i32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}

/// Builds the canonical key-sorted DER `SET OF SEQUENCE` for an allowlisted
/// read-only SKS attestation operation.
pub(crate) fn build_sks_der(
    op: AllowedSksOp,
    flags: u32,
    skt: u32,
    skg: u32,
    spka: u32,
    salt: &[u8],
    data: &[u8],
    rk_blob: Option<&[u8]>,
) -> Result<KVec<u8>> {
    if (flags & !SKS_FLAGS_MASK) != 0 {
        return Err(EINVAL);
    }
    if (flags & SKS_FLAG_SKNI_TRUE) != 0 && (flags & SKS_FLAG_SKNI_FALSE) != 0 {
        return Err(EINVAL);
    }
    if salt.len() > MAX_SALT_LEN || data.len() > MAX_DATA_LEN {
        return Err(EINVAL);
    }

    if op.uses_skt_skg() {
        if !skt_allowed(skt) || !skg_allowed(skg) {
            return Err(EINVAL);
        }
    } else if skt != 0 || skg != 0 {
        return Err(EINVAL);
    }

    if op == AllowedSksOp::Osks && data.len() != OSKS_DIGEST_LEN {
        return Err(EINVAL);
    }
    if op == AllowedSksOp::Oskgp && (!salt.is_empty() || !data.is_empty()) {
        return Err(EINVAL);
    }
    if op.requires_refkey() && rk_blob.is_none() {
        return Err(ENOENT);
    }
    if !op.requires_refkey() && rk_blob.is_some() {
        return Err(EINVAL);
    }

    // For `oa`, wrap the attested refkey inside `d = { "rk": <rk_blob> }`
    // when the caller did not supply an explicit `d`.
    let oa_data_der = if op == AllowedSksOp::Oa && data.is_empty() {
        let rk = rk_blob.ok_or(ENOENT)?;
        Some(encode_refkey_set(&[(b"rk", RV::Der(rk))])?)
    } else {
        None
    };

    let mut items: KVec<(&[u8], RV<'_>)> = KVec::new();
    items.push((b"o", RV::Utf8(op.der_name())), GFP_KERNEL)?;

    if op.uses_skt_skg() {
        items.push((b"skt", RV::Integer(skt)), GFP_KERNEL)?;
        items.push((b"skg", RV::Integer(skg)), GFP_KERNEL)?;
    }
    if !salt.is_empty() {
        items.push((b"salt", RV::Octets(salt)), GFP_KERNEL)?;
    }
    if (flags & SKS_FLAG_HAS_SPKA) != 0 {
        items.push((b"spka", RV::Integer(spka)), GFP_KERNEL)?;
    }
    if (flags & SKS_FLAG_SKNI_TRUE) != 0 {
        items.push((b"skni", RV::Bool(true)), GFP_KERNEL)?;
    } else if (flags & SKS_FLAG_SKNI_FALSE) != 0 {
        items.push((b"skni", RV::Bool(false)), GFP_KERNEL)?;
    }
    if let Some(rk) = rk_blob {
        items.push((b"rk", RV::Der(rk)), GFP_KERNEL)?;
    }
    if let Some(ref d_der) = oa_data_der {
        items.push((b"d", RV::Der(d_der)), GFP_KERNEL)?;
    } else if !data.is_empty() {
        items.push((b"d", RV::Octets(data)), GFP_KERNEL)?;
    }

    encode_refkey_set(&items)
}

pub(crate) const fn system_envelope_version(key_store: profile::KeyStore) -> u32 {
    match key_store {
        profile::KeyStore::Sepos13 { .. } => 3,
        profile::KeyStore::Variant5 => REFKEY_ENVELOPE_VERSION,
    }
}

impl SepData {
    fn sks_req_attest_probe_system(&self, der_set: &[u8]) -> Result<SksRequest> {
        let mut body = image::Body::new();
        body.put_u32(0)?;
        body.put_u64(crate::sks::SKS_CLIENT_ID)?;
        body.put_i32(-1)?;
        body.put_u32(system_envelope_version(self.profile.key_store))?;
        body.put_blob(der_set)?;
        let img = image::build_request(image::Version::V1, self.sks_timestamp_us(), &body)?;
        let len = self.sks_image_len(&img)?;
        let msg =
            crate::sks::encode_sks_perform_operation(self.sks_next_seq(), len).ok_or(EINVAL)?;
        Ok(SksRequest {
            name: crate::sks::SKS_PERFORM_OP_NAME,
            msg,
            img,
        })
    }

    fn attest_probe_info_ioctl(&self, arg: usize) -> Result<()> {
        let mut out = [0u8; INFO_ARG_LEN];
        let ks_kind = match self.profile.key_store {
            profile::KeyStore::Variant5 => 1u32,
            profile::KeyStore::Sepos13 { .. } => 2u32,
        };
        let has_rk = u32::from(self.machine_refkey.lock().is_some());
        put_le32(&mut out, 0, ABI_VERSION);
        put_le32(&mut out, 4, u32::from(self.sks_ready()));
        put_le32(&mut out, 8, u32::from(self.ool_registered(&self.ool_pnon)));
        put_le32(&mut out, 12, self.pnon_layout.load(Relaxed));
        put_le32(&mut out, 16, self.pnon_receive_len() as u32);
        put_le32(&mut out, 20, ks_kind);
        put_le32(&mut out, 24, has_rk);
        put_le32(&mut out, 28, 0);
        UserSlice::new(UserPtr::from_addr(arg), INFO_ARG_LEN)
            .writer()
            .write_slice(&out)
    }

    fn attest_probe_pnon_ioctl(&self, arg: usize) -> Result<()> {
        let mut a = [0u8; PNON_ARG_LEN];
        UserSlice::new(UserPtr::from_addr(arg), PNON_ARG_LEN)
            .reader()
            .read_slice(&mut a)?;
        let op = le32(&a, 0);
        if !pnon_op_allowed(op) {
            return Err(EPERM);
        }
        let reply_cap = le32(&a, 4) as usize;
        let reply_at = le64(&a, 8) as usize;
        let receive = self.pnon_receive_len();
        if receive == 0 {
            return Err(ENODEV);
        }
        if reply_cap < receive {
            return Err(ENOBUFS);
        }

        let mut req = [0u8; PNON_HEADER_LEN];
        req[0..4].copy_from_slice(&REQUEST_SIGNATURE.to_le_bytes());
        req[4..8].copy_from_slice(&op.to_le_bytes());

        let (outcome, reply) = self.pnon_call(&req, true)?;
        let (kind, word, copy_len) = match outcome {
            PnonOutcome::Reply { result } => (PnonKind::Reply, result, reply.len()),
            PnonOutcome::Refused(s) => (PnonKind::Refused, s, 0),
            PnonOutcome::NoReply => (PnonKind::NoReply, 0, 0),
            _ => (PnonKind::Malformed, 0, 0),
        };
        if copy_len > reply_cap {
            return Err(ENOBUFS);
        }
        if copy_len > 0 {
            UserSlice::new(UserPtr::from_addr(reply_at), copy_len)
                .writer()
                .write_slice(&reply[..copy_len])?;
        }

        let mut out = [0u8; 16];
        put_le32(&mut out, 0, kind as u32);
        put_le32(&mut out, 4, word);
        put_le32(&mut out, 8, copy_len as u32);
        put_le32(&mut out, 12, 0);
        UserSlice::new(UserPtr::from_addr(arg + 16), 16)
            .writer()
            .write_slice(&out)
    }

    fn attest_probe_sks_ioctl(&self, arg: usize) -> Result<()> {
        if !self.sks_ready() {
            return Err(ENODEV);
        }
        let mut a = [0u8; SKS_ARG_LEN];
        UserSlice::new(UserPtr::from_addr(arg), SKS_ARG_LEN)
            .reader()
            .read_slice(&mut a)?;

        let op = AllowedSksOp::from_raw(le32(&a, 0)).ok_or(EPERM)?;
        let flags = le32(&a, 4);
        let skt = le32(&a, 8);
        let skg = le32(&a, 12);
        let spka = le32(&a, 16);
        let salt_len = le32(&a, 20) as usize;
        let salt_at = le64(&a, 24) as usize;
        let data_len = le32(&a, 32) as usize;
        let reply_cap = le32(&a, 36) as usize;
        let data_at = le64(&a, 40) as usize;
        let reply_at = le64(&a, 48) as usize;

        if salt_len > MAX_SALT_LEN || data_len > MAX_DATA_LEN || reply_cap > MAX_SKS_REPLY_CAP {
            return Err(EINVAL);
        }
        if op.requires_refkey() && (flags & SKS_FLAG_USE_MACHINE_REFKEY) == 0 {
            return Err(EINVAL);
        }
        if !op.requires_refkey() && (flags & SKS_FLAG_USE_MACHINE_REFKEY) != 0 {
            return Err(EINVAL);
        }

        let mut salt = KVec::from_elem(0u8, salt_len, GFP_KERNEL)?;
        if salt_len > 0 {
            UserSlice::new(UserPtr::from_addr(salt_at), salt_len)
                .reader()
                .read_slice(&mut salt)?;
        }
        let mut data = KVec::from_elem(0u8, data_len, GFP_KERNEL)?;
        if data_len > 0 {
            UserSlice::new(UserPtr::from_addr(data_at), data_len)
                .reader()
                .read_slice(&mut data)?;
        }

        // Read-only fetch of existing cached machine ref-key (never creates one).
        let rk_blob = if (flags & SKS_FLAG_USE_MACHINE_REFKEY) != 0 {
            let guard = self.machine_refkey.lock();
            let mk = guard.as_ref().ok_or(ENOENT)?;
            let mut copy: KVec<u8> = KVec::new();
            copy.extend_from_slice(&mk.blob, GFP_KERNEL)?;
            Some(copy)
        } else {
            None
        };

        let der_set = build_sks_der(
            op,
            flags,
            skt,
            skg,
            spka,
            &salt,
            &data,
            rk_blob.as_deref(),
        )?;

        let outcome = if op.requires_refkey() {
            // Load already-present identity keybag read-only, run the single
            // read-only op, and unload it immediately.
            let _bag = self.key_bag_lock.lock();
            let keybag::State::Present(stored) = keybag::read(keybag::Slot::Identity)? else {
                return Err(ENOENT);
            };
            let (handle, _uuid) = self.sks_recover(&stored).ok_or(EIO)?;
            let unlocked = if self.profile.key_store == profile::KeyStore::Variant5 {
                if let Some(healthy) = self.sks_health_check(c"attest-probe unlock") {
                    let _ = self.sks_send(self.sks_req_change_lock_state(
                        handle,
                        LockState::Unlocked,
                        stored.secret(),
                        healthy,
                    ));
                }
                true
            } else {
                self.sks_prepare_identity_refkey(handle, stored.secret())
            };
            if !unlocked {
                let _ = self.sks_send(self.sks_req_unload_keybag(handle));
                return Err(EIO);
            }
            let out = self.sks_send(self.sks_req_refkey(handle.value(), &der_set));
            let _ = self.sks_send(self.sks_req_unload_keybag(handle));
            out
        } else {
            self.sks_send(self.sks_req_attest_probe_system(&der_set))
        };

        let out = outcome.ok_or(EIO)?;
        let mbox_status = out.reply.status as i32;
        let mut op_status: i32 = -1;
        let mut raw_body_len: u32 = 0;
        let mut payload: &[u8] = &[];

        if let Some(body) = self.sks_report_response(crate::sks::SKS_PERFORM_OP_NAME, &out) {
            raw_body_len = body.len() as u32;
            let mut cf = proto::FieldCursor::new(body);
            if let Some(st) = cf.i32() {
                op_status = st;
                payload = cf.blob().unwrap_or_else(|| &body[4..]);
            } else {
                payload = body;
            }
        }

        if payload.len() > reply_cap {
            return Err(ENOBUFS);
        }
        if !payload.is_empty() {
            UserSlice::new(UserPtr::from_addr(reply_at), payload.len())
                .writer()
                .write_slice(payload)?;
        }

        let mut res = [0u8; 16];
        put_le_i32(&mut res, 0, mbox_status);
        put_le_i32(&mut res, 4, op_status);
        put_le32(&mut res, 8, payload.len() as u32);
        put_le32(&mut res, 12, raw_body_len);
        UserSlice::new(UserPtr::from_addr(arg + 56), 16)
            .writer()
            .write_slice(&res)
    }

    fn attest_probe_ioctl(&self, cmd: u32, arg: usize) -> Result<()> {
        if !crate::shim::capable_admin() {
            return Err(EPERM);
        }
        match cmd {
            INFO_CMD => self.attest_probe_info_ioctl(arg),
            PNON_CMD => self.attest_probe_pnon_ioctl(arg),
            SKS_CMD => self.attest_probe_sks_ioctl(arg),
            _ => Err(ENOTTY),
        }
    }

    pub(crate) fn register_attest_probe(&self) -> Result<()> {
        let ctx = core::ptr::from_ref(self).cast_mut().cast::<c_void>();
        // SAFETY: as `register_pnon`: `remove()` calls `attest_probe_unbind()`
        // before the `Arc` keeping `ctx` alive is dropped, and the shim
        // serialises open, release and ioctls under its device lock.
        let dev = unsafe {
            crate::shim::BioChardev::register(
                DEVICE_NAME,
                DEVICE_MODE,
                ctx,
                attest_probe_open_trampoline,
                attest_probe_release_trampoline,
                attest_probe_ioctl_trampoline,
                attest_probe_ready_trampoline,
            )
        }?;
        *self.attest_probe_dev.lock() = Some(dev);
        Ok(())
    }

    pub(crate) fn attest_probe_unbind(&self) {
        let dev = self.attest_probe_dev.lock().take();
        drop(dev);
    }
}

/// # Safety
/// `ctx` is the `SepData` pointer given to `register_attest_probe`.
unsafe extern "C" fn attest_probe_open_trampoline(ctx: *mut c_void) -> c_int {
    // SAFETY: per the contract above.
    let this = unsafe { &*ctx.cast::<SepData>() };
    if this.shutting_down.load(Relaxed) {
        return ENODEV.to_errno();
    }
    if !crate::shim::capable_admin() {
        return EPERM.to_errno();
    }
    if this.attest_probe_open.xchg(true, Relaxed) {
        return EBUSY.to_errno();
    }
    0
}

/// # Safety
/// As for `attest_probe_open_trampoline`.
unsafe extern "C" fn attest_probe_release_trampoline(ctx: *mut c_void) {
    // SAFETY: per the contract above.
    let this = unsafe { &*ctx.cast::<SepData>() };
    this.attest_probe_open.store(false, Relaxed);
}

/// # Safety
/// As for `attest_probe_open_trampoline`.
unsafe extern "C" fn attest_probe_ioctl_trampoline(
    ctx: *mut c_void,
    cmd: c_uint,
    arg: c_ulong,
) -> c_long {
    // SAFETY: per the contract above.
    let this = unsafe { &*ctx.cast::<SepData>() };
    match this.attest_probe_ioctl(cmd, arg as usize) {
        Ok(()) => 0,
        Err(e) => e.to_errno() as c_long,
    }
}

/// # Safety
/// As for `attest_probe_open_trampoline`.
unsafe extern "C" fn attest_probe_ready_trampoline(_ctx: *mut c_void) -> c_int {
    0
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_attest_probe)]
mod tests {
    use super::*;

    #[test]
    fn pnon_allowlist_is_strictly_read_only() {
        assert!(pnon_op_allowed(0x26));
        assert!(pnon_op_allowed(0x36));
        assert!(pnon_op_allowed(0x3e));
        // Mutating and non-probe ops must be refused.
        for op in [0x02u32, 0x03, 0x04, 0x0e, 0x13, 0x4e, 0x50, 0x52, 0xff] {
            assert!(!pnon_op_allowed(op));
        }
    }

    #[test]
    fn sks_allowlist_and_canonical_der_vectors() {
        assert_eq!(AllowedSksOp::from_raw(0), None);
        assert_eq!(AllowedSksOp::from_raw(9), None);
        // Step 1: ogss -> exact 13-byte canonical DER
        let ogss = build_sks_der(AllowedSksOp::Ogss, 0, 0, 0, 0, &[], &[], None).unwrap();
        assert_eq!(
            ogss.as_slice(),
            &[0x31, 0x0b, 0x30, 0x09, 0x0c, 0x01, 0x6f, 0x0c, 0x04, b'o', b'g', b's', b's']
        );
        // Step 2: oskgp(skt=2, skg=2) -> exact 34-byte canonical DER
        let oskgp = build_sks_der(AllowedSksOp::Oskgp, 0, 2, 2, 0, &[], &[], None).unwrap();
        assert_eq!(oskgp.len(), 34);
        // Step 3: oskc2(skt=2, skg=2, salt=32B) -> exact 76-byte canonical DER
        let nonce = [0x42u8; 32];
        let oskc2 = build_sks_der(AllowedSksOp::Oskc2, 0, 2, 2, 0, &nonce, &[], None).unwrap();
        assert_eq!(oskc2.len(), 76);
        // Step 4: osks requires exactly 32-byte digest
        assert!(build_sks_der(AllowedSksOp::Osks, 0, 2, 2, 0, &[], &[0x55; 16], None).is_err());
        let osks = build_sks_der(AllowedSksOp::Osks, 0, 2, 2, 0, &[], &[0x55; 32], None).unwrap();
        assert_eq!(osks.len(), 72);
        // Invalid skt/skg rejected
        assert!(build_sks_der(AllowedSksOp::Oskc2, 0, 99, 2, 0, &nonce, &[], None).is_err());
        assert!(build_sks_der(AllowedSksOp::Oskc2, 0, 2, 0, 0, &nonce, &[], None).is_err());
        // System-key op envelope versions per key-store generation
        assert_eq!(system_envelope_version(profile::KeyStore::Variant5), 2);
        assert_eq!(
            system_envelope_version(profile::KeyStore::Sepos13 {
                cpx_encryption_mode: 2,
            }),
            3
        );
    }
}
