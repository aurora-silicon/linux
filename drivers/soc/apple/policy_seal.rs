// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
//! Native SEP measured-boot policy sealing and fail-closed unseal.
//!
//! Seals short secrets (16..=64 bytes, such as LUKS2 keyslot material) inside
//! an authenticated `AURSEPP1` envelope ECIES-encrypted to the Mac's SEP
//! machine reference key (`oecd`). On unseal, the kernel requires a locked
//! Aura SEP CSR handoff, decrypts the envelope inside the SEP silicon (which
//! works read-only in initrd `keystore_only=1|2` with zero xART writes), and
//! releases the secret only when every sealed condition holds:
//!
//! - Aura SEP handoff is active and its CSR is locked;
//! - optional enforcing verified-boot chain (`/chosen/aurora,boot-security`);
//! - optional OS install UUID (`BANK_OS_UUID` -> `EXDEV` on mismatch);
//! - canonical SHA-384 policy digest over all selected banks (`AURMBL01`
//!   event types `1..=9`, `CSR_FINAL`, `pnon` LocalPolicy nonce digest,
//!   `OS_UUID`) matches in constant time (`EKEYREJECTED` on mismatch);
//! - optional PIN authentication tag matches in constant time (`ENOANO` if
//!   omitted, `EACCES` if wrong).
//!
//! No `TPM2_Quote`, `TPM2_Certify`, or emulated TPM interface exists here.

use crate::{handoff, image, shim, Secret, SepData};
use kernel::{
    ffi::{c_int, c_void},
    prelude::*,
    sync::atomic::{Acquire, Atomic, Relaxed, Release},
};

pub(crate) const POLICY_ABI_VERSION: u32 = 1;

pub(crate) const BANK_CSR_FINAL: u32 = 1 << 0;
pub(crate) const BANK_LOCAL_POLICY: u32 = 1 << 10;
pub(crate) const BANK_OS_UUID: u32 = 1 << 11;
pub(crate) const BANK_ALL: u32 = (1 << 12) - 1;

pub(crate) const FLAG_REQUIRE_ENFORCING: u32 = 1 << 0;
pub(crate) const FLAG_EXPLICIT_DIGEST: u32 = 1 << 1;
pub(crate) const FLAG_PIN_AUTH: u32 = 1 << 2;
pub(crate) const FLAG_GEN_RANDOM: u32 = 1 << 3;

const SEAL_FLAGS_MASK: u32 =
    FLAG_REQUIRE_ENFORCING | FLAG_EXPLICIT_DIGEST | FLAG_PIN_AUTH | FLAG_GEN_RANDOM;
const UNSEAL_FLAGS_MASK: u32 = FLAG_PIN_AUTH;
const PERSISTED_FLAGS_MASK: u32 = FLAG_REQUIRE_ENFORCING | FLAG_PIN_AUTH;

pub(crate) const SECRET_MIN: usize = 16;
pub(crate) const SECRET_MAX: usize = 64;
pub(crate) const DIGEST_LEN: usize = 48;
pub(crate) const PIN_AUTH_LEN: usize = 32;
pub(crate) const PIN_SALT_LEN: usize = 16;
pub(crate) const BLOB_MAX: usize = 384;

pub(crate) const POLICY_INFO_SIZE: usize = 144;
pub(crate) const POLICY_SEAL_SIZE: usize = 544;
pub(crate) const POLICY_UNSEAL_SIZE: usize = 552;

const PAYLOAD_MAGIC: &[u8; 8] = b"AURSEPP1";
const PAYLOAD_VERSION: u32 = 1;
const PAYLOAD_HEADER_LEN: usize = 136;

const POLICY_DIGEST_DOMAIN: &[u8] = b"AURORA-SEP-POLICY-V1\0";
const PIN_TAG_DOMAIN: &[u8] = b"AURORA-SEP-PIN-V1\0";

/// One-way per-boot latch disabling `ATTEST_POLICY_UNSEAL_CMD`.
///
/// Once engaged (typically by initramfs immediately after early-boot root
/// unlock or before any emergency shell / failing exit), no caller can unseal
/// policy envelopes again until the kernel restarts. There is intentionally no
/// unlock or reset method.
pub(crate) struct UnsealLatch {
    locked: Atomic<bool>,
}

impl UnsealLatch {
    pub(crate) const fn new() -> Self {
        Self {
            locked: Atomic::new(false),
        }
    }

    pub(crate) fn lock(&self) {
        self.locked.store(true, Release);
    }

    pub(crate) fn is_locked(&self) -> bool {
        self.locked.load(Acquire)
    }

    pub(crate) fn check_allowed(&self) -> Result<()> {
        if self.is_locked() {
            return Err(EKEYREVOKED);
        }
        Ok(())
    }
}

static POLICY_UNSEAL_LATCH: UnsealLatch = UnsealLatch::new();

fn gated_unseal<T>(latch: &UnsealLatch, f: impl FnOnce() -> Result<T>) -> Result<T> {
    latch.check_allowed()?;
    f()
}

extern "C" {
    fn sep_boot_security_enforcing() -> bool;
    fn sep_hmac_sha256(
        key: *const c_void,
        keylen: usize,
        data: *const c_void,
        datalen: usize,
        out: *mut u8,
    ) -> c_int;
}

pub(crate) fn boot_security_enforcing() -> bool {
    // SAFETY: reads immutable boot-time DT nodes via OF helpers.
    unsafe { sep_boot_security_enforcing() }
}

fn hmac_sha256(key: &[u8], data: &[u8]) -> Result<[u8; 32]> {
    let mut out = [0u8; 32];
    // SAFETY: key and data are readable for their lengths; out is 32 bytes.
    let rc = unsafe {
        sep_hmac_sha256(
            key.as_ptr().cast(),
            key.len(),
            data.as_ptr().cast(),
            data.len(),
            out.as_mut_ptr(),
        )
    };
    if rc != 0 {
        image::wipe(&mut out);
        return Err(Error::from_errno(rc));
    }
    Ok(out)
}

fn ct_eq(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut diff = 0u8;
    for (&x, &y) in a.iter().zip(b.iter()) {
        diff |= x ^ y;
    }
    // SAFETY: volatile read of a stack local prevents short-circuiting.
    unsafe { core::ptr::read_volatile(&diff) == 0 }
}

fn read_u32_le(bytes: &[u8], off: usize) -> Result<u32> {
    let slice = bytes.get(off..off + 4).ok_or(EINVAL)?;
    Ok(u32::from_le_bytes(slice.try_into().map_err(|_| EINVAL)?))
}

fn pin_tag(
    salt: &[u8; PIN_SALT_LEN],
    pin_auth: &[u8; PIN_AUTH_LEN],
    bank_mask: u32,
    policy_flags: u32,
    policy_digest: &[u8; DIGEST_LEN],
) -> Result<[u8; 32]> {
    let mut msg = [0u8; 18 + PIN_AUTH_LEN + 4 + 4 + DIGEST_LEN];
    msg[..18].copy_from_slice(PIN_TAG_DOMAIN);
    msg[18..50].copy_from_slice(pin_auth);
    msg[50..54].copy_from_slice(&bank_mask.to_le_bytes());
    msg[54..58].copy_from_slice(&policy_flags.to_le_bytes());
    msg[58..106].copy_from_slice(policy_digest);
    let res = hmac_sha256(salt, &msg);
    image::wipe(&mut msg);
    res
}

/// Bitmask of policy banks currently populated in the kernel's boot state.
pub(crate) fn available_banks(
    handoff_locked: bool,
    mbl: Option<&[u8]>,
    has_pnon: bool,
    has_os_uuid: bool,
) -> u32 {
    let mut mask = 0u32;
    if handoff_locked {
        mask |= BANK_CSR_FINAL;
        if let Some(log) = mbl {
            if log.len() >= handoff::HEADER && (log.len() - handoff::HEADER) % handoff::ENTRY == 0 {
                for entry in log[handoff::HEADER..].chunks_exact(handoff::ENTRY) {
                    let ty = u32::from_le_bytes([entry[4], entry[5], entry[6], entry[7]]);
                    if (1..=9).contains(&ty) {
                        mask |= 1u32 << ty;
                    }
                }
            }
        }
    }
    if has_pnon {
        mask |= BANK_LOCAL_POLICY;
    }
    if has_os_uuid {
        mask |= BANK_OS_UUID;
    }
    mask
}

// Explicit digests predict new values for existing banks. They must satisfy
// the same availability requirement as a digest computed from the live log.
fn check_predicted_banks(bank_mask: u32, mbl: &[u8], has_pnon: bool, has_os_uuid: bool) -> Result {
    let available = available_banks(true, Some(mbl), has_pnon, has_os_uuid);
    if bank_mask == 0 || bank_mask & !available != 0 {
        return Err(EINVAL);
    }
    Ok(())
}

/// Computes the canonical 48-byte SHA-384 policy digest for `bank_mask`.
///
/// Format hashed with SHA-384:
/// `"AURORA-SEP-POLICY-V1\0" || bank_mask_le32 ||`
/// for each set bit `b` in `0..12`:
///   - `b == 0` (`CSR_FINAL`): `0_le32 || 48_le32 || csr_digest[48]`
///   - `1..=9` (`AURMBL01` event type `b`): `b_le32 || count_le32 || event_sha384[0..count]`
///   - `b == 10` (`LOCAL_POLICY`): `10_le32 || 48_le32 || pnon_digest[48]`
///   - `b == 11` (`OS_UUID`): `11_le32 || 16_le32 || os_uuid[16]`
pub(crate) fn compute_policy_digest(
    bank_mask: u32,
    csr_digest: &[u8; DIGEST_LEN],
    mbl: &[u8],
    pnon_digest: Option<&[u8; DIGEST_LEN]>,
    os_uuid: Option<&[u8; 16]>,
) -> Result<[u8; DIGEST_LEN]> {
    if bank_mask == 0 || (bank_mask & !BANK_ALL) != 0 {
        return Err(EINVAL);
    }
    if mbl.len() < handoff::HEADER || (mbl.len() - handoff::HEADER) % handoff::ENTRY != 0 {
        return Err(EINVAL);
    }
    let pnon_bytes = if bank_mask & BANK_LOCAL_POLICY != 0 {
        Some(pnon_digest.ok_or(ENODATA)?)
    } else {
        None
    };
    let uuid_bytes = if bank_mask & BANK_OS_UUID != 0 {
        Some(os_uuid.ok_or(ENOKEY)?)
    } else {
        None
    };

    let entries = &mbl[handoff::HEADER..];
    let n_entries = entries.len() / handoff::ENTRY;
    let mut parsed: KVec<(u32, [u8; DIGEST_LEN])> = KVec::with_capacity(n_entries, GFP_KERNEL)?;
    for (i, entry) in entries.chunks_exact(handoff::ENTRY).enumerate() {
        parsed.push(handoff::mbl_event_hash(entry, i as u32)?, GFP_KERNEL)?;
    }

    let mut buf: KVec<u8> = KVec::with_capacity(64 + n_entries * DIGEST_LEN + 256, GFP_KERNEL)?;
    buf.extend_from_slice(POLICY_DIGEST_DOMAIN, GFP_KERNEL)?;
    buf.extend_from_slice(&bank_mask.to_le_bytes(), GFP_KERNEL)?;

    for bit in 0u32..12u32 {
        if (bank_mask & (1u32 << bit)) == 0 {
            continue;
        }
        buf.extend_from_slice(&bit.to_le_bytes(), GFP_KERNEL)?;
        match bit {
            0 => {
                buf.extend_from_slice(&(DIGEST_LEN as u32).to_le_bytes(), GFP_KERNEL)?;
                buf.extend_from_slice(csr_digest, GFP_KERNEL)?;
            }
            1..=9 => {
                let mut count = 0u32;
                for &(ty, _) in parsed.iter() {
                    if ty == bit {
                        count += 1;
                    }
                }
                if count == 0 {
                    return Err(EINVAL);
                }
                buf.extend_from_slice(&count.to_le_bytes(), GFP_KERNEL)?;
                for &(ty, ref digest) in parsed.iter() {
                    if ty == bit {
                        buf.extend_from_slice(digest, GFP_KERNEL)?;
                    }
                }
            }
            10 => {
                let d = pnon_bytes.ok_or(ENODATA)?;
                buf.extend_from_slice(&(DIGEST_LEN as u32).to_le_bytes(), GFP_KERNEL)?;
                buf.extend_from_slice(d, GFP_KERNEL)?;
            }
            11 => {
                let u = uuid_bytes.ok_or(ENOKEY)?;
                buf.extend_from_slice(&16u32.to_le_bytes(), GFP_KERNEL)?;
                buf.extend_from_slice(u, GFP_KERNEL)?;
            }
            _ => return Err(EINVAL),
        }
    }

    Ok(handoff::sha384(&buf))
}

pub(crate) struct LivePolicyState<'a> {
    pub(crate) handoff_present: bool,
    pub(crate) handoff_locked: bool,
    pub(crate) enforcing_chain: bool,
    pub(crate) csr_digest: &'a [u8; DIGEST_LEN],
    pub(crate) mbl: &'a [u8],
    pub(crate) pnon_digest: Option<&'a [u8; DIGEST_LEN]>,
    pub(crate) os_uuid: Option<&'a [u8; 16]>,
}

pub(crate) struct UnsealedPolicy {
    pub(crate) bank_mask: u32,
    pub(crate) policy_flags: u32,
    pub(crate) policy_digest: [u8; DIGEST_LEN],
    pub(crate) secret: Secret,
}

pub(crate) fn encode_payload(
    policy_flags: u32,
    bank_mask: u32,
    policy_digest: &[u8; DIGEST_LEN],
    os_uuid: &[u8; 16],
    pin_salt: &[u8; PIN_SALT_LEN],
    pin_auth: Option<&[u8; PIN_AUTH_LEN]>,
    secret: &[u8],
) -> Result<Secret> {
    if (policy_flags & !PERSISTED_FLAGS_MASK) != 0
        || bank_mask == 0
        || (bank_mask & !BANK_ALL) != 0
        || !(SECRET_MIN..=SECRET_MAX).contains(&secret.len())
    {
        return Err(EINVAL);
    }

    let mut zero_salt = [0u8; PIN_SALT_LEN];
    let mut tag = [0u8; 32];
    if (policy_flags & FLAG_PIN_AUTH) != 0 {
        let auth = pin_auth.ok_or(EINVAL)?;
        zero_salt.copy_from_slice(pin_salt);
        tag = pin_tag(&zero_salt, auth, bank_mask, policy_flags, policy_digest)?;
    }

    let mut raw = Secret(KVec::with_capacity(
        PAYLOAD_HEADER_LEN + secret.len(),
        GFP_KERNEL,
    )?);
    let build = (|| -> Result<()> {
        raw.0.extend_from_slice(PAYLOAD_MAGIC, GFP_KERNEL)?;
        raw.0
            .extend_from_slice(&PAYLOAD_VERSION.to_le_bytes(), GFP_KERNEL)?;
        raw.0
            .extend_from_slice(&policy_flags.to_le_bytes(), GFP_KERNEL)?;
        raw.0
            .extend_from_slice(&bank_mask.to_le_bytes(), GFP_KERNEL)?;
        raw.0.extend_from_slice(policy_digest, GFP_KERNEL)?;
        if (bank_mask & BANK_OS_UUID) != 0 {
            raw.0.extend_from_slice(os_uuid, GFP_KERNEL)?;
        } else {
            raw.0.extend_from_slice(&[0u8; 16], GFP_KERNEL)?;
        }
        raw.0.extend_from_slice(&zero_salt, GFP_KERNEL)?;
        raw.0.extend_from_slice(&tag, GFP_KERNEL)?;
        raw.0
            .extend_from_slice(&(secret.len() as u32).to_le_bytes(), GFP_KERNEL)?;
        raw.0.extend_from_slice(secret, GFP_KERNEL)?;
        Ok(())
    })();
    image::wipe(&mut tag);
    image::wipe(&mut zero_salt);
    build?;
    Ok(raw)
}

pub(crate) fn verify_and_extract_payload(
    plaintext: &[u8],
    live: &LivePolicyState<'_>,
    caller_flags: u32,
    pin_auth: Option<&[u8; PIN_AUTH_LEN]>,
) -> Result<UnsealedPolicy> {
    if (caller_flags & !UNSEAL_FLAGS_MASK) != 0 {
        return Err(EINVAL);
    }
    if !live.handoff_present {
        return Err(ENODATA);
    }
    if !live.handoff_locked {
        return Err(EACCES);
    }
    if plaintext.len() < PAYLOAD_HEADER_LEN + SECRET_MIN
        || plaintext.len() > PAYLOAD_HEADER_LEN + SECRET_MAX
    {
        return Err(EBADMSG);
    }
    if &plaintext[..8] != PAYLOAD_MAGIC {
        return Err(EBADMSG);
    }
    if read_u32_le(plaintext, 8)? != PAYLOAD_VERSION {
        return Err(EBADMSG);
    }
    let policy_flags = read_u32_le(plaintext, 12)?;
    let bank_mask = read_u32_le(plaintext, 16)?;
    let secret_len = read_u32_le(plaintext, 132)? as usize;

    if (policy_flags & !PERSISTED_FLAGS_MASK) != 0
        || bank_mask == 0
        || (bank_mask & !BANK_ALL) != 0
        || !(SECRET_MIN..=SECRET_MAX).contains(&secret_len)
        || plaintext.len() != PAYLOAD_HEADER_LEN + secret_len
    {
        return Err(EBADMSG);
    }

    let mut sealed_digest = [0u8; DIGEST_LEN];
    sealed_digest.copy_from_slice(&plaintext[20..68]);
    let sealed_uuid = &plaintext[68..84];
    let mut sealed_salt = [0u8; PIN_SALT_LEN];
    sealed_salt.copy_from_slice(&plaintext[84..100]);
    let sealed_tag = &plaintext[100..132];

    if (bank_mask & BANK_OS_UUID) == 0 && sealed_uuid.iter().any(|&b| b != 0) {
        return Err(EBADMSG);
    }
    if (policy_flags & FLAG_PIN_AUTH) == 0
        && (sealed_salt.iter().any(|&b| b != 0) || sealed_tag.iter().any(|&b| b != 0))
    {
        return Err(EBADMSG);
    }

    if (policy_flags & FLAG_REQUIRE_ENFORCING) != 0 && !live.enforcing_chain {
        return Err(EACCES);
    }

    if (bank_mask & BANK_OS_UUID) != 0 {
        let live_uuid = live.os_uuid.ok_or(ENOKEY)?;
        if !ct_eq(live_uuid, sealed_uuid) {
            return Err(EXDEV);
        }
    }

    let live_digest = compute_policy_digest(
        bank_mask,
        live.csr_digest,
        live.mbl,
        live.pnon_digest,
        live.os_uuid,
    )?;
    if !ct_eq(&live_digest, &sealed_digest) {
        return Err(EKEYREJECTED);
    }

    if (policy_flags & FLAG_PIN_AUTH) != 0 {
        if (caller_flags & FLAG_PIN_AUTH) == 0 {
            return Err(ENOANO);
        }
        let auth = pin_auth.ok_or(ENOANO)?;
        let mut expected_tag =
            pin_tag(&sealed_salt, auth, bank_mask, policy_flags, &sealed_digest)?;
        let ok = ct_eq(&expected_tag, sealed_tag);
        image::wipe(&mut expected_tag);
        if !ok {
            return Err(EACCES);
        }
    }

    let mut out = Secret(KVec::with_capacity(secret_len, GFP_KERNEL)?);
    out.0
        .extend_from_slice(&plaintext[PAYLOAD_HEADER_LEN..], GFP_KERNEL)?;
    Ok(UnsealedPolicy {
        bank_mask,
        policy_flags,
        policy_digest: sealed_digest,
        secret: out,
    })
}

#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_policy_info(
    available: u32,
    enforcing: bool,
    handoff_locked: bool,
    pnon_digest: Option<&[u8; DIGEST_LEN]>,
    os_uuid: Option<&[u8; 16]>,
    sks_ready: bool,
    machine_refkey_present: bool,
    csr_digest: Option<&[u8; DIGEST_LEN]>,
) -> [u8; POLICY_INFO_SIZE] {
    let mut out = [0u8; POLICY_INFO_SIZE];
    let words = [
        POLICY_ABI_VERSION,
        available,
        u32::from(enforcing),
        u32::from(handoff_locked),
        u32::from(pnon_digest.is_some()),
        u32::from(os_uuid.is_some()),
        u32::from(sks_ready),
        u32::from(machine_refkey_present),
    ];
    for (dst, word) in out[..32].chunks_exact_mut(4).zip(words) {
        dst.copy_from_slice(&word.to_le_bytes());
    }
    if let Some(uuid) = os_uuid {
        out[32..48].copy_from_slice(uuid);
    }
    if let Some(pnon) = pnon_digest {
        out[48..96].copy_from_slice(pnon);
    }
    if let Some(csr) = csr_digest {
        out[96..144].copy_from_slice(csr);
    }
    out
}

impl SepData {
    pub(crate) fn attest_policy_info(&self) -> [u8; POLICY_INFO_SIZE] {
        let _ = self.load_cached_machine_refkey();
        let handoff = self.handoff.as_ref();
        let handoff_locked = handoff.is_some_and(|h| h.csr_locked());
        let mbl = handoff.map(|h| h.measured_boot_log.as_slice());
        let csr = handoff.map(|h| &h.csr_digest);
        let pnon = self.cached_pnon_digest();
        let os_uuid = self.xarm.lock().os_uuid;
        let enforcing = boot_security_enforcing();
        let avail = available_banks(handoff_locked, mbl, pnon.is_some(), os_uuid.is_some());

        encode_policy_info(
            avail,
            enforcing,
            handoff_locked,
            pnon.as_ref(),
            os_uuid.as_ref(),
            self.sks_initialized.load(Acquire) && self.ool_registered(&self.ool_sks),
            self.machine_refkey.lock().is_some(),
            csr,
        )
    }

    pub(crate) fn attest_policy_seal(&self, buf: &mut [u8]) -> Result<()> {
        if buf.len() != POLICY_SEAL_SIZE {
            return Err(EINVAL);
        }
        let flags = read_u32_le(buf, 0)?;
        let bank_mask = read_u32_le(buf, 4)?;
        let secret_len = read_u32_le(buf, 8)? as usize;

        let mut pin_auth = [0u8; PIN_AUTH_LEN];
        pin_auth.copy_from_slice(&buf[64..96]);
        image::wipe(&mut buf[64..96]);

        let mut secret = [0u8; SECRET_MAX];
        if (flags & FLAG_GEN_RANDOM) == 0 {
            secret.copy_from_slice(&buf[96..160]);
        }
        image::wipe(&mut buf[96..160]);
        buf[12..16].fill(0);
        buf[160..544].fill(0);

        let res = (|| -> Result<()> {
            if (flags & !SEAL_FLAGS_MASK) != 0
                || bank_mask == 0
                || (bank_mask & !BANK_ALL) != 0
                || !(SECRET_MIN..=SECRET_MAX).contains(&secret_len)
            {
                return Err(EINVAL);
            }
            if self.suspending.load(Relaxed) || self.sep_unusable.load(Relaxed) {
                return Err(EBUSY);
            }

            let h = self.handoff.as_ref().ok_or(ENODATA)?;
            if !h.csr_locked() {
                return Err(EACCES);
            }

            self.wait_for_trusted_ready()?;

            let os_uuid = self.xarm.lock().os_uuid;
            let bound_uuid = if (bank_mask & BANK_OS_UUID) != 0 {
                os_uuid.ok_or(ENOKEY)?
            } else {
                [0u8; 16]
            };

            let pnon = if bank_mask & BANK_LOCAL_POLICY != 0 {
                self.cached_pnon_digest()
            } else {
                None
            };
            let digest = if (flags & FLAG_EXPLICIT_DIGEST) != 0 {
                check_predicted_banks(
                    bank_mask,
                    &h.measured_boot_log,
                    pnon.is_some(),
                    os_uuid.is_some(),
                )?;
                let mut d = [0u8; DIGEST_LEN];
                d.copy_from_slice(&buf[16..64]);
                d
            } else {
                if (flags & FLAG_REQUIRE_ENFORCING) != 0 && !boot_security_enforcing() {
                    return Err(EACCES);
                }
                compute_policy_digest(
                    bank_mask,
                    &h.csr_digest,
                    &h.measured_boot_log,
                    pnon.as_ref(),
                    os_uuid.as_ref(),
                )?
            };

            if (flags & FLAG_GEN_RANDOM) != 0 {
                shim::random_bytes(&mut secret[..secret_len])?;
            }

            let mut pin_salt = [0u8; PIN_SALT_LEN];
            if (flags & FLAG_PIN_AUTH) != 0 {
                shim::random_bytes(&mut pin_salt)?;
            }

            let persisted_flags = flags & PERSISTED_FLAGS_MASK;
            let payload = encode_payload(
                persisted_flags,
                bank_mask,
                &digest,
                &bound_uuid,
                &pin_salt,
                ((flags & FLAG_PIN_AUTH) != 0).then_some(&pin_auth),
                &secret[..secret_len],
            );
            image::wipe(&mut pin_salt);
            let payload = payload?;

            let sealed = self.refkey_seal_trusted(&payload)?;
            if sealed.len() > BLOB_MAX {
                return Err(EOVERFLOW);
            }

            buf[12..16].copy_from_slice(&(sealed.len() as u32).to_le_bytes());
            buf[16..64].copy_from_slice(&digest);
            if (flags & FLAG_GEN_RANDOM) != 0 {
                buf[96..96 + secret_len].copy_from_slice(&secret[..secret_len]);
            }
            buf[160..160 + sealed.len()].copy_from_slice(&sealed);
            Ok(())
        })();

        image::wipe(&mut pin_auth);
        image::wipe(&mut secret);
        res
    }

    pub(crate) fn attest_policy_lock_unseal(&self) {
        POLICY_UNSEAL_LATCH.lock();
    }

    pub(crate) fn attest_policy_unseal_locked(&self) -> bool {
        POLICY_UNSEAL_LATCH.is_locked()
    }

    pub(crate) fn attest_policy_unseal(&self, buf: &mut [u8]) -> Result<()> {
        if buf.len() != POLICY_UNSEAL_SIZE {
            return Err(EINVAL);
        }
        let flags = read_u32_le(buf, 0)?;
        let sealed_len = read_u32_le(buf, 16)? as usize;
        let reserved = read_u32_le(buf, 20)?;

        let mut pin_auth = [0u8; PIN_AUTH_LEN];
        pin_auth.copy_from_slice(&buf[72..104]);
        image::wipe(&mut buf[72..104]);
        image::wipe(&mut buf[104..168]);
        buf[4..16].fill(0);
        buf[24..72].fill(0);

        let res = (|| -> Result<()> {
            if reserved != 0
                || (flags & !UNSEAL_FLAGS_MASK) != 0
                || sealed_len == 0
                || sealed_len > BLOB_MAX
            {
                return Err(EINVAL);
            }
            let (h, plaintext) = gated_unseal(&POLICY_UNSEAL_LATCH, || {
                if self.suspending.load(Relaxed) || self.sep_unusable.load(Relaxed) {
                    return Err(EBUSY);
                }

                let h = self.handoff.as_ref().ok_or(ENODATA)?;
                if !h.csr_locked() {
                    return Err(EACCES);
                }

                self.wait_for_trusted_ready()?;

                let sealed = &buf[168..168 + sealed_len];
                let plaintext = Secret(
                    self.refkey_unseal_trusted(sealed)
                        .map_err(|_| EKEYREJECTED)?,
                );
                Ok((h, plaintext))
            })?;

            let pnon = self.cached_pnon_digest();
            let os_uuid = self.xarm.lock().os_uuid;
            let live = LivePolicyState {
                handoff_present: true,
                handoff_locked: h.csr_locked(),
                enforcing_chain: boot_security_enforcing(),
                csr_digest: &h.csr_digest,
                mbl: &h.measured_boot_log,
                pnon_digest: pnon.as_ref(),
                os_uuid: os_uuid.as_ref(),
            };

            let unsealed = verify_and_extract_payload(
                &plaintext,
                &live,
                flags,
                ((flags & FLAG_PIN_AUTH) != 0).then_some(&pin_auth),
            )?;

            buf[4..8].copy_from_slice(&unsealed.bank_mask.to_le_bytes());
            buf[8..12].copy_from_slice(&unsealed.policy_flags.to_le_bytes());
            buf[12..16].copy_from_slice(&(unsealed.secret.len() as u32).to_le_bytes());
            buf[24..72].copy_from_slice(&unsealed.policy_digest);
            buf[104..104 + unsealed.secret.len()].copy_from_slice(&unsealed.secret);
            Ok(())
        })();

        image::wipe(&mut pin_auth);
        res
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_policy_seal)]
mod tests {
    use super::*;

    fn build_mbl(events: &[(u32, u32, &[u8], [u8; 48])]) -> Result<(KVec<u8>, [u8; 48])> {
        let total = handoff::HEADER + events.len() * handoff::ENTRY;
        let mut log = KVec::from_elem(0u8, total, GFP_KERNEL)?;
        log[..8].copy_from_slice(b"AURMBL01");
        log[8..12].copy_from_slice(&1u32.to_le_bytes());
        log[12..16].copy_from_slice(&(events.len() as u32).to_le_bytes());
        log[16..20].copy_from_slice(&6u32.to_le_bytes());
        log[20..24].copy_from_slice(&(total as u32).to_le_bytes());

        let mut all_hashes = KVec::new();
        for (i, &(ty, verdict, name, hash)) in events.iter().enumerate() {
            let off = handoff::HEADER + i * handoff::ENTRY;
            log[off..off + 4].copy_from_slice(&(i as u32).to_le_bytes());
            log[off + 4..off + 8].copy_from_slice(&ty.to_le_bytes());
            log[off + 8..off + 12].copy_from_slice(&verdict.to_le_bytes());
            log[off + 16..off + 64].copy_from_slice(&hash);
            log[off + 64..off + 64 + name.len()].copy_from_slice(name);
            let (_, ev_hash) = handoff::mbl_event_hash(&log[off..off + handoff::ENTRY], i as u32)?;
            all_hashes.extend_from_slice(&ev_hash, GFP_KERNEL)?;
        }
        let csr = handoff::sha384(&all_hashes);
        log[40..88].copy_from_slice(&csr);
        Ok((log, csr))
    }

    fn full_events() -> [(u32, u32, &'static [u8], [u8; 48]); 9] {
        [
            (1, 1, b"stage1", [0x11; 48]),
            (2, 1, b"stage2", [0x22; 48]),
            (3, 1, b"u-boot", [0x33; 48]),
            (4, 1, b"dtb", [0x44; 48]),
            (5, 1, b"vmlinuz-6.19", [0x55; 48]),
            (6, 1, b"initramfs", [0x66; 48]),
            (7, 1, b"cmdline", [0x77; 48]),
            (8, 1, b"secboot", [0x88; 48]),
            (9, 1, b"uki", [0x99; 48]),
        ]
    }

    #[test]
    fn policy_digest_is_deterministic_and_sensitive_to_every_bank() -> Result {
        let events = full_events();
        let (log, csr) = build_mbl(&events)?;
        let pnon = [0xaa; 48];
        let uuid = [0xbb; 16];

        let base = compute_policy_digest(BANK_ALL, &csr, &log, Some(&pnon), Some(&uuid))?;
        assert_eq!(
            base,
            compute_policy_digest(BANK_ALL, &csr, &log, Some(&pnon), Some(&uuid))?
        );

        // Tampering any of the 9 MBL entries changes the digest.
        for idx in 0..events.len() {
            let mut altered = events;
            altered[idx].3[0] ^= 0x01;
            let (alt_log, alt_csr) = build_mbl(&altered)?;
            let d = compute_policy_digest(BANK_ALL, &alt_csr, &alt_log, Some(&pnon), Some(&uuid))?;
            assert_ne!(d, base);
            // Also verify bank-specific mask detects the tamper without CSR_FINAL.
            let single_bit = 1u32 << altered[idx].0;
            let base_single =
                compute_policy_digest(single_bit, &csr, &log, Some(&pnon), Some(&uuid))?;
            let alt_single =
                compute_policy_digest(single_bit, &alt_csr, &alt_log, Some(&pnon), Some(&uuid))?;
            assert_ne!(base_single, alt_single);
        }

        // Tampering csr_digest, pnon_digest, or os_uuid changes the digest.
        let mut bad_csr = csr;
        bad_csr[47] ^= 0x80;
        assert_ne!(
            compute_policy_digest(BANK_CSR_FINAL, &bad_csr, &log, None, None)?,
            compute_policy_digest(BANK_CSR_FINAL, &csr, &log, None, None)?
        );

        let mut bad_pnon = pnon;
        bad_pnon[0] ^= 1;
        assert_ne!(
            compute_policy_digest(BANK_LOCAL_POLICY, &csr, &log, Some(&bad_pnon), None)?,
            compute_policy_digest(BANK_LOCAL_POLICY, &csr, &log, Some(&pnon), None)?
        );

        let mut bad_uuid = uuid;
        bad_uuid[15] ^= 1;
        assert_ne!(
            compute_policy_digest(BANK_OS_UUID, &csr, &log, None, Some(&bad_uuid))?,
            compute_policy_digest(BANK_OS_UUID, &csr, &log, None, Some(&uuid))?
        );

        // Invalid masks and missing required anchors fail closed.
        assert_eq!(
            compute_policy_digest(0, &csr, &log, Some(&pnon), Some(&uuid)),
            Err(EINVAL)
        );
        assert_eq!(
            compute_policy_digest(1u32 << 12, &csr, &log, Some(&pnon), Some(&uuid)),
            Err(EINVAL)
        );
        assert_eq!(
            compute_policy_digest(BANK_LOCAL_POLICY, &csr, &log, None, Some(&uuid)),
            Err(ENODATA)
        );
        assert_eq!(
            compute_policy_digest(BANK_OS_UUID, &csr, &log, Some(&pnon), None),
            Err(ENOKEY)
        );
        Ok(())
    }

    #[test]
    fn available_banks_tracks_handoff_events_pnon_and_os_uuid() -> Result {
        let events = [
            (1, 1, b"stage1".as_slice(), [1u8; 48]),
            (5, 1, b"kernel".as_slice(), [5u8; 48]),
            (7, 1, b"cmdline".as_slice(), [7u8; 48]),
        ];
        let (log, _) = build_mbl(&events)?;
        assert_eq!(available_banks(false, Some(&log), false, false), 0);
        assert_eq!(
            available_banks(true, Some(&log), false, false),
            BANK_CSR_FINAL | (1 << 1) | (1 << 5) | (1 << 7)
        );
        assert_eq!(
            available_banks(true, Some(&log), true, true),
            BANK_CSR_FINAL | (1 << 1) | (1 << 5) | (1 << 7) | BANK_LOCAL_POLICY | BANK_OS_UUID
        );
        Ok(())
    }

    #[test]
    fn missing_banks_refuse_live_and_predicted_policies() -> Result {
        let events = full_events();
        let (log, csr) = build_mbl(&events[..5])?;
        let kernel = 1 << 5;
        let missing = kernel | (1 << 6);
        let live = LivePolicyState {
            handoff_present: true,
            handoff_locked: true,
            enforcing_chain: true,
            csr_digest: &csr,
            mbl: &log,
            pnon_digest: None,
            os_uuid: None,
        };

        check_predicted_banks(kernel, &log, false, false)?;
        for mask in [missing, 1 << 7, BANK_LOCAL_POLICY, BANK_OS_UUID] {
            assert_eq!(check_predicted_banks(mask, &log, false, false), Err(EINVAL));
        }
        assert_eq!(
            compute_policy_digest(missing, &csr, &log, None, None),
            Err(EINVAL)
        );

        // A previously sealed token cannot match by hashing an empty bank.
        let (full, full_csr) = build_mbl(&events)?;
        let digest = compute_policy_digest(missing, &full_csr, &full, None, None)?;
        let payload = encode_payload(0, missing, &digest, &[0; 16], &[0; 16], None, &[1; 32])?;
        assert_eq!(
            verify_and_extract_payload(&payload, &live, 0, None).err(),
            Some(EINVAL)
        );
        Ok(())
    }

    #[test]
    fn pin_tag_is_bound_to_policy_and_does_not_store_pin_auth() -> Result {
        let pin = [0x29; PIN_AUTH_LEN];
        let salt = [0x45; PIN_SALT_LEN];
        let digest = [0x37; DIGEST_LEN];
        let mask = BANK_CSR_FINAL;
        let flags = FLAG_PIN_AUTH;
        let payload = encode_payload(flags, mask, &digest, &[0; 16], &salt, Some(&pin), &[1; 32])?;
        let tag = pin_tag(&salt, &pin, mask, flags, &digest)?;
        assert_eq!(&payload[100..132], &tag);
        assert!(!payload.windows(PIN_AUTH_LEN).any(|w| w == pin));
        assert_ne!(tag, pin_tag(&salt, &pin, mask, flags, &[0; DIGEST_LEN])?);
        assert_ne!(tag, pin_tag(&salt, &pin, 1 << 5, flags, &digest)?);
        Ok(())
    }

    #[test]
    fn payload_roundtrip_and_fail_closed_unseal() -> Result {
        let events = full_events();
        let (log, csr) = build_mbl(&events)?;
        let pnon = [0xaa; 48];
        let uuid = [0x42; 16];
        let secret = [0x5a; 32];
        let salt = [0x33; PIN_SALT_LEN];
        let pin = [0x7c; PIN_AUTH_LEN];
        let bad_pin = [0x7d; PIN_AUTH_LEN];
        let mask = BANK_ALL;

        let digest = compute_policy_digest(mask, &csr, &log, Some(&pnon), Some(&uuid))?;
        let payload = encode_payload(
            FLAG_REQUIRE_ENFORCING | FLAG_PIN_AUTH,
            mask,
            &digest,
            &uuid,
            &salt,
            Some(&pin),
            &secret,
        )?;

        let live = LivePolicyState {
            handoff_present: true,
            handoff_locked: true,
            enforcing_chain: true,
            csr_digest: &csr,
            mbl: &log,
            pnon_digest: Some(&pnon),
            os_uuid: Some(&uuid),
        };

        // 1. Happy path with matching measurements, enforcing chain, OS UUID, and PIN.
        let unsealed = verify_and_extract_payload(&payload, &live, FLAG_PIN_AUTH, Some(&pin))?;
        assert_eq!(unsealed.bank_mask, mask);
        assert_eq!(
            unsealed.policy_flags,
            FLAG_REQUIRE_ENFORCING | FLAG_PIN_AUTH
        );
        assert_eq!(unsealed.policy_digest, digest);
        assert_eq!(&*unsealed.secret, &secret);

        // 2. Missing PIN -> ENOANO; wrong PIN -> EACCES.
        assert_eq!(
            verify_and_extract_payload(&payload, &live, 0, None).err(),
            Some(ENOANO)
        );
        assert_eq!(
            verify_and_extract_payload(&payload, &live, FLAG_PIN_AUTH, Some(&bad_pin)).err(),
            Some(EACCES)
        );

        // 3. Missing or unlocked SEP handoff fails closed.
        let no_handoff = LivePolicyState {
            handoff_present: false,
            ..live
        };
        assert_eq!(
            verify_and_extract_payload(&payload, &no_handoff, FLAG_PIN_AUTH, Some(&pin)).err(),
            Some(ENODATA)
        );
        let unlocked = LivePolicyState {
            handoff_locked: false,
            ..live
        };
        assert_eq!(
            verify_and_extract_payload(&payload, &unlocked, FLAG_PIN_AUTH, Some(&pin)).err(),
            Some(EACCES)
        );

        // 4. Unverified / non-enforcing chain fails closed when REQUIRE_ENFORCING is set.
        let audit_chain = LivePolicyState {
            enforcing_chain: false,
            ..live
        };
        assert_eq!(
            verify_and_extract_payload(&payload, &audit_chain, FLAG_PIN_AUTH, Some(&pin)).err(),
            Some(EACCES)
        );

        // 5. Foreign OS install UUID fails closed with EXDEV.
        let other_uuid = [0x99; 16];
        let wrong_os = LivePolicyState {
            os_uuid: Some(&other_uuid),
            ..live
        };
        assert_eq!(
            verify_and_extract_payload(&payload, &wrong_os, FLAG_PIN_AUTH, Some(&pin)).err(),
            Some(EXDEV)
        );

        // 6. Kernel upgrade pre-seal (explicit target digest): fails on v1, opens on v2.
        let mut v2_events = events;
        v2_events[4].3 = [0xee; 48]; // upgraded kernel image
        let (v2_log, v2_csr) = build_mbl(&v2_events)?;
        let v2_mask =
            (1 << 1) | (1 << 2) | (1 << 3) | (1 << 5) | (1 << 6) | (1 << 7) | BANK_OS_UUID;
        let v2_digest = compute_policy_digest(v2_mask, &v2_csr, &v2_log, Some(&pnon), Some(&uuid))?;
        let presealed = encode_payload(0, v2_mask, &v2_digest, &uuid, &[0; 16], None, &secret)?;

        assert_eq!(
            verify_and_extract_payload(&presealed, &live, 0, None).err(),
            Some(EKEYREJECTED)
        );
        let live_v2 = LivePolicyState {
            csr_digest: &v2_csr,
            mbl: &v2_log,
            ..live
        };
        let opened_v2 = verify_and_extract_payload(&presealed, &live_v2, 0, None)?;
        assert_eq!(&*opened_v2.secret, &secret);

        // 7. Corrupted / truncated payload frames fail closed with EBADMSG.
        assert_eq!(
            verify_and_extract_payload(
                &payload[..PAYLOAD_HEADER_LEN],
                &live,
                FLAG_PIN_AUTH,
                Some(&pin)
            )
            .err(),
            Some(EBADMSG)
        );
        let mut bad_magic = KVec::new();
        bad_magic.extend_from_slice(&payload, GFP_KERNEL)?;
        bad_magic[0] ^= 1;
        assert_eq!(
            verify_and_extract_payload(&bad_magic, &live, FLAG_PIN_AUTH, Some(&pin)).err(),
            Some(EBADMSG)
        );
        Ok(())
    }

    #[test]
    fn policy_info_encoding_layout_is_exact() {
        let uuid = [0x12; 16];
        let pnon = [0x34; 48];
        let csr = [0x56; 48];
        let raw = encode_policy_info(
            0x0fff,
            true,
            true,
            Some(&pnon),
            Some(&uuid),
            true,
            true,
            Some(&csr),
        );
        assert_eq!(&raw[0..4], &POLICY_ABI_VERSION.to_le_bytes());
        assert_eq!(&raw[4..8], &0x0fffu32.to_le_bytes());
        assert_eq!(&raw[8..12], &1u32.to_le_bytes());
        assert_eq!(&raw[12..16], &1u32.to_le_bytes());
        assert_eq!(&raw[16..20], &1u32.to_le_bytes());
        assert_eq!(&raw[20..24], &1u32.to_le_bytes());
        assert_eq!(&raw[24..28], &1u32.to_le_bytes());
        assert_eq!(&raw[28..32], &1u32.to_le_bytes());
        assert_eq!(&raw[32..48], &uuid);
        assert_eq!(&raw[48..96], &pnon);
        assert_eq!(&raw[96..144], &csr);
    }

    #[test]
    fn unseal_latch_is_one_way_and_blocks_subsequent_unseals() -> Result {
        let events = full_events();
        let (log, csr) = build_mbl(&events)?;
        let pnon = [0xaa; 48];
        let uuid = [0x42; 16];
        let secret = [0x5a; 32];
        let mask = BANK_ALL;
        let digest = compute_policy_digest(mask, &csr, &log, Some(&pnon), Some(&uuid))?;
        let payload = encode_payload(0, mask, &digest, &uuid, &[0; 16], None, &secret)?;
        let live = LivePolicyState {
            handoff_present: true,
            handoff_locked: true,
            enforcing_chain: true,
            csr_digest: &csr,
            mbl: &log,
            pnon_digest: Some(&pnon),
            os_uuid: Some(&uuid),
        };

        let latch = UnsealLatch::new();
        assert!(!latch.is_locked());
        assert_eq!(latch.check_allowed(), Ok(()));

        let opened = gated_unseal(&latch, || {
            verify_and_extract_payload(&payload, &live, 0, None)
        })?;
        assert_eq!(&*opened.secret, &secret);

        latch.lock();
        assert!(latch.is_locked());
        assert_eq!(latch.check_allowed(), Err(EKEYREVOKED));

        // Locking again is idempotent and cannot unset the latch.
        latch.lock();
        assert!(latch.is_locked());

        // Once locked, the SEP decryption callback must not even be invoked.
        let mut invoked = false;
        let blocked = gated_unseal(&latch, || {
            invoked = true;
            verify_and_extract_payload(&payload, &live, 0, None)
        });
        assert_eq!(blocked.err(), Some(EKEYREVOKED));
        assert!(!invoked);
        Ok(())
    }
}
