// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Miscellaneous utility functions

use core::ops::{
    Add,
    BitAnd,
    Div,
    Not,
    Sub, //
};
use kernel::prelude::*;

/// Aligns an integer type to a power of two.
pub(crate) fn align<T>(a: T, b: T) -> T
where
    T: Copy
        + Default
        + BitAnd<Output = T>
        + Not<Output = T>
        + Add<Output = T>
        + Sub<Output = T>
        + Div<Output = T>
        + core::cmp::PartialEq,
{
    let def: T = Default::default();
    #[allow(clippy::eq_op)]
    let one: T = !def / !def;

    assert!(b != def && (b & (b - one)) == def);

    let mask = b - one;
    (a + mask) & !mask
}

/// Aligns an integer type down to a power of two.
pub(crate) fn align_down<T>(a: T, b: T) -> T
where
    T: Copy
        + Default
        + BitAnd<Output = T>
        + Not<Output = T>
        + Sub<Output = T>
        + Div<Output = T>
        + core::cmp::PartialEq,
{
    let def: T = Default::default();
    #[allow(clippy::eq_op)]
    let one: T = !def / !def;

    assert!(b != def && (b & (b - one)) == def);

    a & !(b - one)
}

pub(crate) trait RangeExt<T> {
    fn overlaps(&self, other: Self) -> bool;
    fn is_superset(&self, other: Self) -> bool;
    // fn len(&self) -> usize;
    fn range(&self) -> T;
}

impl<T: PartialOrd<T> + Default + Copy + Sub<Output = T>> RangeExt<T> for core::ops::Range<T>
where
    usize: core::convert::TryFrom<T>,
    <usize as core::convert::TryFrom<T>>::Error: core::fmt::Debug,
{
    fn overlaps(&self, other: Self) -> bool {
        !(self.is_empty() || other.is_empty() || self.end <= other.start || other.end <= self.start)
    }
    fn is_superset(&self, other: Self) -> bool {
        !self.is_empty()
            && other.start <= other.end
            && other.start >= self.start
            && other.end <= self.end
    }
    fn range(&self) -> T {
        if self.is_empty() {
            Default::default()
        } else {
            self.end - self.start
        }
    }
    // fn len(&self) -> usize {
    //     self.range().try_into().unwrap()
    // }
}

pub(crate) fn gcd(in_n: u64, in_m: u64) -> u64 {
    let mut n = in_n;
    let mut m = in_m;

    while n != 0 {
        let remainder = m % n;
        m = n;
        n = remainder;
    }

    m
}

// Keep the KUnit test module ahead of `AnyBitPattern` so host selftests that
// slice `AnyBitPattern`..EOF from this file compile cleanly without KUnit macros.
#[kernel::macros::kunit_tests(asahi_util)]
mod tests {
    use super::*;

    #[repr(C)]
    #[derive(Default, Copy, Clone)]
    struct Pair {
        first: u32,
        second: u32,
    }

    // SAFETY: `Pair` consists solely of two `u32` fields with no padding.
    unsafe impl AnyBitPattern for Pair {}
    // SAFETY: All bit patterns are valid for `u32` and it has no padding.
    unsafe impl AnyBitPattern for u32 {}

    #[test]
    fn align_and_align_down_handle_top_block_and_unit_alignment() {
        assert_eq!(align(0u64, 0x4000), 0);
        assert_eq!(align(1u64, 0x4000), 0x4000);
        assert_eq!(align(0x4000u64, 0x4000), 0x4000);
        assert_eq!(align(u64::MAX & !0x3fff, 0x4000), u64::MAX & !0x3fff);
        assert_eq!(align(u64::MAX, 1u64), u64::MAX);
        assert_eq!(align(u32::MAX & !0xfff, 0x1000), u32::MAX & !0xfff);

        assert_eq!(align_down(u64::MAX, 0x4000), u64::MAX & !0x3fff);
        assert_eq!(align_down(u64::MAX, 1u64), u64::MAX);
        assert_eq!(align_down(0x4001usize, 0x4000), 0x4000);
    }

    #[test]
    fn is_superset_rejects_inverted_and_out_of_bounds_empty_ranges() {
        let outer = 0x1000u64..0x2000u64;

        assert!(outer.is_superset(0x1000..0x2000));
        assert!(outer.is_superset(0x1200..0x1800));
        assert!(outer.is_superset(0x1000..0x1000));
        assert!(outer.is_superset(0x1500..0x1500));
        assert!(outer.is_superset(0x2000..0x2000));

        assert!(!outer.is_superset(0xdead_0000..0x0));
        assert!(!outer.is_superset(0x1800..0x1200));
        assert!(!outer.is_superset(0xffff_0000..0xffff_0000));
        assert!(!outer.is_superset(0..0));
        assert!(!outer.is_superset(0x2001..0x2001));
        assert!(!outer.is_superset(0x0800..0x1800));
        assert!(!outer.is_superset(0x1800..0x2800));
        assert!(!(0x1000u64..0x1000).is_superset(0x1000..0x1000));
        assert!(!(0x2000u64..0x1000).is_superset(0x1000..0x1000));
    }

    #[test]
    fn reader_skip_saturates_without_overflow_or_wrap() {
        let raw = [1u8, 2, 3, 4, 5, 6, 7, 8];
        let mut reader = Reader::new(&raw);

        reader.skip(4);
        assert_eq!(
            reader.read::<u32>().unwrap(),
            u32::from_le_bytes([5, 6, 7, 8])
        );
        assert!(reader.is_empty());

        reader.rewind();
        reader.skip(usize::MAX);
        assert!(reader.is_empty());
        assert!(reader.read::<u32>().is_err());

        reader.skip(16);
        assert!(reader.is_empty());
        assert!(reader.read_up_to::<u32>(0).is_err());

        reader.rewind();
        assert_eq!(
            reader.read::<u32>().unwrap(),
            u32::from_le_bytes([1, 2, 3, 4])
        );
    }

    #[test]
    fn read_supported_accepts_zero_unsupported_fields_and_tail() {
        let raw = [5, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 6, 0, 0, 0];
        let mut reader = Reader::new(&raw);
        let pair: Pair = reader.read_supported(12, 4).unwrap();
        assert_eq!(pair.first, 5);
        assert_eq!(pair.second, 0);
        assert_eq!(reader.read::<u32>().unwrap(), 6);
        assert!(reader.is_empty());
    }

    #[test]
    fn read_supported_accepts_a_record_shorter_than_the_supported_part() {
        let raw = [7, 0];
        let mut reader = Reader::new(&raw);
        let pair: Pair = reader.read_supported(2, 4).unwrap();
        assert_eq!(pair.first, 7);
        assert_eq!(pair.second, 0);
        assert!(reader.is_empty());
    }

    #[test]
    fn read_supported_rejects_an_unsupported_field() {
        let raw = [1, 0, 0, 0, 0, 1, 0, 0];
        let mut reader = Reader::new(&raw);
        assert!(reader.read_supported::<Pair>(8, 4).is_err());
    }

    #[test]
    fn read_supported_rejects_a_nonzero_tail_beyond_the_type() {
        let raw = [1, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0x80];
        let mut reader = Reader::new(&raw);
        assert!(reader.read_supported::<Pair>(12, 8).is_err());
        let mut reader = Reader::new(&raw);
        let pair: Pair = reader.read_supported(8, 8).unwrap();
        assert_eq!(pair.second, 2);
    }

    #[test]
    fn read_supported_rejects_a_truncated_record() {
        let raw = [1, 0, 0, 0];
        let mut reader = Reader::new(&raw);
        assert!(reader.read_supported::<Pair>(8, 8).is_err());
    }
}

/// A value that can be populated from an untrusted byte record.
///
/// # Safety
///
/// Every bit pattern must be valid for Self. Its byte representation must
/// contain no uninitialized bytes (including padding) when produced by Default,
/// since Reader temporarily views that storage as a byte slice.
pub(crate) unsafe trait AnyBitPattern: Default + Sized + Copy + 'static {}

pub(crate) struct Reader<'a> {
    buffer: &'a [u8],
    offset: usize,
}

impl<'a> Reader<'a> {
    pub(crate) fn new(buffer: &'a [u8]) -> Self {
        Reader { buffer, offset: 0 }
    }

    pub(crate) fn read_up_to<T: AnyBitPattern>(&mut self, declared_size: usize) -> Result<T> {
        let mut obj: T = Default::default();
        let size: usize = core::mem::size_of::<T>().min(declared_size);
        let end = self.offset.checked_add(declared_size).ok_or(EINVAL)?;
        let range = self.offset..end;
        let src = self.buffer.get(range).ok_or(EINVAL)?;

        // SAFETY: The output pointer is valid, and the size does not exceed
        // the type size, and all bit patterns are valid.
        let dst = unsafe {
            core::slice::from_raw_parts_mut(core::ptr::from_mut(&mut obj).cast::<u8>(), size)
        };

        dst.copy_from_slice(&src[..size]);
        self.offset = end;
        Ok(obj)
    }

    /// Reads a record like [`Self::read_up_to`], for a path that implements only the first
    /// `supported` bytes of `T`. Any nonzero byte of the declared record from `supported` on,
    /// whether in a field this path does not implement or in a tail beyond `T`, fails with
    /// `EINVAL` instead of being ignored.
    pub(crate) fn read_supported<T: AnyBitPattern>(
        &mut self,
        declared_size: usize,
        supported: usize,
    ) -> Result<T> {
        let end = self.offset.checked_add(declared_size).ok_or(EINVAL)?;
        let record = self.buffer.get(self.offset..end).ok_or(EINVAL)?;
        if record.iter().skip(supported).any(|byte| *byte != 0) {
            return Err(EINVAL);
        }
        self.read_up_to(declared_size)
    }

    pub(crate) fn read<T: Default + AnyBitPattern>(&mut self) -> Result<T> {
        self.read_up_to(core::mem::size_of::<T>())
    }

    pub(crate) fn is_empty(&self) -> bool {
        self.offset >= self.buffer.len()
    }

    pub(crate) fn skip(&mut self, size: usize) {
        self.offset = self.offset.saturating_add(size);
    }

    pub(crate) fn rewind(&mut self) {
        self.offset = 0
    }
}
