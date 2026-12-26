// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj

//! The key-store configuration blob, which is DER.

use core::cmp::Ordering;
use kernel::prelude::*;

const TAG_SET: u8 = 0x31;
const TAG_SEQUENCE: u8 = 0x30;
const TAG_UTF8: u8 = 0x0c;
const TAG_BOOLEAN: u8 = 0x01;
pub(crate) const TAG_INTEGER: u8 = 0x02;
pub(crate) const TAG_OCTET_STRING: u8 = 0x04;

const MAX_ITEM: usize = 4096;
const MAX_SET: usize = 0xffff;

fn header_len(len: usize) -> Result<usize> {
    if len > MAX_SET {
        return Err(EINVAL);
    }
    Ok(if len < 0x80 {
        2
    } else if len <= 0xff {
        3
    } else {
        4
    })
}

fn put_header(out: &mut KVec<u8>, tag: u8, len: usize) -> Result<()> {
    if len > MAX_SET {
        return Err(EINVAL);
    }
    out.push(tag, GFP_KERNEL)?;
    if len < 0x80 {
        out.push(len as u8, GFP_KERNEL)?;
    } else if len <= 0xff {
        out.push(0x81, GFP_KERNEL)?;
        out.push(len as u8, GFP_KERNEL)?;
    } else {
        out.push(0x82, GFP_KERNEL)?;
        out.push((len >> 8) as u8, GFP_KERNEL)?;
        out.push((len & 0xff) as u8, GFP_KERNEL)?;
    }
    Ok(())
}

/// Encode a non-negative `u32` into DER INTEGER payload bytes on the stack
/// (at most 5 bytes when bit 31 is set and a leading 0x00 sign byte is needed).
fn encode_integer(v: u32) -> ([u8; 5], usize) {
    let be = v.to_be_bytes();
    let mut i = 0usize;
    while i < 3 && be[i] == 0 {
        i += 1;
    }
    let mut raw = [0u8; 5];
    let mut len = 0usize;
    if be[i] & 0x80 != 0 {
        raw[0] = 0;
        len = 1;
    }
    for &b in &be[i..] {
        raw[len] = b;
        len += 1;
    }
    (raw, len)
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
static WIPED_DROPS: core::sync::atomic::AtomicUsize = core::sync::atomic::AtomicUsize::new(0);

/// Owned byte buffer whose contents are volatile-wiped on drop unless handed
/// out on a successful return.
struct WipeVec {
    buf: KVec<u8>,
}

impl WipeVec {
    fn with_capacity(capacity: usize) -> Result<Self> {
        Ok(Self {
            buf: KVec::with_capacity(capacity, GFP_KERNEL)?,
        })
    }

    fn into_inner(mut self) -> KVec<u8> {
        core::mem::take(&mut self.buf)
    }
}

impl Drop for WipeVec {
    fn drop(&mut self) {
        crate::image::wipe(&mut self.buf);
        #[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
        if !self.buf.is_empty() && self.buf.iter().all(|&b| b == 0) {
            WIPED_DROPS.fetch_add(1, core::sync::atomic::Ordering::Relaxed);
        }
    }
}

#[derive(Clone, Copy)]
pub(crate) enum RefKeyValue<'a> {
    /// op mnemonic: `oc`/`ow`/`ouw`.
    Utf8(&'a [u8]),
    Integer(u32),
    Octets(&'a [u8]),
    Der(&'a [u8]),
    /// BOOLEAN, encoded as the key store writes it (true = 0x01).
    Bool(bool),
}

fn validated_inner_len(key: &[u8], value: RefKeyValue<'_>) -> Result<usize> {
    if key.is_empty() || key.len() > MAX_ITEM {
        return Err(EINVAL);
    }
    let key_len = header_len(key.len())?
        .checked_add(key.len())
        .ok_or(EINVAL)?;
    let val_len = match value {
        RefKeyValue::Utf8(s) => {
            if s.len() > MAX_ITEM {
                return Err(EINVAL);
            }
            header_len(s.len())?.checked_add(s.len()).ok_or(EINVAL)?
        }
        RefKeyValue::Integer(v) => {
            let (_, n) = encode_integer(v);
            header_len(n)?.checked_add(n).ok_or(EINVAL)?
        }
        RefKeyValue::Octets(b) => {
            if b.len() > MAX_ITEM {
                return Err(EINVAL);
            }
            header_len(b.len())?.checked_add(b.len()).ok_or(EINVAL)?
        }
        RefKeyValue::Der(d) => {
            if !matches!(take_tlv(d), Some((_, _, []))) {
                return Err(EINVAL);
            }
            d.len()
        }
        RefKeyValue::Bool(_) => 3,
    };
    let inner_len = key_len.checked_add(val_len).ok_or(EINVAL)?;
    if inner_len > MAX_SET {
        return Err(EINVAL);
    }
    Ok(inner_len)
}

fn write_member(
    out: &mut KVec<u8>,
    key: &[u8],
    value: RefKeyValue<'_>,
    inner_len: usize,
) -> Result<()> {
    put_header(out, TAG_SEQUENCE, inner_len)?;
    put_header(out, TAG_UTF8, key.len())?;
    out.extend_from_slice(key, GFP_KERNEL)?;
    match value {
        RefKeyValue::Utf8(s) => {
            put_header(out, TAG_UTF8, s.len())?;
            out.extend_from_slice(s, GFP_KERNEL)?;
        }
        RefKeyValue::Integer(v) => {
            let (raw, n) = encode_integer(v);
            put_header(out, TAG_INTEGER, n)?;
            out.extend_from_slice(&raw[..n], GFP_KERNEL)?;
        }
        RefKeyValue::Octets(b) => {
            put_header(out, TAG_OCTET_STRING, b.len())?;
            out.extend_from_slice(b, GFP_KERNEL)?;
        }
        RefKeyValue::Der(d) => {
            out.extend_from_slice(d, GFP_KERNEL)?;
        }
        RefKeyValue::Bool(b) => {
            put_header(out, TAG_BOOLEAN, 1)?;
            out.push(u8::from(b), GFP_KERNEL)?;
        }
    }
    Ok(())
}

/// Canonical DER `SET OF SEQUENCE`, members sorted by key — the shape the
/// enclave parser requires.
///
/// Pre-validates and pre-sizes every member before allocating a single exact
/// output buffer wrapped in [`WipeVec`], so secret payloads (such as 32-byte
/// `acmh` handles) are never copied into intermediate heap buffers or left in
/// replaced slab chunks by growth reallocations, and are volatile-wiped on any
/// error path.
pub(crate) fn encode_refkey_set(items: &[(&[u8], RefKeyValue<'_>)]) -> Result<KVec<u8>> {
    let mut order: KVec<(usize, usize)> = KVec::with_capacity(items.len(), GFP_KERNEL)?;
    for (idx, (key, value)) in items.iter().enumerate() {
        let inner_len = validated_inner_len(key, *value)?;
        order.push((idx, inner_len), GFP_KERNEL)?;
    }
    order.sort_unstable_by(|a, b| items[a.0].0.cmp(items[b.0].0));
    if order
        .windows(2)
        .any(|pair| items[pair[0].0].0 == items[pair[1].0].0)
    {
        return Err(EINVAL);
    }
    let mut body_len = 0usize;
    for &(_, inner_len) in order.iter() {
        let seq_len = header_len(inner_len)?
            .checked_add(inner_len)
            .ok_or(EINVAL)?;
        body_len = body_len.checked_add(seq_len).ok_or(EINVAL)?;
        if body_len > MAX_SET {
            return Err(EINVAL);
        }
    }
    let total_len = header_len(body_len)?.checked_add(body_len).ok_or(EINVAL)?;
    let mut out = WipeVec::with_capacity(total_len)?;
    put_header(&mut out.buf, TAG_SET, body_len)?;
    for &(idx, inner_len) in order.iter() {
        let (key, value) = items[idx];
        write_member(&mut out.buf, key, value, inner_len)?;
    }
    Ok(out.into_inner())
}

fn take_tlv(buf: &[u8]) -> Option<(u8, &[u8], &[u8])> {
    let tag = *buf.first()?;
    if tag == 0 || tag & 0x1f == 0x1f {
        return None;
    }
    let first = *buf.get(1)?;
    let (len, off) = if first < 0x80 {
        (first as usize, 2usize)
    } else if first == 0x81 {
        let len = *buf.get(2)? as usize;
        if len < 0x80 {
            return None;
        }
        (len, 3usize)
    } else if first == 0x82 {
        let hi = *buf.get(2)? as usize;
        let lo = *buf.get(3)? as usize;
        let len = (hi << 8) | lo;
        if len <= 0xff {
            return None;
        }
        (len, 4usize)
    } else {
        return None;
    };
    let max_len = if matches!(tag, TAG_SET | TAG_SEQUENCE) {
        MAX_SET
    } else {
        MAX_ITEM
    };
    if len > max_len {
        return None;
    }
    let end = off.checked_add(len)?;
    if buf.len() < end {
        return None;
    }
    Some((tag, &buf[off..end], &buf[end..]))
}

pub(crate) fn refkey_find<'a>(set_blob: &'a [u8], key: &[u8]) -> Option<&'a [u8]> {
    if key.is_empty() {
        return None;
    }
    let set_body = match take_tlv(set_blob) {
        Some((TAG_SET, body, [])) => body,
        _ => return None,
    };
    let mut body = set_body;
    let mut found: Option<&'a [u8]> = None;
    let mut prev_key: Option<&'a [u8]> = None;
    let mut unsorted = false;

    while !body.is_empty() {
        let (seq_tag, seq, next) = take_tlv(body)?;
        if seq_tag != TAG_SEQUENCE {
            return None;
        }
        let (key_tag, this_key, after_key) = take_tlv(seq)?;
        if key_tag != TAG_UTF8 || this_key.is_empty() {
            return None;
        }
        let (_val_tag, _value, after_val) = take_tlv(after_key)?;
        if !after_val.is_empty() {
            return None;
        }
        if let Some(prev) = prev_key {
            match prev.cmp(this_key) {
                Ordering::Equal => return None,
                Ordering::Greater => unsorted = true,
                Ordering::Less => {}
            }
        }
        prev_key = Some(this_key);
        if this_key == key {
            if found.is_some() {
                return None;
            }
            found = Some(after_key);
        }
        body = next;
    }

    let value = found?;
    if unsorted {
        let mut keys: KVec<&'a [u8]> = KVec::new();
        let mut scan = set_body;
        while !scan.is_empty() {
            let (_, seq, next) = take_tlv(scan)?;
            let (_, this_key, _) = take_tlv(seq)?;
            keys.push(this_key, GFP_KERNEL).ok()?;
            scan = next;
        }
        keys.sort_unstable();
        if keys.windows(2).any(|pair| pair[0] == pair[1]) {
            return None;
        }
    }
    Some(value)
}

pub(crate) fn octet_string_body(tlv: &[u8]) -> Option<&[u8]> {
    match take_tlv(tlv) {
        Some((TAG_OCTET_STRING, body, [])) => Some(body),
        _ => None,
    }
}

fn integer_value(tlv: &[u8]) -> Option<i64> {
    let body = match take_tlv(tlv) {
        Some((TAG_INTEGER, body, [])) if !body.is_empty() && body.len() <= 5 => body,
        _ => return None,
    };
    // DER integers are minimal, signed, big-endian values.
    if body.len() > 1
        && ((body[0] == 0 && body[1] & 0x80 == 0) || (body[0] == 0xff && body[1] & 0x80 != 0))
    {
        return None;
    }
    let mut value = if body[0] & 0x80 != 0 { -1i64 } else { 0 };
    for byte in body {
        value = (value << 8) | i64::from(*byte);
    }
    Some(value)
}

pub(crate) fn integer_u32(tlv: &[u8]) -> Option<u32> {
    u32::try_from(integer_value(tlv)?).ok()
}

pub(crate) fn integer_i32(tlv: &[u8]) -> Option<i32> {
    i32::try_from(integer_value(tlv)?).ok()
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_der)]
mod tests {
    use super::*;

    fn filled(len: usize, byte: u8) -> Result<KVec<u8>> {
        let mut buf = KVec::new();
        buf.resize(len, byte, GFP_KERNEL)?;
        Ok(buf)
    }

    fn build_tlv(tag: u8, body: &[u8]) -> Result<KVec<u8>> {
        let mut out = KVec::with_capacity(body.len() + 4, GFP_KERNEL)?;
        put_header(&mut out, tag, body.len())?;
        out.extend_from_slice(body, GFP_KERNEL)?;
        Ok(out)
    }

    fn build_seq_raw(key_tlv: &[u8], val_raw: &[u8]) -> Result<KVec<u8>> {
        let mut inner = KVec::with_capacity(key_tlv.len() + val_raw.len(), GFP_KERNEL)?;
        inner.extend_from_slice(key_tlv, GFP_KERNEL)?;
        inner.extend_from_slice(val_raw, GFP_KERNEL)?;
        build_tlv(TAG_SEQUENCE, &inner)
    }

    fn build_seq(key: &[u8], val_tlv: &[u8]) -> Result<KVec<u8>> {
        let key_tlv = build_tlv(TAG_UTF8, key)?;
        build_seq_raw(&key_tlv, val_tlv)
    }

    fn build_set(members: &[&[u8]]) -> Result<KVec<u8>> {
        let mut body_len = 0usize;
        for m in members {
            body_len = body_len.checked_add(m.len()).ok_or(EINVAL)?;
        }
        let mut out = KVec::with_capacity(body_len + 4, GFP_KERNEL)?;
        put_header(&mut out, TAG_SET, body_len)?;
        for m in members {
            out.extend_from_slice(m, GFP_KERNEL)?;
        }
        Ok(out)
    }

    #[test]
    fn containers_over_4kib_round_trip_and_limits_enforced() -> Result {
        // Single MAX_ITEM (4096 B) value pushes both SEQUENCE and SET over 4096 B.
        let max_val = filled(MAX_ITEM, 0x5a)?;
        let blob = encode_refkey_set(&[(b"d", RefKeyValue::Octets(&max_val))])?;
        assert!(blob.len() > MAX_ITEM);
        let found = refkey_find(&blob, b"d").ok_or(EINVAL)?;
        assert_eq!(octet_string_body(found), Some(max_val.as_slice()));

        // Multiple items totalling >4 KiB round-trip cleanly.
        let part_a = filled(3000, 0x11)?;
        let part_b = filled(3000, 0x22)?;
        let multi = encode_refkey_set(&[
            (b"b", RefKeyValue::Octets(&part_b)),
            (b"a", RefKeyValue::Octets(&part_a)),
        ])?;
        assert!(multi.len() > 6000);
        assert_eq!(
            refkey_find(&multi, b"a").and_then(octet_string_body),
            Some(part_a.as_slice())
        );
        assert_eq!(
            refkey_find(&multi, b"b").and_then(octet_string_body),
            Some(part_b.as_slice())
        );

        // Nested >4 KiB SET embedded via RefKeyValue::Der round-trips cleanly.
        let nested = encode_refkey_set(&[
            (b"rk", RefKeyValue::Der(&multi)),
            (b"o", RefKeyValue::Utf8(b"osgn")),
        ])?;
        assert!(nested.len() > 6000);
        let rk = refkey_find(&nested, b"rk").ok_or(EINVAL)?;
        assert_eq!(rk, multi.as_slice());
        assert_eq!(
            refkey_find(rk, b"b").and_then(octet_string_body),
            Some(part_b.as_slice())
        );

        // Primitive items above MAX_ITEM (4096 B) are rejected on encode and decode.
        let over_item = filled(MAX_ITEM + 1, 0x33)?;
        assert_eq!(
            encode_refkey_set(&[(&over_item, RefKeyValue::Integer(1))]).err(),
            Some(EINVAL)
        );
        assert_eq!(
            encode_refkey_set(&[(b"s", RefKeyValue::Utf8(&over_item))]).err(),
            Some(EINVAL)
        );
        assert_eq!(
            encode_refkey_set(&[(b"b", RefKeyValue::Octets(&over_item))]).err(),
            Some(EINVAL)
        );
        let over_octets_tlv = build_tlv(TAG_OCTET_STRING, &over_item)?;
        assert!(take_tlv(&over_octets_tlv).is_none());
        assert!(octet_string_body(&over_octets_tlv).is_none());
        assert_eq!(
            encode_refkey_set(&[(b"d", RefKeyValue::Der(&over_octets_tlv))]).err(),
            Some(EINVAL)
        );
        let bad_seq = build_seq(b"d", &over_octets_tlv)?;
        let bad_set = build_set(&[&bad_seq])?;
        assert!(refkey_find(&bad_set, b"d").is_none());

        // Total SET body exceeding MAX_SET (0xffff) is rejected without partial header corruption.
        let mut hdr = KVec::new();
        assert_eq!(
            put_header(&mut hdr, TAG_SET, MAX_SET + 1).err(),
            Some(EINVAL)
        );
        assert!(hdr.is_empty());

        let chunk = filled(4000, 0x44)?;
        let keys: [&[u8]; 17] = [
            b"k00", b"k01", b"k02", b"k03", b"k04", b"k05", b"k06", b"k07", b"k08", b"k09", b"k10",
            b"k11", b"k12", b"k13", b"k14", b"k15", b"k16",
        ];
        let mut items: KVec<(&[u8], RefKeyValue<'_>)> = KVec::new();
        for k in keys {
            items.push((k, RefKeyValue::Octets(&chunk)), GFP_KERNEL)?;
        }
        assert_eq!(encode_refkey_set(&items).err(), Some(EINVAL));

        // A valid MAX_SET container that overflows SEQUENCE when wrapped with a key is rejected.
        let max_set_body = filled(MAX_SET, 0x00)?;
        let max_set_tlv = build_tlv(TAG_SET, &max_set_body)?;
        assert_eq!(
            encode_refkey_set(&[(b"k", RefKeyValue::Der(&max_set_tlv))]).err(),
            Some(EINVAL)
        );
        Ok(())
    }

    #[test]
    fn canonical_der_lengths_enforced() -> Result {
        // Canonical boundaries: 0x7f (short), 0x80 and 0xff (0x81), 0x100 and 0x1000 (0x82).
        for &(len, hdr_len, prefix) in &[
            (0x7fusize, 2usize, &[TAG_OCTET_STRING, 0x7f][..]),
            (0x80, 3, &[TAG_OCTET_STRING, 0x81, 0x80][..]),
            (0xff, 3, &[TAG_OCTET_STRING, 0x81, 0xff][..]),
            (0x100, 4, &[TAG_OCTET_STRING, 0x82, 0x01, 0x00][..]),
            (MAX_ITEM, 4, &[TAG_OCTET_STRING, 0x82, 0x10, 0x00][..]),
        ] {
            let payload = filled(len, 0x77)?;
            let tlv = build_tlv(TAG_OCTET_STRING, &payload)?;
            assert_eq!(tlv.len(), hdr_len + len);
            assert_eq!(&tlv[..hdr_len], prefix);
            assert_eq!(octet_string_body(&tlv), Some(payload.as_slice()));
        }

        // Non-canonical 0x81 with len < 0x80.
        assert!(take_tlv(&[TAG_OCTET_STRING, 0x81, 0x00]).is_none());
        assert!(take_tlv(&[TAG_OCTET_STRING, 0x81, 0x01, 0xaa]).is_none());
        let mut noncanon_7f = KVec::with_capacity(3 + 0x7f, GFP_KERNEL)?;
        noncanon_7f.extend_from_slice(&[TAG_OCTET_STRING, 0x81, 0x7f], GFP_KERNEL)?;
        noncanon_7f.resize(3 + 0x7f, 0xaa, GFP_KERNEL)?;
        assert!(take_tlv(&noncanon_7f).is_none());
        assert!(octet_string_body(&noncanon_7f).is_none());

        // Non-canonical 0x82 with len <= 0xff (0x00, 0x7f, 0x80, 0xff).
        assert!(take_tlv(&[TAG_OCTET_STRING, 0x82, 0x00, 0x00]).is_none());
        for len in [0x01usize, 0x7f, 0x80, 0xff] {
            let mut noncanon = KVec::with_capacity(4 + len, GFP_KERNEL)?;
            noncanon.extend_from_slice(&[TAG_OCTET_STRING, 0x82, 0x00, len as u8], GFP_KERNEL)?;
            noncanon.resize(4 + len, 0xbb, GFP_KERNEL)?;
            assert!(take_tlv(&noncanon).is_none());
            assert!(octet_string_body(&noncanon).is_none());
        }

        // Indefinite length (0x80), 3-byte length (0x83), EOC tag (0x00), high-tag form (0x1f).
        assert!(take_tlv(&[TAG_OCTET_STRING, 0x80, 0x00, 0x00]).is_none());
        assert!(take_tlv(&[TAG_SET, 0x83, 0x01, 0x00, 0x00]).is_none());
        assert!(take_tlv(&[0x00, 0x00]).is_none());
        assert!(take_tlv(&[0x1f, 0x01, 0x00]).is_none());
        assert!(take_tlv(&[0x3f, 0x01, 0x00]).is_none());

        // Non-canonical integer length rejected.
        assert!(integer_u32(&[TAG_INTEGER, 0x81, 0x01, 0x05]).is_none());
        assert!(integer_i32(&[TAG_INTEGER, 0x82, 0x00, 0x01, 0x05]).is_none());

        // Non-canonical outer SET and member SEQUENCE rejected by refkey_find.
        let valid_seq = build_seq(b"a", &[TAG_INTEGER, 0x01, 0x07])?;
        let mut noncanon_set = KVec::with_capacity(3 + valid_seq.len(), GFP_KERNEL)?;
        noncanon_set.extend_from_slice(&[TAG_SET, 0x81, valid_seq.len() as u8], GFP_KERNEL)?;
        noncanon_set.extend_from_slice(&valid_seq, GFP_KERNEL)?;
        assert!(refkey_find(&noncanon_set, b"a").is_none());

        let mut noncanon_seq = KVec::new();
        noncanon_seq.extend_from_slice(
            &[
                TAG_SEQUENCE,
                0x81,
                0x06,
                TAG_UTF8,
                0x01,
                b'a',
                TAG_INTEGER,
                0x01,
                0x07,
            ],
            GFP_KERNEL,
        )?;
        let set_with_noncanon_seq = build_set(&[&noncanon_seq])?;
        assert!(refkey_find(&set_with_noncanon_seq, b"a").is_none());
        Ok(())
    }

    #[test]
    fn refkey_value_der_validation() -> Result {
        // Valid single TLVs accepted.
        let valid_null = [0x05u8, 0x00];
        let valid_int = [TAG_INTEGER, 0x01, 0x2a];
        let valid_set = [TAG_SET, 0x02, 0x05, 0x00];
        let encoded = encode_refkey_set(&[
            (b"n", RefKeyValue::Der(&valid_null)),
            (b"i", RefKeyValue::Der(&valid_int)),
            (b"s", RefKeyValue::Der(&valid_set)),
        ])?;
        assert_eq!(refkey_find(&encoded, b"n"), Some(valid_null.as_slice()));
        assert_eq!(refkey_find(&encoded, b"i"), Some(valid_int.as_slice()));
        assert_eq!(refkey_find(&encoded, b"s"), Some(valid_set.as_slice()));

        // Empty, truncated, trailing garbage, multiple TLVs, non-canonical lengths, bad tags.
        let bad_cases: &[&[u8]] = &[
            &[],
            &[TAG_OCTET_STRING],
            &[TAG_OCTET_STRING, 0x81],
            &[TAG_OCTET_STRING, 0x82, 0x01],
            &[TAG_OCTET_STRING, 0x03, 0xaa, 0xbb],
            &[TAG_OCTET_STRING, 0x01, 0xaa, 0x00],
            &[TAG_INTEGER, 0x01, 0x01, TAG_INTEGER, 0x01, 0x02],
            &[TAG_OCTET_STRING, 0x81, 0x01, 0xaa],
            &[TAG_OCTET_STRING, 0x82, 0x00, 0x01, 0xaa],
            &[TAG_OCTET_STRING, 0x80, 0x00, 0x00],
            &[0x00, 0x00],
            &[0x1f, 0x01, 0x00],
        ];
        for bad in bad_cases {
            assert_eq!(
                encode_refkey_set(&[(b"rk", RefKeyValue::Der(bad))]).err(),
                Some(EINVAL)
            );
        }
        Ok(())
    }

    #[test]
    fn duplicate_keys_rejected_in_encode_and_find() -> Result {
        // encode_refkey_set rejects empty keys and adjacent or non-adjacent duplicate keys.
        assert_eq!(
            encode_refkey_set(&[(b"", RefKeyValue::Integer(1))]).err(),
            Some(EINVAL)
        );
        assert_eq!(
            encode_refkey_set(&[
                (b"a", RefKeyValue::Integer(1)),
                (b"a", RefKeyValue::Integer(2)),
            ])
            .err(),
            Some(EINVAL)
        );
        assert_eq!(
            encode_refkey_set(&[
                (b"b", RefKeyValue::Integer(1)),
                (b"a", RefKeyValue::Integer(2)),
                (b"b", RefKeyValue::Integer(1)),
            ])
            .err(),
            Some(EINVAL)
        );

        // Distinct unsorted input encodes in canonical key order and decodes cleanly.
        let sorted = encode_refkey_set(&[
            (b"c", RefKeyValue::Integer(3)),
            (b"a", RefKeyValue::Integer(1)),
            (b"b", RefKeyValue::Integer(2)),
        ])?;
        assert_eq!(refkey_find(&sorted, b"a").and_then(integer_u32), Some(1));
        assert_eq!(refkey_find(&sorted, b"b").and_then(integer_u32), Some(2));
        assert_eq!(refkey_find(&sorted, b"c").and_then(integer_u32), Some(3));
        assert!(refkey_find(&sorted, b"d").is_none());
        assert!(refkey_find(&sorted, b"").is_none());

        let seq_a1 = build_seq(b"a", &[TAG_INTEGER, 0x01, 0x01])?;
        let seq_a2 = build_seq(b"a", &[TAG_INTEGER, 0x01, 0x02])?;
        let seq_b1 = build_seq(b"b", &[TAG_INTEGER, 0x01, 0x03])?;
        let seq_b2 = build_seq(b"b", &[TAG_INTEGER, 0x01, 0x04])?;
        let seq_c1 = build_seq(b"c", &[TAG_INTEGER, 0x01, 0x05])?;

        // Adjacent duplicate of matching key.
        let dup_match_adj = build_set(&[&seq_a1, &seq_a2])?;
        assert!(refkey_find(&dup_match_adj, b"a").is_none());

        // Non-adjacent duplicate of matching key.
        let dup_match_gap = build_set(&[&seq_a1, &seq_b1, &seq_a2])?;
        assert!(refkey_find(&dup_match_gap, b"a").is_none());
        assert!(refkey_find(&dup_match_gap, b"b").is_none());

        // Adjacent duplicate of non-matching key before or after the target key.
        let dup_before = build_set(&[&seq_a1, &seq_a2, &seq_b1])?;
        assert!(refkey_find(&dup_before, b"b").is_none());
        let dup_after = build_set(&[&seq_a1, &seq_b1, &seq_b2])?;
        assert!(refkey_find(&dup_after, b"a").is_none());

        // Non-adjacent duplicate of non-matching key in an unsorted SET.
        let dup_unsorted = build_set(&[&seq_b1, &seq_c1, &seq_a1, &seq_b2])?;
        assert!(refkey_find(&dup_unsorted, b"a").is_none());
        assert!(refkey_find(&dup_unsorted, b"c").is_none());

        // Unsorted SET with strictly distinct keys is still accepted.
        let unsorted_ok = build_set(&[&seq_c1, &seq_a1, &seq_b1])?;
        assert_eq!(
            refkey_find(&unsorted_ok, b"a").and_then(integer_u32),
            Some(1)
        );
        assert_eq!(
            refkey_find(&unsorted_ok, b"b").and_then(integer_u32),
            Some(3)
        );
        assert_eq!(
            refkey_find(&unsorted_ok, b"c").and_then(integer_u32),
            Some(5)
        );
        assert!(refkey_find(&unsorted_ok, b"z").is_none());
        Ok(())
    }

    #[test]
    fn refkey_find_rejects_malformed_entries_and_trailing_bytes() -> Result {
        let seq_a = build_seq(b"a", &[TAG_INTEGER, 0x01, 0x01])?;
        let seq_b = build_seq(b"b", &[TAG_INTEGER, 0x01, 0x02])?;

        // Trailing bytes after outer SET.
        let mut outer_tail = build_set(&[&seq_a])?;
        outer_tail.push(0x00, GFP_KERNEL)?;
        assert!(refkey_find(&outer_tail, b"a").is_none());

        // Corrupt trailing bytes inside SET after the matching entry.
        let mut inner_tail_body = KVec::new();
        inner_tail_body.extend_from_slice(&seq_a, GFP_KERNEL)?;
        inner_tail_body.extend_from_slice(&[0xff, 0xff], GFP_KERNEL)?;
        let inner_tail = build_tlv(TAG_SET, &inner_tail_body)?;
        assert!(refkey_find(&inner_tail, b"a").is_none());

        // Non-SEQUENCE member inside SET after matching entry.
        let non_seq = build_set(&[&seq_a, &[TAG_INTEGER, 0x01, 0x09]])?;
        assert!(refkey_find(&non_seq, b"a").is_none());

        // Empty key or non-UTF8 key in non-matching entry (before or after match).
        let empty_key_seq = build_seq(b"", &[TAG_INTEGER, 0x01, 0x09])?;
        assert!(refkey_find(&build_set(&[&empty_key_seq, &seq_a])?, b"a").is_none());
        assert!(refkey_find(&build_set(&[&seq_a, &empty_key_seq])?, b"a").is_none());

        let non_utf8_key_seq =
            build_seq_raw(&[TAG_OCTET_STRING, 0x01, b'x'], &[TAG_INTEGER, 0x01, 0x09])?;
        assert!(refkey_find(&build_set(&[&seq_a, &non_utf8_key_seq])?, b"a").is_none());

        // Missing value on non-matching entry (before or after match).
        let missing_val_seq = build_seq_raw(&[TAG_UTF8, 0x01, b'x'], &[])?;
        assert!(refkey_find(&build_set(&[&missing_val_seq, &seq_a])?, b"a").is_none());
        assert!(refkey_find(&build_set(&[&seq_a, &missing_val_seq])?, b"a").is_none());

        // Extra element in SEQUENCE on matching or non-matching entry.
        let extra_val_x = build_seq_raw(
            &[TAG_UTF8, 0x01, b'x'],
            &[TAG_INTEGER, 0x01, 0x01, TAG_INTEGER, 0x01, 0x02],
        )?;
        assert!(refkey_find(&build_set(&[&extra_val_x, &seq_a])?, b"x").is_none());
        assert!(refkey_find(&build_set(&[&extra_val_x, &seq_a])?, b"a").is_none());
        assert!(refkey_find(&build_set(&[&seq_a, &extra_val_x])?, b"a").is_none());

        // Truncated value TLV on non-matching entry.
        let trunc_val_x = build_seq_raw(&[TAG_UTF8, 0x01, b'x'], &[TAG_OCTET_STRING, 0x05, 0xaa])?;
        assert!(refkey_find(&build_set(&[&trunc_val_x, &seq_b])?, b"b").is_none());
        assert!(refkey_find(&build_set(&[&seq_b, &trunc_val_x])?, b"b").is_none());

        // Non-canonical value length on non-matching entry.
        let noncanon_val_x =
            build_seq_raw(&[TAG_UTF8, 0x01, b'x'], &[TAG_INTEGER, 0x81, 0x01, 0x05])?;
        assert!(refkey_find(&build_set(&[&noncanon_val_x, &seq_b])?, b"b").is_none());
        assert!(refkey_find(&build_set(&[&seq_b, &noncanon_val_x])?, b"b").is_none());
        Ok(())
    }

    #[test]
    fn integer_and_bool_encoding_and_decoding() -> Result {
        let blob = encode_refkey_set(&[
            (b"i0", RefKeyValue::Integer(0)),
            (b"i7f", RefKeyValue::Integer(0x7f)),
            (b"i80", RefKeyValue::Integer(0x80)),
            (b"i7fffffff", RefKeyValue::Integer(0x7fff_ffff)),
            (b"i80000000", RefKeyValue::Integer(0x8000_0000)),
            (b"imax", RefKeyValue::Integer(u32::MAX)),
            (b"bf", RefKeyValue::Bool(false)),
            (b"bt", RefKeyValue::Bool(true)),
            (b"s", RefKeyValue::Utf8(b"oc")),
        ])?;

        assert_eq!(refkey_find(&blob, b"i0").and_then(integer_u32), Some(0));
        assert_eq!(refkey_find(&blob, b"i7f").and_then(integer_u32), Some(0x7f));
        assert_eq!(refkey_find(&blob, b"i80").and_then(integer_u32), Some(0x80));
        assert_eq!(
            refkey_find(&blob, b"i7fffffff").and_then(integer_u32),
            Some(0x7fff_ffff)
        );
        assert_eq!(
            refkey_find(&blob, b"i80000000").and_then(integer_u32),
            Some(0x8000_0000)
        );
        assert_eq!(
            refkey_find(&blob, b"imax").and_then(integer_u32),
            Some(u32::MAX)
        );
        assert_eq!(
            refkey_find(&blob, b"bf"),
            Some(&[TAG_BOOLEAN, 0x01, 0x00][..])
        );
        assert_eq!(
            refkey_find(&blob, b"bt"),
            Some(&[TAG_BOOLEAN, 0x01, 0x01][..])
        );
        assert_eq!(
            refkey_find(&blob, b"s"),
            Some(&[TAG_UTF8, 0x02, b'o', b'c'][..])
        );

        // Signed negative decoding and non-minimal / out-of-range rejection.
        assert_eq!(integer_i32(&[TAG_INTEGER, 0x01, 0xff]), Some(-1));
        assert_eq!(integer_i32(&[TAG_INTEGER, 0x02, 0xfe, 0x0b]), Some(-501));
        assert_eq!(
            integer_i32(&[TAG_INTEGER, 0x04, 0x80, 0x00, 0x00, 0x00]),
            Some(i32::MIN)
        );
        assert!(integer_u32(&[TAG_INTEGER, 0x01, 0xff]).is_none());
        assert!(integer_i32(&[TAG_INTEGER, 0x05, 0x00, 0x80, 0x00, 0x00, 0x00]).is_none());
        assert!(integer_u32(&[TAG_INTEGER, 0x00]).is_none());
        assert!(integer_u32(&[TAG_INTEGER, 0x02, 0x00, 0x7f]).is_none());
        assert!(integer_i32(&[TAG_INTEGER, 0x02, 0xff, 0x80]).is_none());
        assert!(integer_u32(&[TAG_INTEGER, 0x06, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00]).is_none());
        Ok(())
    }

    #[test]
    fn presized_encode_and_wipe_vec_drop_clear_secrets() -> Result {
        use core::sync::atomic::Ordering;

        let secret_acmh = [0xA5u8; 32];
        let payload = [0x5Au8; 160];

        // Exact-size encoding: output length equals pre-allocated capacity,
        // so zero growth reallocations occur while encoding secret octets.
        let before_ok = WIPED_DROPS.load(Ordering::Relaxed);
        let blob = encode_refkey_set(&[
            (b"op", RefKeyValue::Utf8(b"oc")),
            (b"acmh", RefKeyValue::Octets(&secret_acmh)),
            (b"kcls", RefKeyValue::Integer(6)),
            (b"data", RefKeyValue::Octets(&payload)),
            (b"flag", RefKeyValue::Bool(true)),
        ])?;
        assert_eq!(blob.len(), blob.capacity());
        assert_eq!(
            refkey_find(&blob, b"acmh").and_then(octet_string_body),
            Some(secret_acmh.as_slice())
        );
        // `into_inner()` transferred the single buffer without leaving any
        // intermediate secret copies behind.
        assert_eq!(WIPED_DROPS.load(Ordering::Relaxed), before_ok);

        // Duplicate keys and MAX_SET overflow fail during pre-validation before
        // allocating/copying any secret payload into the output buffer.
        assert_eq!(
            encode_refkey_set(&[
                (b"acmh", RefKeyValue::Octets(&secret_acmh)),
                (b"acmh", RefKeyValue::Octets(&secret_acmh)),
            ]),
            Err(EINVAL)
        );
        let big = [0x33u8; MAX_ITEM];
        let mut many: KVec<(&[u8], RefKeyValue<'_>)> = KVec::new();
        let keys: [&[u8]; 17] = [
            b"k00", b"k01", b"k02", b"k03", b"k04", b"k05", b"k06", b"k07", b"k08", b"k09", b"k10",
            b"k11", b"k12", b"k13", b"k14", b"k15", b"k16",
        ];
        for k in keys {
            many.push((k, RefKeyValue::Octets(&big)), GFP_KERNEL)?;
        }
        assert_eq!(encode_refkey_set(&many), Err(EINVAL));

        // Dropping a populated WipeVec on an error path volatile-wipes every
        // byte before releasing the allocation.
        let before_err = WIPED_DROPS.load(Ordering::Relaxed);
        let err_res: Result<()> = (|| {
            let mut partial = WipeVec::with_capacity(64)?;
            let inner_len = validated_inner_len(b"acmh", RefKeyValue::Octets(&secret_acmh))?;
            write_member(
                &mut partial.buf,
                b"acmh",
                RefKeyValue::Octets(&secret_acmh),
                inner_len,
            )?;
            Err(EINVAL)
        })();
        assert_eq!(err_res, Err(EINVAL));
        assert_eq!(WIPED_DROPS.load(Ordering::Relaxed), before_err + 1);
        Ok(())
    }
}
