// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj

//! Request and response images for the key-store endpoint.

use kernel::prelude::*;

extern "C" {
    fn sep_sha256(
        a: *const c_void,
        alen: usize,
        b: *const c_void,
        blen: usize,
        out: *mut u8,
    ) -> c_int;
}

pub(crate) const HEADER_SIZE: u32 = 0x50;

pub(crate) const HEADER_WIRE: usize = 0x54;

const DIGEST_OFF: usize = 0x00;
const DIGEST_LEN: usize = 16;

const DIGEST_FROM: usize = 0x10;

pub(crate) const SHA256_LEN: usize = 32;

pub(crate) fn sha256(bytes: &[u8]) -> Result<[u8; SHA256_LEN]> {
    let mut digest = [0u8; SHA256_LEN];
    // SAFETY: `bytes` is a live slice for the duration of the call and `digest`
    // is exactly the 32 bytes the shim writes. The shim reads the second
    // segment only when its length is nonzero, and it is zero here.
    let rc = unsafe {
        sep_sha256(
            bytes.as_ptr().cast(),
            bytes.len(),
            core::ptr::null(),
            0,
            digest.as_mut_ptr(),
        )
    };
    if rc != 0 {
        return Err(Error::from_errno(rc));
    }
    Ok(digest)
}

const OFF_VERSION: usize = 0x10;
const OFF_TIMESTAMP: usize = 0x14;
const OFF_TRAILER: usize = 0x48;

static_assert!(OFF_VERSION == DIGEST_OFF + DIGEST_LEN);
static_assert!(OFF_TIMESTAMP == OFF_VERSION + 4);
static_assert!(OFF_TRAILER == OFF_TIMESTAMP + 8 + 4 + 8 + 8 + 4 + 20);
static_assert!(OFF_TRAILER + 8 == HEADER_SIZE as usize);
static_assert!(HEADER_WIRE == 4 + HEADER_SIZE as usize);

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum Version {
    V1,
    /// Negotiated from the `0x4d` capability word. Laid out as version 1, but
    /// the payload hash covers the header through the
    /// trailer, where version 1 stops before it.
    V2,
}

impl Version {
    pub(crate) const fn wire(self) -> u32 {
        match self {
            Version::V1 => 1,
            Version::V2 => 2,
        }
    }

    const fn digest_end(self) -> usize {
        match self {
            Version::V1 => OFF_TRAILER,
            Version::V2 => HEADER_SIZE as usize,
        }
    }
}

pub(crate) struct Body {
    bytes: KVec<u8>,
    #[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
    retired: KVec<KVec<u8>>,
}

pub(crate) fn wipe(bytes: &mut [u8]) {
    for byte in bytes {
        // SAFETY: `byte` is uniquely borrowed and valid. A volatile write keeps
        // the compiler from eliding destruction of request secrets.
        unsafe { core::ptr::write_volatile(byte, 0) };
    }
}

impl Body {
    pub(crate) fn new() -> Body {
        Body {
            bytes: KVec::new(),
            #[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
            retired: KVec::new(),
        }
    }

    /// A body with room for `capacity` bytes, avoiding growth reallocations
    /// while it stays within that.
    pub(crate) fn with_capacity(capacity: usize) -> Result<Body> {
        Ok(Body {
            bytes: KVec::with_capacity(capacity, GFP_KERNEL)?,
            #[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
            retired: KVec::new(),
        })
    }

    /// Ensures room for `additional` bytes. When growth is needed, allocates a
    /// fresh buffer, copies existing contents into it, and wipes the replaced
    /// buffer before freeing it so request secrets are never left in freed
    /// slab memory by `krealloc()`.
    fn reserve_wipe(&mut self, additional: usize) -> Result<()> {
        let needed = self.bytes.len().checked_add(additional).ok_or(ENOMEM)?;
        if needed <= self.bytes.capacity() {
            return Ok(());
        }
        let next_cap = match self.bytes.capacity().checked_mul(2) {
            Some(doubled) if doubled <= isize::MAX as usize => needed.max(doubled),
            _ => needed,
        };
        let mut next = KVec::with_capacity(next_cap, GFP_KERNEL)?;
        next.extend_from_slice(&self.bytes, GFP_KERNEL)?;
        let mut old = core::mem::replace(&mut self.bytes, next);
        wipe(&mut old);
        #[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
        if !old.is_empty() {
            let _ = self.retired.push(old, GFP_KERNEL);
        }
        Ok(())
    }

    pub(crate) fn put_u32(&mut self, v: u32) -> Result<()> {
        self.reserve_wipe(4)?;
        self.bytes.extend_from_slice(&v.to_le_bytes(), GFP_KERNEL)?;
        Ok(())
    }

    pub(crate) fn put_i32(&mut self, v: i32) -> Result<()> {
        self.reserve_wipe(4)?;
        self.bytes.extend_from_slice(&v.to_le_bytes(), GFP_KERNEL)?;
        Ok(())
    }

    pub(crate) fn put_u64(&mut self, v: u64) -> Result<()> {
        self.reserve_wipe(8)?;
        self.bytes.extend_from_slice(&v.to_le_bytes(), GFP_KERNEL)?;
        Ok(())
    }

    pub(crate) fn put_blob(&mut self, bytes: &[u8]) -> Result<()> {
        let len = u32::try_from(bytes.len()).map_err(|_| EINVAL)?;
        let pad = pad_of(bytes.len());
        let total = 4usize
            .checked_add(bytes.len())
            .and_then(|n| n.checked_add(pad))
            .ok_or(EINVAL)?;
        self.reserve_wipe(total)?;
        self.bytes
            .extend_from_slice(&len.to_le_bytes(), GFP_KERNEL)?;
        self.bytes.extend_from_slice(bytes, GFP_KERNEL)?;
        for _ in 0..pad {
            self.bytes.push(0, GFP_KERNEL)?;
        }
        Ok(())
    }

    pub(crate) fn as_slice(&self) -> &[u8] {
        &self.bytes
    }
}

impl Drop for Body {
    fn drop(&mut self) {
        wipe(&mut self.bytes);
    }
}

const fn pad_of(len: usize) -> usize {
    len.wrapping_neg() % 4
}
static_assert!(pad_of(0) == 0);
static_assert!(pad_of(1) == 3);
static_assert!(pad_of(2) == 2);
static_assert!(pad_of(3) == 1);
static_assert!(pad_of(4) == 0);

pub(crate) struct RequestImage {
    bytes: KVec<u8>,
}

impl RequestImage {
    pub(crate) fn as_slice(&self) -> &[u8] {
        &self.bytes
    }

    pub(crate) fn len(&self) -> usize {
        self.bytes.len()
    }
}

impl Drop for RequestImage {
    fn drop(&mut self) {
        wipe(&mut self.bytes);
    }
}

pub(crate) fn build_request(
    version: Version,
    timestamp_us: u64,
    body: &Body,
) -> Result<RequestImage> {
    let total = HEADER_WIRE
        .checked_add(body.as_slice().len())
        .ok_or(EINVAL)?;
    let mut image = RequestImage {
        bytes: KVec::with_capacity(total, GFP_KERNEL)?,
    };
    let bytes = &mut image.bytes;
    bytes.extend_from_slice(&HEADER_SIZE.to_le_bytes(), GFP_KERNEL)?;

    let header_at = bytes.len();
    bytes.extend_from_slice(&[0u8; HEADER_SIZE as usize], GFP_KERNEL)?;

    let put = |bytes: &mut KVec<u8>, off: usize, src: &[u8]| {
        bytes[header_at + off..header_at + off + src.len()].copy_from_slice(src);
    };
    put(bytes, OFF_VERSION, &version.wire().to_le_bytes());
    put(bytes, OFF_TIMESTAMP, &timestamp_us.to_le_bytes());
    // Flags, reserved, proc_id, pid, cdhash and trailer stay zero; the enclave accepts that.

    bytes.extend_from_slice(body.as_slice(), GFP_KERNEL)?;

    static_assert!(OFF_VERSION == DIGEST_FROM);
    let end = version.digest_end();
    let head = &bytes[header_at + DIGEST_FROM..header_at + end];
    let tail = &bytes[header_at + HEADER_SIZE as usize..];

    let mut digest = [0u8; SHA256_LEN];
    // SAFETY: `head` and `tail` are live slices of `bytes` for the duration of
    // the call, and `digest` is exactly the 32 bytes the shim writes. The shim
    // reads only the two segments it is given and writes only the output.
    let rc = unsafe {
        sep_sha256(
            head.as_ptr().cast(),
            head.len(),
            tail.as_ptr().cast(),
            tail.len(),
            digest.as_mut_ptr(),
        )
    };
    if rc != 0 {
        return Err(Error::from_errno(rc));
    }

    bytes[header_at + DIGEST_OFF..header_at + DIGEST_OFF + DIGEST_LEN]
        .copy_from_slice(&digest[..DIGEST_LEN]);

    Ok(image)
}

pub(crate) struct ResponseImage<'a> {
    pub(crate) body: &'a [u8],
}

pub(crate) fn parse_response(bytes: &[u8]) -> Result<ResponseImage<'_>> {
    if bytes.len() < 4 {
        return Err(EINVAL);
    }
    let header_size = u32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]);

    let header = header_size as usize;
    if header < OFF_VERSION + 4 {
        return Err(EINVAL);
    }
    let body_at = 4usize.checked_add(header).ok_or(EINVAL)?;
    if bytes.len() < body_at {
        return Err(EINVAL);
    }

    Ok(ResponseImage {
        body: &bytes[body_at..],
    })
}

pub(crate) fn read_blob(body: &[u8], off: usize) -> Option<(&[u8], usize)> {
    let len_end = off.checked_add(4)?;
    if body.len() < len_end {
        return None;
    }
    let len = u32::from_le_bytes([body[off], body[off + 1], body[off + 2], body[off + 3]]) as usize;
    let end = len_end.checked_add(len)?;
    if body.len() < end {
        return None;
    }
    let next = end.checked_add(pad_of(len))?;
    if body.get(end..next)?.iter().any(|byte| *byte != 0) {
        return None;
    }
    Some((&body[len_end..end], next))
}

pub(crate) fn operation_status(body: &[u8]) -> Option<i32> {
    if body.len() < 4 {
        return None;
    }
    Some(i32::from_le_bytes([body[0], body[1], body[2], body[3]]))
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_image)]
mod tests {
    use super::*;

    fn fill_verify_secret(body: &mut Body, secret: &[u8], acm_context: &[u8]) -> Result<()> {
        body.put_u32(1)?;
        body.put_u64(0x1000)?;
        body.put_i32(-2)?;
        body.put_blob(secret)?;
        body.put_blob(acm_context)?;
        body.put_u64(0)?;
        Ok(())
    }

    fn fill_fv_unwrap_vek(body: &mut Body, secret: &[u8], kek: &[u8], vek: &[u8]) -> Result<()> {
        let params_der = [0x30u8, 0x06, 0x02, 0x01, 0x01, 0x05, 0x00];
        body.put_u32(2)?;
        body.put_u64(0x2000)?;
        body.put_blob(&params_der)?;
        body.put_u32(0)?;
        body.put_blob(secret)?;
        body.put_blob(kek)?;
        body.put_blob(vek)?;
        body.put_blob(&[])?;
        Ok(())
    }

    #[test]
    fn body_growth_wipes_replaced_buffers_verify_secret() {
        let secret = [0xa5u8; 32];
        let acm_context = [0x3cu8; 24];

        let mut grown = Body::new();
        assert!(fill_verify_secret(&mut grown, &secret, &acm_context).is_ok());

        // Growing from capacity 0 across put_u32/put_u64/put_i32/put_blob must
        // retire multiple buffers and zero every byte of every replaced buffer,
        // including the buffer that held the 32-byte secret before acm_context.
        assert!(grown.retired.len() >= 3);
        assert!(grown
            .retired
            .iter()
            .any(|buf| buf.len() >= 16 + 4 + secret.len()));
        for buf in &grown.retired {
            assert!(buf.iter().all(|&b| b == 0));
        }

        // Bit-identical wire layout vs a single pre-sized Body::with_capacity().
        let mut presized = Body::with_capacity(grown.as_slice().len()).unwrap();
        assert!(fill_verify_secret(&mut presized, &secret, &acm_context).is_ok());
        assert!(presized.retired.is_empty());
        assert_eq!(grown.as_slice(), presized.as_slice());

        // Verify the blobs round-trip through read_blob().
        let (got_secret, off) = read_blob(grown.as_slice(), 16).unwrap();
        assert_eq!(got_secret, &secret);
        let (got_acm, _) = read_blob(grown.as_slice(), off).unwrap();
        assert_eq!(got_acm, &acm_context);
    }

    #[test]
    fn body_growth_wipes_replaced_buffers_fv_unwrap_vek() {
        let password = b"correct-horse-battery-staple!";
        let kek = [0x5au8; 32];
        let vek = [0xc3u8; 40];

        let mut grown = Body::new();
        assert!(fill_fv_unwrap_vek(&mut grown, password, &kek, &vek).is_ok());

        assert!(grown.retired.len() >= 3);
        for buf in &grown.retired {
            assert!(buf.iter().all(|&b| b == 0));
        }

        let mut presized = Body::with_capacity(grown.as_slice().len()).unwrap();
        assert!(fill_fv_unwrap_vek(&mut presized, password, &kek, &vek).is_ok());
        assert!(presized.retired.is_empty());
        assert_eq!(grown.as_slice(), presized.as_slice());
    }

    #[test]
    fn put_blob_padding_boundary_single_growth_and_wipe() {
        // Pre-allocate exact room for 4-byte header + 4-byte length + 13-byte
        // payload (21 bytes), leaving no room for the 3 padding bytes.
        // put_blob() must reserve the full 4 + 13 + 3 = 20 bytes in one step
        // before writing the secret rather than reallocating mid-pad.
        let secret = *b"13-byte-secrt";
        let mut body = Body::with_capacity(21).unwrap();
        assert!(body.put_u32(0x1122_3344).is_ok());
        assert!(body.retired.is_empty());

        assert!(body.put_blob(&secret).is_ok());
        assert_eq!(body.retired.len(), 1);
        assert_eq!(body.retired[0].len(), 4);
        assert!(body.retired[0].iter().all(|&b| b == 0));

        // Second unaligned blob forces replacement of the buffer holding `secret`.
        assert!(body
            .put_blob(b"tail-payload-longer-than-remaining-cap!!")
            .is_ok());
        assert!(body.retired.len() >= 2);
        for buf in &body.retired {
            assert!(buf.iter().all(|&b| b == 0));
        }

        let (got, next) = read_blob(body.as_slice(), 4).unwrap();
        assert_eq!(got, &secret);
        assert_eq!(next, 24);
    }

    #[test]
    fn build_request_single_allocates_exact_capacity_and_matches_wire_format() {
        let secret = [0x7eu8; 32];
        let acm_context = [0x19u8; 24];

        let mut grown = Body::new();
        assert!(fill_verify_secret(&mut grown, &secret, &acm_context).is_ok());
        let mut presized = Body::with_capacity(grown.as_slice().len()).unwrap();
        assert!(fill_verify_secret(&mut presized, &secret, &acm_context).is_ok());

        let expected_len = HEADER_WIRE + grown.as_slice().len();
        // Ensure total length is not a power of two so dynamic growth would diverge.
        assert!(!expected_len.is_power_of_two());

        for version in [Version::V1, Version::V2] {
            let img_grown = build_request(version, 0x0123_4567_89ab_cdef, &grown).unwrap();
            let img_presized = build_request(version, 0x0123_4567_89ab_cdef, &presized).unwrap();

            assert_eq!(img_grown.len(), expected_len);
            assert_eq!(img_grown.bytes.capacity(), expected_len);
            assert_eq!(img_grown.as_slice(), img_presized.as_slice());

            let parsed = parse_response(img_grown.as_slice()).unwrap();
            assert_eq!(parsed.body, grown.as_slice());
        }
    }

    #[test]
    fn body_reserve_wipe_overflow_preserves_existing_bytes() {
        let mut body = Body::new();
        assert!(body.put_u32(0xdead_beef).is_ok());
        assert!(body.reserve_wipe(usize::MAX).is_err());
        assert_eq!(body.as_slice(), &0xdead_beefu32.to_le_bytes());
    }
}
