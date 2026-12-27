// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! ARM64 low level memory operations.
//!
//! This GPU uses CPU-side `tlbi` outer-shareable instructions to manage its TLBs.
//! Yes, really. Even though the VA address spaces are unrelated.
//!
//! Right now we pick our own ASIDs and don't coordinate with the CPU. This might result
//! in needless TLB shootdowns on the CPU side... TODO: fix this.

use core::arch::asm;
use core::cmp::min;
use core::sync::atomic::{AtomicBool, Ordering};

use crate::debug::*;
use crate::mmu;

type Asid = u8;

/// Invalidate ranges page by page (`mmu::UatQuirks::page_tlbi`): never range operations.
///
/// The setting is global because the invalidation helpers take no UAT. It assumes one GPU per
/// system: `Uat::new` sets it for that GPU before the GPU's first invalidation, and a second
/// UAT with another policy would change it for both.
static PAGE_TLBI: AtomicBool = AtomicBool::new(false);

/// Ranges above this many pages are invalidated by ASID in page mode.
const PAGE_TLBI_MAX_PAGES: usize = 2048;

/// Selects page-by-page range invalidation for the system's GPU ([`PAGE_TLBI`]).
pub(crate) fn set_page_tlbi(enabled: bool) {
    PAGE_TLBI.store(enabled, Ordering::Relaxed);
}

/// Upper half of the GPU VA space. It holds the kernel mappings, the only ones whose leaves are
/// global (nG clear), and `tlbi aside1os` leaves global entries cached. A range here is
/// invalidated by VA, which matches global entries whatever the ASID, or with `tlbi vmalle1os`.
const UAT_UPPER_HALF: usize = 1 << 63;

/// Whether `va` lies in the upper half, where leaves may be global.
pub(crate) fn may_be_global(va: usize) -> bool {
    va & UAT_UPPER_HALF != 0
}

/// Maximum number of 16 KiB UAT pages invalidated via multi-op range TLBI before falling back to
/// an ASID or global invalidation (covers the full 40-bit UAT half).
const TLBI_RANGE_OPS_MAX_PAGES: usize = 1 << 26;

#[derive(Debug, Copy, Clone, PartialEq, Eq)]
struct PageRange {
    start_pg: usize,
    pages: usize,
}

/// Computes the 16 KiB UAT page span covered by `[va, va + len)` without overflowing `usize`.
///
/// Returns `None` if `va + len` overflows `usize`.
#[inline(always)]
fn page_range(va: usize, len: usize) -> Option<PageRange> {
    if len == 0 {
        return Some(PageRange {
            start_pg: va >> mmu::UAT_PGBIT,
            pages: 0,
        });
    }
    let last = va.checked_add(len - 1)?;
    let start_pg = va >> mmu::UAT_PGBIT;
    let last_pg = last >> mmu::UAT_PGBIT;
    Some(PageRange {
        start_pg,
        pages: (last_pg - start_pg) + 1,
    })
}

/// Whether a non-empty [`PageRange`] touches the upper half, where leaves may be global.
#[inline(always)]
fn range_may_be_global(range: PageRange) -> bool {
    if range.pages == 0 {
        return false;
    }
    let start_va = range.start_pg << mmu::UAT_PGBIT;
    let last_va = (range.start_pg + (range.pages - 1)) << mmu::UAT_PGBIT;
    may_be_global(start_va) || may_be_global(last_va)
}

/// Whether a non-empty [`PageRange`] starts in the lower half and reaches into the upper half.
#[inline(always)]
fn range_crosses_half(range: PageRange) -> bool {
    if range.pages == 0 {
        return false;
    }
    let start_va = range.start_pg << mmu::UAT_PGBIT;
    let last_va = (range.start_pg + (range.pages - 1)) << mmu::UAT_PGBIT;
    !may_be_global(start_va) && may_be_global(last_va)
}

#[derive(Debug, Copy, Clone, PartialEq, Eq)]
enum PagesPlan {
    Noop,
    All,
    Asid,
    Pages { start_pg: usize, pages: usize },
}

#[inline(always)]
fn plan_tlbi_pages(va: usize, len: usize) -> PagesPlan {
    if len == 0 {
        return PagesPlan::Noop;
    }
    let Some(range) = page_range(va, len) else {
        // Overflow past `usize::MAX` necessarily spans the upper half.
        return PagesPlan::All;
    };
    if range.pages <= PAGE_TLBI_MAX_PAGES {
        PagesPlan::Pages {
            start_pg: range.start_pg,
            pages: range.pages,
        }
    } else if range_may_be_global(range) {
        PagesPlan::All
    } else {
        PagesPlan::Asid
    }
}

/// Invalidates `len` bytes at `va` one 16 KiB page at a time. Above [`PAGE_TLBI_MAX_PAGES`] (or
/// on address-space overflow), it invalidates the whole ASID instead, or every entry for an
/// upper-half range.
fn tlbi_pages(asid: Asid, va: usize, len: usize) {
    match plan_tlbi_pages(va, len) {
        PagesPlan::Noop => {}
        PagesPlan::All => tlbi_all(),
        PagesPlan::Asid => tlbi_asid(asid),
        PagesPlan::Pages { start_pg, pages } => {
            for offset in 0..pages {
                tlbi_page(asid, (start_pg + offset) << mmu::UAT_PGBIT);
            }
        }
    }
}

/// Releases pages the GL2 monitor still holds for cleared GPU mappings, if any are pending.
///
/// Every TLB invalidation helper below does this. An unmap that issues no invalidation, because
/// no context can have cached the mapping, must call it before its pages can be freed.
#[inline(always)]
pub(crate) fn tlbi_drain_gl2() {
    if !crate::pgtable::gl2_active() {
        return;
    }
    unsafe extern "C" {
        fn asahi_gl2_uat_drain_if_dirty();
    }
    // SAFETY: Called only when the inline GL2 UAT static key is enabled;
    // never called from the GPU submission path.
    unsafe {
        asahi_gl2_uat_drain_if_dirty();
    }
}

/// Invalidate the entire GPU TLB.
#[inline(always)]
pub(crate) fn tlbi_all() {
    // SAFETY: tlbi is always safe by definition
    unsafe {
        asm!(".arch armv8.4-a", "tlbi vmalle1os",);
    }
    tlbi_drain_gl2();
}

/// Invalidate all TLB entries for a given ASID.
#[inline(always)]
pub(crate) fn tlbi_asid(asid: Asid) {
    if debug_enabled(DebugFlags::ConservativeTlbi) {
        tlbi_all();
        sync();
        return;
    }

    // SAFETY: tlbi is always safe by definition
    unsafe {
        asm!(
            ".arch armv8.4-a",
            "tlbi aside1os, {x}",
            x = in(reg) (u64::from(asid) << 48)
        );
    }
    tlbi_drain_gl2();
}

/// Invalidate a single page for a given ASID.
#[inline(always)]
pub(crate) fn tlbi_page(asid: Asid, va: usize) {
    if debug_enabled(DebugFlags::ConservativeTlbi) {
        tlbi_all();
        sync();
        return;
    }

    let val: u64 = (u64::from(asid) << 48) | ((va as u64 >> 12) & 0xffffffffffc);
    // SAFETY: tlbi is always safe by definition
    unsafe {
        asm!(
            ".arch armv8.4-a",
            "tlbi vae1os, {x}",
            x = in(reg) val
        );
    }
    tlbi_drain_gl2();
}

/// Invalidate a range of pages for a given ASID.
#[inline(always)]
pub(crate) fn tlbi_range(asid: Asid, va: usize, len: usize) {
    if debug_enabled(DebugFlags::ConservativeTlbi) {
        tlbi_all();
        sync();
        return;
    }

    if len == 0 {
        return;
    }
    if PAGE_TLBI.load(Ordering::Relaxed) {
        tlbi_pages(asid, va, len);
        return;
    }
    tlbi_range_ops(asid, va, len);
}

#[derive(Debug, Copy, Clone, PartialEq, Eq)]
enum RangeOpsPlan {
    Noop,
    All,
    Asid,
    SinglePage(usize),
    Range { val: u64, base: u64, bits: u32 },
}

#[inline(always)]
fn plan_range_ops(asid: Asid, va: usize, len: usize) -> RangeOpsPlan {
    if len == 0 {
        return RangeOpsPlan::Noop;
    }

    let Some(range) = page_range(va, len) else {
        // Overflow past `usize::MAX` necessarily spans the upper half.
        return RangeOpsPlan::All;
    };

    if range.pages == 1 {
        return RangeOpsPlan::SinglePage(range.start_pg << mmu::UAT_PGBIT);
    }

    if range_crosses_half(range) {
        // A single `tlbi rvae1os` sequence cannot span the lower-to-upper VA half boundary.
        return RangeOpsPlan::All;
    }

    if range.pages > TLBI_RANGE_OPS_MAX_PAGES {
        return if range_may_be_global(range) {
            RangeOpsPlan::All
        } else {
            RangeOpsPlan::Asid
        };
    }

    // Page count is always in units of 2
    let num = ((range.pages + 1) >> 1) as u64;
    // base: 5 bits
    // exp: 2 bits
    // pages = (base + 1) << (5 * exp + 1)
    // 0:00000 ->                     2 pages = 2 << 0
    // 0:11111 ->                32 * 2 pages = 2 << 5
    // 1:00000 ->            1 * 32 * 2 pages = 2 << 5
    // 1:11111 ->           32 * 32 * 2 pages = 2 << 10
    // 2:00000 ->       1 * 32 * 32 * 2 pages = 2 << 10
    // 2:11111 ->      32 * 32 * 32 * 2 pages = 2 << 15
    // 3:00000 ->  1 * 32 * 32 * 32 * 2 pages = 2 << 15
    // 3:11111 -> 32 * 32 * 32 * 32 * 2 pages = 2 << 20
    let exp = min(3, (64 - num.leading_zeros()) / 5);
    let bits = 5 * exp;
    let base = (num + (1 << bits) - 1) >> bits;
    let val: u64 = (u64::from(asid) << 48)
        | (TLBI_TG_16K << 46)
        | (u64::from(exp) << 44)
        | ((range.start_pg as u64) & TLBI_RANGE_BADDR_MASK);

    RangeOpsPlan::Range { val, base, bits }
}

/// Invalidates `len` bytes at `va` with as many range operations as the range needs.
#[inline(always)]
fn tlbi_range_ops(asid: Asid, va: usize, len: usize) {
    let (mut val, mut base, bits) = match plan_range_ops(asid, va, len) {
        RangeOpsPlan::Noop => return,
        RangeOpsPlan::All => {
            tlbi_all();
            return;
        }
        RangeOpsPlan::Asid => {
            tlbi_asid(asid);
            return;
        }
        RangeOpsPlan::SinglePage(page_va) => {
            tlbi_page(asid, page_va);
            return;
        }
        RangeOpsPlan::Range { val, base, bits } => (val, base, bits),
    };

    while base > 32 {
        // SAFETY: tlbi is always safe by definition
        unsafe {
            asm!(
                ".arch armv8.4-a",
                "tlbi rvae1os, {x}",
                x = in(reg) val | (31 << 39)
            );
        }
        base -= 32;
        // Each full operation covers 32 units of 2 << bits GPU granules.
        // Advance only the base-address field, preserving the ASID and scale.
        let next = (val & TLBI_RANGE_BADDR_MASK) + (32u64 << (bits + 1));
        val = (val & !TLBI_RANGE_BADDR_MASK) | (next & TLBI_RANGE_BADDR_MASK);
    }

    // SAFETY: tlbi is always safe by definition
    unsafe {
        asm!(
            ".arch armv8.4-a",
            "tlbi rvae1os, {x}",
            x = in(reg) val | ((base - 1) << 39)
        );
    }
    tlbi_drain_gl2();
}

/// Range length from which [`tlbi_range_or_asid`] invalidates the whole ASID.
const TLBI_RANGE_MAX: usize = 0x200_0000;
/// Range length from which [`tlbi_range_or_asid`] counts in 1 MiB units (scale 1) instead of
/// 32 KiB units (scale 0).
const TLBI_RANGE_SCALE1_MIN: usize = 0x10_0000;
/// Translation granule field value for 16 KiB pages.
const TLBI_TG_16K: u64 = 2;
/// Base address field of a range TLBI operand, bits 36:0. Bits 38:37 hold the TTL hint.
const TLBI_RANGE_BADDR_MASK: u64 = (1 << 37) - 1;

#[derive(Debug, Copy, Clone, PartialEq, Eq)]
enum RangeOrAsidPlan {
    Noop,
    All,
    Asid,
    RangeOps,
    SinglePage(usize),
    SingleRange(u64),
}

#[inline(always)]
fn plan_range_or_asid(asid: Asid, va: usize, len: usize) -> RangeOrAsidPlan {
    if len == 0 {
        return RangeOrAsidPlan::Noop;
    }

    let Some(range) = page_range(va, len) else {
        // Overflow past `usize::MAX` necessarily spans the upper half.
        return RangeOrAsidPlan::All;
    };

    let Some(aligned_len) = range.pages.checked_mul(mmu::UAT_PGSZ) else {
        // Only occurs when `range.pages >= (1 << 50)`, spanning the full VA space.
        return RangeOrAsidPlan::All;
    };

    if range_crosses_half(range) {
        return RangeOrAsidPlan::All;
    }

    if va == 0 || aligned_len >= TLBI_RANGE_MAX {
        return if range_may_be_global(range) {
            RangeOrAsidPlan::RangeOps
        } else {
            RangeOrAsidPlan::Asid
        };
    }

    if range.pages == 1 {
        return RangeOrAsidPlan::SinglePage(range.start_pg << mmu::UAT_PGBIT);
    }

    // The range covers (NUM + 1) << (5 * SCALE + 1) granules of 16 KiB.
    let (scale, unit_shift) = if aligned_len >= TLBI_RANGE_SCALE1_MIN {
        (1u64, 20)
    } else {
        (0u64, 15)
    };
    let num = ((aligned_len - 1) >> unit_shift) as u64;

    let val = (u64::from(asid) << 48)
        | (TLBI_TG_16K << 46)
        | (scale << 44)
        | (num << 39)
        | ((range.start_pg as u64) & TLBI_RANGE_BADDR_MASK);

    RangeOrAsidPlan::SingleRange(val)
}

/// Invalidate a range of pages for a given ASID with a single range operation.
///
/// Unlike [`tlbi_range`], which issues as many range operations as needed, this invalidates
/// ranges that do not fit one operation (and ranges starting at VA 0) by ASID. Upper-half ranges
/// that do not fit one operation still take range operations, as their leaves may be global.
/// Single 16 KiB UAT pages use a page operation.
#[inline(always)]
pub(crate) fn tlbi_range_or_asid(asid: Asid, va: usize, len: usize) {
    if debug_enabled(DebugFlags::ConservativeTlbi) {
        tlbi_all();
        sync();
        return;
    }

    if len == 0 {
        return;
    }
    if PAGE_TLBI.load(Ordering::Relaxed) {
        tlbi_pages(asid, va, len);
        return;
    }

    match plan_range_or_asid(asid, va, len) {
        RangeOrAsidPlan::Noop => {}
        RangeOrAsidPlan::All => tlbi_all(),
        RangeOrAsidPlan::Asid => tlbi_asid(asid),
        RangeOrAsidPlan::RangeOps => tlbi_range_ops(asid, va, len),
        RangeOrAsidPlan::SinglePage(page_va) => tlbi_page(asid, page_va),
        RangeOrAsidPlan::SingleRange(val) => {
            // SAFETY: tlbi is always safe by definition
            unsafe {
                asm!(
                    ".arch armv8.4-a",
                    "tlbi rvae1os, {x}",
                    x = in(reg) val
                );
            }
        }
    }
    tlbi_drain_gl2();
}

/// Issue a memory barrier (`dsb sy`).
#[inline(always)]
pub(crate) fn sync() {
    // SAFETY: Barriers are always safe
    unsafe {
        asm!("dsb sy");
    }
}

#[kernel::macros::kunit_tests(asahi_mem_tlbi)]
mod tests {
    use super::*;

    fn decode_range_op(val: u64) -> (u8, u64, u64, u64, u64) {
        let asid = ((val >> 48) & 0xff) as u8;
        let tg = (val >> 46) & 0x3;
        let scale = (val >> 44) & 0x3;
        let num = (val >> 39) & 0x1f;
        let baddr = val & TLBI_RANGE_BADDR_MASK;
        (asid, tg, scale, num, baddr)
    }

    fn covered_pages(scale: u64, num: u64) -> usize {
        ((num as usize) + 1) << (5 * (scale as usize) + 1)
    }

    #[test]
    fn page_range_handles_alignment_straddles_and_top_of_va() {
        assert_eq!(
            page_range(0x10000, 0),
            Some(PageRange {
                start_pg: 4,
                pages: 0,
            })
        );
        assert_eq!(
            page_range(0x10000, mmu::UAT_PGSZ),
            Some(PageRange {
                start_pg: 4,
                pages: 1,
            })
        );
        assert_eq!(
            page_range(0x11000, 0x2000),
            Some(PageRange {
                start_pg: 4,
                pages: 1,
            })
        );
        // Unaligned len <= 16 KiB straddling a page boundary spans 2 pages.
        assert_eq!(
            page_range(0x13000, 0x2000),
            Some(PageRange {
                start_pg: 4,
                pages: 2,
            })
        );
        // va=0x12000, len=0x8000 spans [0x10000, 0x14000, 0x18000] (3 pages).
        assert_eq!(
            page_range(0x12000, 0x8000),
            Some(PageRange {
                start_pg: 4,
                pages: 3,
            })
        );
        // Top-most 16 KiB page in upper half fits without overflowing usize.
        let top_page = usize::MAX - mmu::UAT_PGMSK;
        assert_eq!(
            page_range(top_page, mmu::UAT_PGSZ),
            Some(PageRange {
                start_pg: top_page >> mmu::UAT_PGBIT,
                pages: 1,
            })
        );
        assert_eq!(page_range(top_page, mmu::UAT_PGSZ + 1), None);
        assert_eq!(page_range(usize::MAX, 2), None);
    }

    #[test]
    fn range_or_asid_unaligned_straddles_cover_every_page() {
        assert_eq!(plan_range_or_asid(3, 0x10000, 0), RangeOrAsidPlan::Noop);
        assert_eq!(
            plan_range_or_asid(3, 0x11000, 0x2000),
            RangeOrAsidPlan::SinglePage(0x10000)
        );

        // Unaligned 2-page straddle with len <= 16 KiB must NOT collapse to SinglePage.
        match plan_range_or_asid(5, 0x13000, 0x2000) {
            RangeOrAsidPlan::SingleRange(val) => {
                let (asid, tg, scale, num, baddr) = decode_range_op(val);
                assert_eq!(asid, 5);
                assert_eq!(tg, TLBI_TG_16K);
                assert_eq!(scale, 0);
                assert_eq!(num, 0);
                assert_eq!(baddr, 4);
                assert!(covered_pages(scale, num) >= 2);
            }
            other => panic!("expected SingleRange for 2-page straddle, got {:?}", other),
        }

        // va=0x12000, len=0x8000 spans 3 pages -> must cover >= 3 pages (num=1 -> 4 pages).
        match plan_range_or_asid(7, 0x12000, 0x8000) {
            RangeOrAsidPlan::SingleRange(val) => {
                let (asid, tg, scale, num, baddr) = decode_range_op(val);
                assert_eq!(asid, 7);
                assert_eq!(tg, TLBI_TG_16K);
                assert_eq!(scale, 0);
                assert_eq!(num, 1);
                assert_eq!(baddr, 4);
                assert!(covered_pages(scale, num) >= 3);
            }
            other => panic!("expected SingleRange for 3-page straddle, got {:?}", other),
        }

        // Unaligned range whose aligned span reaches TLBI_RANGE_MAX must fall back
        // instead of overflowing the 5-bit NUM field into SCALE.
        assert_eq!(
            plan_range_or_asid(9, 0x12000, TLBI_RANGE_MAX - 0x1000),
            RangeOrAsidPlan::Asid
        );
        assert_eq!(
            plan_range_or_asid(9, UAT_UPPER_HALF | 0x12000, TLBI_RANGE_MAX - 0x1000),
            RangeOrAsidPlan::RangeOps
        );
    }

    #[test]
    fn overflow_falls_back_safely_for_pages_and_range_ops() {
        let top_page = usize::MAX - mmu::UAT_PGMSK;

        // Exact top-of-VA single page succeeds without overflow or global flush.
        assert_eq!(
            plan_tlbi_pages(top_page, mmu::UAT_PGSZ),
            PagesPlan::Pages {
                start_pg: top_page >> mmu::UAT_PGBIT,
                pages: 1,
            }
        );
        assert_eq!(
            plan_range_ops(2, top_page, mmu::UAT_PGSZ),
            RangeOpsPlan::SinglePage(top_page)
        );
        assert_eq!(
            plan_range_or_asid(2, top_page, mmu::UAT_PGSZ),
            RangeOrAsidPlan::SinglePage(top_page)
        );

        // Overflowing va + len in upper half falls back to global tlbi_all().
        assert_eq!(plan_tlbi_pages(top_page, mmu::UAT_PGSZ + 1), PagesPlan::All);
        assert_eq!(
            plan_range_ops(2, top_page, mmu::UAT_PGSZ + 1),
            RangeOpsPlan::All
        );
        assert_eq!(
            plan_range_or_asid(2, top_page, mmu::UAT_PGSZ + 1),
            RangeOrAsidPlan::All
        );

        // Overflowing va + len from the lower half spans across the entire upper half
        // and must fall back to global tlbi_all(), never ASID-only invalidation.
        assert_eq!(plan_tlbi_pages(0x10000, usize::MAX), PagesPlan::All);
        assert_eq!(plan_range_ops(2, 0x10000, usize::MAX), RangeOpsPlan::All);
        assert_eq!(
            plan_range_or_asid(2, 0x10000, usize::MAX),
            RangeOrAsidPlan::All
        );

        // Oversized pure lower-half ranges still use ASID invalidation.
        assert_eq!(
            plan_tlbi_pages(0x10000, (PAGE_TLBI_MAX_PAGES + 1) * mmu::UAT_PGSZ),
            PagesPlan::Asid
        );
        assert_eq!(
            plan_range_ops(2, 0x10000, (TLBI_RANGE_OPS_MAX_PAGES + 1) * mmu::UAT_PGSZ),
            RangeOpsPlan::Asid
        );
    }

    #[test]
    fn full_va_wrap_and_cross_half_ranges_invalidate_globally() {
        // Unaligned full-space range has `pages == 1 << 50`; `checked_shl(14)` wrapped to
        // `Some(0)` and panicked on `aligned_len - 1`, whereas `checked_mul(UAT_PGSZ)` returns
        // `None` and falls back to `All`.
        let full_va = 0x1000;
        let full_len = usize::MAX - full_va + 1;
        assert_eq!(
            page_range(full_va, full_len),
            Some(PageRange {
                start_pg: 0,
                pages: 1usize << (usize::BITS - mmu::UAT_PGBIT as u32),
            })
        );
        assert_eq!(plan_tlbi_pages(full_va, full_len), PagesPlan::All);
        assert_eq!(plan_range_ops(4, full_va, full_len), RangeOpsPlan::All);
        assert_eq!(
            plan_range_or_asid(4, full_va, full_len),
            RangeOrAsidPlan::All
        );

        // Cross-half ranges starting below UAT_UPPER_HALF and ending in the upper half must
        // invalidate global entries instead of falling back to ASID-only invalidation.
        let cross_va = UAT_UPPER_HALF - mmu::UAT_PGSZ;
        assert_eq!(
            plan_tlbi_pages(cross_va, (PAGE_TLBI_MAX_PAGES + 1) * mmu::UAT_PGSZ),
            PagesPlan::All
        );
        assert_eq!(
            plan_range_ops(4, cross_va, 2 * mmu::UAT_PGSZ),
            RangeOpsPlan::All
        );
        assert_eq!(
            plan_range_ops(4, cross_va, TLBI_RANGE_MAX),
            RangeOpsPlan::All
        );
        assert_eq!(
            plan_range_or_asid(4, cross_va, 2 * mmu::UAT_PGSZ),
            RangeOrAsidPlan::All
        );
        assert_eq!(
            plan_range_or_asid(4, cross_va, TLBI_RANGE_MAX),
            RangeOrAsidPlan::All
        );
        // Small cross-half in page mode emits exact per-page VAs covering both halves.
        assert_eq!(
            plan_tlbi_pages(cross_va, 2 * mmu::UAT_PGSZ),
            PagesPlan::Pages {
                start_pg: cross_va >> mmu::UAT_PGBIT,
                pages: 2,
            }
        );
    }
}
