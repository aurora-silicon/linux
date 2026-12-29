// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests for VM_BIND batching, Classic SCS mappings, and VM drop.

use super::*;

#[kernel::macros::kunit_tests(aurora_vm_bind_batch)]
mod tests {
    use super::{
        coalesce_va_ranges, downgrade_cached_range_spans, next_disjoint_run, reclaim_bind_batch_pt,
        tlbi_bind_batch, BindBreaks, Mappings, TlbiSpans, VmMapping, DISJOINT_RUN_UNORDERED_CAP,
        MAX_COALESCED_TLBI_RANGES,
    };
    use crate::chip::PAGE_SIZE;
    use crate::uat::{
        encode_user_pte, PgTable, Uat, CONST_SCRATCH, CONST_ZERO, L1_SHIFT, L2_SHIFT,
        PTE_ADDR_MASK,
    };
    use core::sync::atomic::Ordering;
    use kernel::prelude::*;
    use kernel::uapi;

    const PG: u64 = PAGE_SIZE as u64;
    const VM_RO: u32 = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ;
    const VM_RW: u32 = VM_RO | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;

    fn make_op(op: u32, va: u64, size: u64) -> uapi::drm_aurora_vm_bind_op {
        uapi::drm_aurora_vm_bind_op {
            op,
            prot: VM_RW,
            va,
            size,
            ..Default::default()
        }
    }

    #[test]
    fn test_coalesce_va_ranges() {
        let mut out = [(0u64, 0u64); MAX_COALESCED_TLBI_RANGES];

        /* Empty and all-zero-size inputs produce zero spans. */
        assert_eq!(coalesce_va_ranges([], &mut out), 0);
        assert_eq!(
            coalesce_va_ranges([(0x10_0000_0000, 0), (0x20_0000_0000, 0)], &mut out),
            0
        );

        /* Single range. */
        assert_eq!(coalesce_va_ranges([(0x1_0000_0000, 2 * PG)], &mut out), 1);
        assert_eq!(out[0], (0x1_0000_0000, 0x1_0000_0000 + 2 * PG));

        /* 16 adjacent pages coalesce into 1 span. */
        let base = 0x10_0000_0000u64;
        let adj: [(u64, u64); 16] = core::array::from_fn(|i| (base + (i as u64) * PG, PG));
        assert_eq!(coalesce_va_ranges(adj, &mut out), 1);
        assert_eq!(out[0], (base, base + 16 * PG));

        /* Unsorted / reverse adjacent ranges coalesce into 1 span. */
        let rev: [(u64, u64); 16] =
            core::array::from_fn(|i| (base + ((15 - i) as u64) * PG, PG));
        assert_eq!(coalesce_va_ranges(rev, &mut out), 1);
        assert_eq!(out[0], (base, base + 16 * PG));

        /* Overlapping ranges merge into one span. */
        let ov = [
            (base + 2 * PG, 3 * PG),
            (base, 3 * PG),
            (base + 4 * PG, 2 * PG),
        ];
        assert_eq!(coalesce_va_ranges(ov, &mut out), 1);
        assert_eq!(out[0], (base, base + 6 * PG));

        /* Nested / contained ranges (outer first, shorter-first same start, longer-first same start). */
        let nested = [
            (base, 8 * PG),
            (base + 2 * PG, 2 * PG),
            (base, 3 * PG),
            (base, 10 * PG),
            (base, PG),
        ];
        assert_eq!(coalesce_va_ranges(nested, &mut out), 1);
        assert_eq!(out[0], (base, base + 10 * PG));

        /* Duplicate ranges collapse to 1 span. */
        let dups = [(base, 4 * PG), (base, 4 * PG), (base, 4 * PG)];
        assert_eq!(coalesce_va_ranges(dups, &mut out), 1);
        assert_eq!(out[0], (base, base + 4 * PG));

        /* Disjoint ranges stay separate and sorted; zero-size entries are skipped. */
        let disjoint = [
            (base + 10 * PG, PG),
            (base + 5 * PG, 0),
            (base, 2 * PG),
            (base + 4 * PG, PG),
            (base + 5 * PG, PG),
        ];
        assert_eq!(coalesce_va_ranges(disjoint, &mut out), 3);
        assert_eq!(
            &out[..3],
            &[
                (base, base + 2 * PG),
                (base + 4 * PG, base + 6 * PG),
                (base + 10 * PG, base + 11 * PG),
            ]
        );

        /* u64::MAX saturating boundary: saturating intervals merge cleanly; (u64::MAX, >0) is skipped. */
        let sat = [
            (u64::MAX, PG),
            (u64::MAX - PG, 2 * PG),
            (u64::MAX - 2 * PG, PG),
        ];
        assert_eq!(coalesce_va_ranges(sat, &mut out), 1);
        assert_eq!(out[0], (u64::MAX - 2 * PG, u64::MAX));
        assert_eq!(coalesce_va_ranges([(u64::MAX, PG)], &mut out), 0);
    }

    #[test]
    fn test_bind_batch_tlbi_coalescing() -> Result {
        let spec = crate::chip::lookup_by_id(0x6041).ok_or(ENODEV)?;
        let uat = Uat::new(core::ptr::null_mut(), spec)?;
        let base = 0x10_0000_0000u64;
        let op_zero = uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO;

        /* 16 adjacent sparse-bind ops coalesce into a single range TLBI under 1 barrier pair. */
        let mut adj_ops = KVec::with_capacity(64, GFP_KERNEL)?;
        for i in 0..16u64 {
            adj_ops.push((make_op(op_zero, base + i * PG, PG), None), GFP_KERNEL)?;
        }
        let (c0, a0, b0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
            uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &adj_ops, 16, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 1);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 0);
        assert_eq!(uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        /* 64 adjacent ops (> MAX_COALESCED_TLBI_RANGES) still coalesce online into 1 range TLBI
         * with zero ASID flushes. */
        for i in 16..64u64 {
            adj_ops.push((make_op(op_zero, base + i * PG, PG), None), GFP_KERNEL)?;
        }
        let (c0, a0, b0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
            uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &adj_ops, 64, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 1);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 0);
        assert_eq!(uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        /* Two disjoint runs of 8 adjacent ops issue 2 range TLBIs under ONE barrier pair. */
        let mut split_ops = KVec::with_capacity(16, GFP_KERNEL)?;
        for i in 0..16u64 {
            let va = if i < 8 {
                base + i * PG
            } else {
                base + 64 * PG + (i - 8) * PG
            };
            split_ops.push((make_op(op_zero, va, PG), None), GFP_KERNEL)?;
        }
        let (c0, a0, b0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
            uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &split_ops, 16, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 2);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 0);
        assert_eq!(uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        /* 256 sparse-tile ops across 16 disjoint rows (16 adjacent 64 KiB tiles/row = 1024 pages)
         * coalesce to 16 range TLBIs under ONE barrier pair with zero ASID flushes. */
        let mut tiled_ops = KVec::with_capacity(256, GFP_KERNEL)?;
        for row in 0..16u64 {
            let row_base = base + row * 256 * PG;
            for col in 0..16u64 {
                let op = make_op(op_zero, row_base + col * 4 * PG, 4 * PG);
                tiled_ops.push((op, None), GFP_KERNEL)?;
            }
        }
        let (c0, a0, b0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
            uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &tiled_ops, 1024, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 16);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 0);
        assert_eq!(uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        /* Unbound VM (asid == 0) skips TLBI completely. */
        let before = uat.tlbi_count.load(Ordering::Relaxed);
        tlbi_bind_batch(&uat, 0, &split_ops, 16, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - before, 0);

        /* Reclaimed L2, >2048 pages, or >MAX_COALESCED_TLBI_RANGES disjoint spans fall back to
         * one ASID TLBI. */
        let (c0, a0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &split_ops, 16, true);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 1);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 1);

        let (c0, a0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &split_ops, 2049, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 1);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 1);

        let mut many_disjoint = KVec::with_capacity(MAX_COALESCED_TLBI_RANGES + 1, GFP_KERNEL)?;
        for i in 0..=(MAX_COALESCED_TLBI_RANGES as u64) {
            many_disjoint.push((make_op(op_zero, base + i * 2 * PG, PG), None), GFP_KERNEL)?;
        }
        let (c0, a0, b0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
            uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &many_disjoint, (MAX_COALESCED_TLBI_RANGES + 1) as u64, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 1);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 1);
        assert_eq!(uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        /* CHIP_F_PAGE_TLBI (G16S / 0x6040): 2048 combined pages across 2 spans stay range-targeted
         * under 1 barrier pair; 2049 combined pages fall back to 1 ASID flush. */
        let page_spec = crate::chip::lookup_by_id(0x6040).ok_or(ENODEV)?;
        let page_uat = Uat::new(core::ptr::null_mut(), page_spec)?;
        let (c0, a0, b0) = (
            page_uat.tlbi_count.load(Ordering::Relaxed),
            page_uat.tlbi_asid_count.load(Ordering::Relaxed),
            page_uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        page_uat.tlbi_ranges(
            2,
            &[
                (base, base + 1024 * PG),
                (base + 4096 * PG, base + 5120 * PG),
            ],
        );
        assert_eq!(page_uat.tlbi_count.load(Ordering::Relaxed) - c0, 2);
        assert_eq!(page_uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 0);
        assert_eq!(page_uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        let (c0, a0) = (
            page_uat.tlbi_count.load(Ordering::Relaxed),
            page_uat.tlbi_asid_count.load(Ordering::Relaxed),
        );
        page_uat.tlbi_ranges(
            2,
            &[
                (base, base + 1024 * PG),
                (base + 4096 * PG, base + 5121 * PG),
            ],
        );
        assert_eq!(page_uat.tlbi_count.load(Ordering::Relaxed) - c0, 1);
        assert_eq!(page_uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 1);

        Ok(())
    }

    #[test]
    fn test_tlbi_spans_online_coalescing_and_overflow() {
        let base = 0x10_0000_0000u64;
        let mut s = TlbiSpans::new();
        assert!(s.is_empty());
        assert!(!s.overflowed());
        assert!(!s.overlaps(base, PG));

        /* Fill to exact capacity with disjoint 1-page spans separated by 1-page gaps. */
        for i in 0..(MAX_COALESCED_TLBI_RANGES as u64) {
            s.insert(base + i * 2 * PG, PG);
        }
        assert!(!s.overflowed());
        assert_eq!(s.as_slice().len(), MAX_COALESCED_TLBI_RANGES);

        /* Bridging two adjacent spans when already at capacity shrinks len without overflowing. */
        s.insert(base + PG, PG);
        assert!(!s.overflowed());
        assert_eq!(s.as_slice().len(), MAX_COALESCED_TLBI_RANGES - 1);
        assert_eq!(s.as_slice()[0], (base, base + 3 * PG));
        assert!(s.overlaps(base + 2 * PG, PG));
        assert!(!s.overlaps(base + 3 * PG, PG));

        /* Adding two more disjoint spans overflows fail-closed; overlaps() returns true for any
         * non-empty range and merge_from propagates overflow. */
        let far = base + 0x1_0000_0000;
        s.insert(far, PG);
        assert!(!s.overflowed());
        s.insert(far + 2 * PG, PG);
        assert!(s.overflowed());
        assert!(!s.is_empty());
        assert!(s.overlaps(0x20_0000_0000, PG));
        assert!(!s.overlaps(0x20_0000_0000, 0));

        let mut dst = TlbiSpans::new();
        dst.merge_from(&s);
        assert!(dst.overflowed());
    }

    #[test]
    fn test_next_disjoint_run_partitioning() -> Result {
        let base = 0x10_0000_0000u64;
        let op_map = uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO;
        let op_unmap = uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP;

        /* 128 monotone increasing ops form a single run (no unordered cap). */
        let mut inc = KVec::with_capacity(128, GFP_KERNEL)?;
        for i in 0..128u64 {
            inc.push((make_op(op_map, base + i * PG, PG), None), GFP_KERNEL)?;
        }
        assert_eq!(next_disjoint_run(&inc, 0), 128);

        /* 128 monotone decreasing ops also form a single run. */
        let mut dec = KVec::with_capacity(128, GFP_KERNEL)?;
        for i in 0..128u64 {
            dec.push((make_op(op_map, base + (127 - i) * PG, PG), None), GFP_KERNEL)?;
        }
        assert_eq!(next_disjoint_run(&dec, 0), 128);

        /* Overlapping [UNMAP A, MAP A] splits into two 1-op runs. */
        let ov_same = [
            (make_op(op_unmap, base, 2 * PG), None),
            (make_op(op_map, base, 2 * PG), None),
        ];
        assert_eq!(next_disjoint_run(&ov_same, 0), 1);
        assert_eq!(next_disjoint_run(&ov_same, 1), 2);

        /* Partial overlap splits strictly before the colliding op. */
        let ov_part = [
            (make_op(op_map, base, 2 * PG), None),
            (make_op(op_map, base + 4 * PG, 2 * PG), None),
            (make_op(op_map, base + PG, 2 * PG), None),
        ];
        assert_eq!(next_disjoint_run(&ov_part, 0), 2);
        assert_eq!(next_disjoint_run(&ov_part, 2), 3);

        /* Out-of-order disjoint sequence caps at DISJOINT_RUN_UNORDERED_CAP so partitioning stays
         * O(N) while still batching large unordered runs. */
        let n = DISJOINT_RUN_UNORDERED_CAP + 8;
        let mut unord = KVec::with_capacity(n, GFP_KERNEL)?;
        unord.push((make_op(op_map, base + 1000 * PG, PG), None), GFP_KERNEL)?;
        for i in 1..n {
            let va = if i % 2 == 1 {
                base + (i as u64) * 2 * PG
            } else {
                base + (500 - i as u64) * 2 * PG
            };
            unord.push((make_op(op_map, va, PG), None), GFP_KERNEL)?;
        }
        assert_eq!(next_disjoint_run(&unord, 0), DISJOINT_RUN_UNORDERED_CAP);

        Ok(())
    }

    #[test]
    fn test_downgrade_cached_spans_avoids_bounding_box_asid_flush() -> Result {
        let spec = crate::chip::lookup_by_id(0x6041).ok_or(ENODEV)?;
        let uat = Uat::new(core::ptr::null_mut(), spec)?;
        let mut pt = PgTable::new_user(core::ptr::null_mut())?;
        let mut maps = Mappings::new();
        maps.reserve(4, GFP_KERNEL)?;

        let cached = VM_RW | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let va0 = 0x10_0000_0000u64;
        /* Separated by 64 MiB (4096 pages > 2048 range-TLBI threshold). */
        let va1 = va0 + 4096 * PG;
        pt.prepare(va0, 4 * PG)?;
        pt.prepare(va1, 4 * PG)?;
        pt.write_user(va0, 4 * PG, cached, |i| 0x4000_0000 + (i as u64) * PG);
        pt.write_user(va1, 4 * PG, cached, |i| 0x5000_0000 + (i as u64) * PG);
        maps.insert(
            va0,
            VmMapping {
                size: 4 * PG,
                bo_offset: 0,
                prot: cached,
                single_page: false,
                allow_cont: false,
                evicted: false,
                kunit_bo_key: 0,
                _bo: None,
            },
        );
        maps.insert(
            va1,
            VmMapping {
                size: 4 * PG,
                bo_offset: 0,
                prot: cached,
                single_page: false,
                allow_cont: false,
                evicted: false,
                kunit_bo_key: 0,
                _bo: None,
            },
        );

        let mut spans = TlbiSpans::new();
        downgrade_cached_range_spans(&mut pt, &mut maps, va0, 4 * PG, &mut spans);
        downgrade_cached_range_spans(&mut pt, &mut maps, va1, 4 * PG, &mut spans);
        assert!(!spans.overflowed());
        assert_eq!(
            spans.as_slice(),
            &[(va0, va0 + 4 * PG), (va1, va1 + 4 * PG)]
        );

        /* Dispatching the two disjoint spans issues 2 range TLBIs under 1 barrier pair and
         * ZERO ASID flushes (a 64 MiB bounding box would have flushed the full ASID). */
        let (c0, a0, b0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
            uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        uat.tlbi_ranges(2, spans.as_slice());
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 2);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 0);
        assert_eq!(uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        let _ = pt.unmap_range(va0, 4 * PG);
        let _ = pt.unmap_range(va1, 4 * PG);
        PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());
        Ok(())
    }

    #[test]
    fn test_bind_breaks_disjoint_run_and_cross_run_overlap() -> Result {
        let mut pt = PgTable::new_user(core::ptr::null_mut())?;
        let base = 0x10_0000_0000u64;

        /* 1. 16 contiguous overwrites in one disjoint run collapse into 1 BBM span. */
        pt.prepare(base, 16 * PG)?;
        pt.write_user(base, 16 * PG, VM_RW, |i| 0x4000_0000 + (i as u64) * PG);
        let mut brk = BindBreaks::default();
        let mut make = TlbiSpans::new();
        let mut flush = false;
        for i in 0..16u64 {
            brk.break_op(&mut pt, base + i * PG, PG, false, &mut make, &mut flush);
        }
        brk.finish_break_run(&mut make, flush);
        assert_eq!(make.as_slice(), &[(base, base + 16 * PG)]);
        assert!(!brk.has_pending());

        /* 2. Disjoint UNMAP A + MAP B keeps A pending and flushes only B in make_breaks. */
        pt.write_user(base, 4 * PG, VM_RW, |i| 0x5000_0000 + (i as u64) * PG);
        let va_a = base;
        let va_b = base + 2 * PG;
        let mut make = TlbiSpans::new();
        let mut flush = false;
        brk.break_op(&mut pt, va_a, PG, true, &mut make, &mut flush);
        brk.break_op(&mut pt, va_b, PG, false, &mut make, &mut flush);
        brk.finish_break_run(&mut make, flush);
        assert_eq!(make.as_slice(), &[(va_b, va_b + PG)]);
        assert!(brk.has_pending());

        /* 3. Subsequent run MAP A sees clear_range == 0 (already cleared by Run 1), but
         * pending_unmaps.overlaps(va_a) folds A into make_breaks and clears pending_unmaps. */
        let mut make = TlbiSpans::new();
        let mut flush = false;
        brk.break_op(&mut pt, va_a, PG, false, &mut make, &mut flush);
        brk.finish_break_run(&mut make, flush);
        assert_eq!(make.as_slice(), &[(va_a, va_a + PG)]);
        assert!(!brk.has_pending());

        /* 4. Overflowed pending_unmaps (> MAX_COALESCED_TLBI_RANGES disjoint UNMAPs) followed by
         * any MAP fails closed into make_breaks.overflowed() and clears pending_unmaps. */
        let unmap_base = base + 64 * PG;
        let span_pages = (MAX_COALESCED_TLBI_RANGES as u64 + 1) * 2;
        pt.prepare(unmap_base, span_pages * PG)?;
        pt.write_user(unmap_base, span_pages * PG, VM_RW, |i| 0x6000_0000 + (i as u64) * PG);
        let mut make = TlbiSpans::new();
        let mut flush = false;
        for i in 0..=(MAX_COALESCED_TLBI_RANGES as u64) {
            brk.break_op(&mut pt, unmap_base + i * 2 * PG, PG, true, &mut make, &mut flush);
        }
        brk.finish_break_run(&mut make, flush);
        assert!(make.is_empty());
        assert!(brk.has_pending());

        let mut make = TlbiSpans::new();
        let mut flush = false;
        brk.break_op(&mut pt, base + 8 * PG, PG, false, &mut make, &mut flush);
        brk.finish_break_run(&mut make, flush);
        assert!(make.overflowed());
        assert!(!brk.has_pending());

        let _ = pt.unmap_range(base, 16 * PG);
        let _ = pt.unmap_range(unmap_base, span_pages * PG);
        PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());
        Ok(())
    }

    #[test]
    fn test_bind_batch_reclaim_policy() -> Result {
        const SLOT: u64 = 1 << L2_SHIFT;
        const L1_SPAN: u64 = 1 << L1_SHIFT;
        let p = core::ptr::null_mut();

        let mut pt = PgTable::new_user(p)?;
        let base_pages = pt.pt_pages;

        let va_a = L1_SPAN;
        let va_b = L1_SPAN + SLOT;
        let va_c = 2 * L1_SPAN;
        let va_z = 3 * L1_SPAN;
        let va_s = 3 * L1_SPAN + SLOT;

        let zero_pte = encode_user_pte(0x4000_0000, VM_RO);
        let scratch_pte = encode_user_pte(0x4000_4000, VM_RW);

        /* 1. Successful pure-MAP batch (MAP, MAP_SINGLE_PAGE, MAP_ZERO, MAP_SCRATCH): no reclaim. */
        pt.prepare(va_a, 2 * PG)?;
        pt.prepare(va_b, PG)?;
        pt.prepare(va_c, PG)?;
        pt.prepare_const(va_z, PG, CONST_ZERO, zero_pte)?;
        pt.prepare_const(va_s, SLOT, CONST_SCRATCH, scratch_pte)?;
        pt.write_user(va_a, 2 * PG, VM_RW, |i| 0x5000_0000 + (i as u64) * PG);
        pt.write_user(va_b, PG, VM_RW, |_| 0x5001_0000);
        pt.write_user(va_c, PG, VM_RW, |_| 0x5002_0000);
        pt.write_const(va_z, PG, CONST_ZERO);
        pt.write_const(va_s, SLOT, CONST_SCRATCH);

        let map_ops = [
            (
                make_op(uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP, va_a, 2 * PG),
                None,
            ),
            (
                make_op(
                    uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE,
                    va_b,
                    PG,
                ),
                None,
            ),
            (
                make_op(uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP, va_c, PG),
                None,
            ),
            (
                make_op(
                    uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO,
                    va_z,
                    PG,
                ),
                None,
            ),
            (
                make_op(
                    uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SCRATCH,
                    va_s,
                    SLOT,
                ),
                None,
            ),
        ];
        assert!(!reclaim_bind_batch_pt(&mut pt, &map_ops, false));
        assert!(pt.take_freed_pt().is_empty());
        assert_eq!(pt.lookup(va_a) & PTE_ADDR_MASK, 0x5000_0000);
        assert_eq!(pt.lookup(va_b) & PTE_ADDR_MASK, 0x5001_0000);
        assert_eq!(pt.lookup(va_c) & PTE_ADDR_MASK, 0x5002_0000);

        /* 2. Mixed UNMAP + MAP batch: reclaims emptied L3 (va_a) while keeping L2[1] for va_b,
         *    and reclaims both L3 and L2[2] for va_c. */
        assert_eq!(pt.clear_range(va_a, 2 * PG), 2);
        assert_eq!(pt.clear_range(va_b, PG), 1);
        pt.write_user(va_b, PG, VM_RW, |_| 0x6000_0000);
        assert_eq!(pt.clear_range(va_c, PG), 1);

        let mixed_ops = [
            (
                make_op(uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP, va_a, 2 * PG),
                None,
            ),
            (
                make_op(uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP, va_b, PG),
                None,
            ),
            (
                make_op(uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP, va_c, PG),
                None,
            ),
        ];
        assert!(reclaim_bind_batch_pt(&mut pt, &mixed_ops, false));
        let freed = pt.take_freed_pt();
        assert_eq!(freed.len(), 3);
        assert_eq!(pt.l3_dma_of(va_a), 0);
        assert_ne!(pt.l2_dma(1), 0);
        assert_eq!(pt.lookup(va_b) & PTE_ADDR_MASK, 0x6000_0000);
        assert_eq!(pt.l2_dma(2), 0);
        PgTable::free_pt_pages(p, freed);

        /* Clean up remaining mappings before rollback check. */
        assert_eq!(pt.unmap_range(va_b, PG), 1);
        assert_eq!(pt.unmap_range(va_z, PG), 1);
        assert_eq!(pt.unmap_range(va_s, SLOT), 2048);
        PgTable::free_pt_pages(p, pt.take_freed_pt());
        /* Only L1 + the two shared constant L3 tables remain. */
        let clean_pages = pt.pt_pages;
        assert_eq!(clean_pages, base_pages + 2);

        /* 3. Rollback on apply_batch error: prepared tables for MAP-only ops are reclaimed. */
        let va_err = 4 * L1_SPAN;
        pt.prepare(va_err, 2 * PG)?;
        assert_eq!(pt.pt_pages, clean_pages + 2);
        let err_ops = [(
            make_op(uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP, va_err, 2 * PG),
            None,
        )];
        assert!(reclaim_bind_batch_pt(&mut pt, &err_ops, true));
        let freed = pt.take_freed_pt();
        assert_eq!(freed.len(), 2);
        assert_eq!(pt.pt_pages, clean_pages);
        assert_eq!(pt.l2_dma(4), 0);
        PgTable::free_pt_pages(p, freed);

        Ok(())
    }

    #[test]
    fn test_ts_vmap_cache() -> Result {
        use super::{TsVmapCache, TsVmapEntry, MAX_TS_VMAPS};

        let mut cache: TsVmapCache<u32> = TsVmapCache::new_preallocated()?;
        let base = 0x10_0000_0000u64;

        /* Normal mapping: exact bounds, interior lookup, and BO size guard. */
        let (chosen, ev) = cache.insert(TsVmapEntry {
            va_start: base,
            va_end: base + 2 * PG,
            bo_offset: PG,
            bo_size: 2 * PAGE_SIZE,
            single_page: false,
            bo_key: 100,
            vmap: 1,
        });
        assert_eq!(chosen, 1);
        assert_eq!(ev, None);
        assert_eq!(cache.lookup(base), Some((1, PAGE_SIZE)));
        assert_eq!(cache.lookup(base + PG - 8), Some((1, 2 * PAGE_SIZE - 8)));
        /* Exceeds bo_size (bo_offset + PG = 2 * PAGE_SIZE). */
        assert_eq!(cache.lookup(base + PG), None);
        /* Exceeds va_end. */
        assert_eq!(cache.lookup(base + 2 * PG - 4), None);

        /* Single-page mapping: wraps within 16 KiB page and rejects straddling a page boundary. */
        let sp_va = base + 16 * PG;
        let (chosen, ev) = cache.insert(TsVmapEntry {
            va_start: sp_va,
            va_end: sp_va + 4 * PG,
            bo_offset: 0,
            bo_size: PAGE_SIZE,
            single_page: true,
            bo_key: 101,
            vmap: 2,
        });
        assert_eq!(chosen, 2);
        assert_eq!(ev, None);
        assert_eq!(cache.lookup(sp_va + 2 * PG + 16), Some((2, 16)));
        assert_eq!(cache.lookup(sp_va + PG - 8), Some((2, PAGE_SIZE - 8)));
        assert_eq!(cache.lookup(sp_va + PG - 4), None);

        /* Duplicate insert returns existing entry and yields duplicate as evicted. */
        let (chosen, ev) = cache.insert(TsVmapEntry {
            va_start: sp_va,
            va_end: sp_va + 4 * PG,
            bo_offset: 0,
            bo_size: PAGE_SIZE,
            single_page: true,
            bo_key: 101,
            vmap: 99,
        });
        assert_eq!(chosen, 2);
        assert_eq!(ev, Some(99));

        /* Fill to MAX_TS_VMAPS and verify LRU eviction preserves a recently hit entry. */
        for i in 2..MAX_TS_VMAPS {
            let va = base + ((i as u64 + 1) * 32) * PG;
            let (_, ev) = cache.insert(TsVmapEntry {
                va_start: va,
                va_end: va + PG,
                bo_offset: 0,
                bo_size: PAGE_SIZE,
                single_page: false,
                bo_key: 100 + i,
                vmap: (i + 1) as u32,
            });
            assert_eq!(ev, None);
        }
        /* Touch entry 1 (originally oldest) so entry 2 becomes LRU. */
        assert_eq!(cache.lookup(base), Some((1, PAGE_SIZE)));
        let overflow_va = base + 0x1000 * PG;
        let (chosen, ev) = cache.insert(TsVmapEntry {
            va_start: overflow_va,
            va_end: overflow_va + PG,
            bo_offset: 0,
            bo_size: PAGE_SIZE,
            single_page: false,
            bo_key: 200,
            vmap: 200,
        });
        assert_eq!(chosen, 200);
        assert_eq!(ev, Some(2));
        assert_eq!(cache.lookup(sp_va), None);
        assert_eq!(cache.lookup(base), Some((1, PAGE_SIZE)));

        /* VA-overlap eviction leaves disjoint entries intact and moves evicted into `out`. */
        let mut out = [None; MAX_TS_VMAPS];
        let evicted_n = cache.evict_matching(
            |e| (base + PG) < e.va_end && (base + 2 * PG) > e.va_start,
            &mut out,
        );
        assert_eq!(evicted_n, 1);
        assert_eq!(out[0], Some(1));
        assert_eq!(cache.lookup(base), None);
        assert_eq!(cache.lookup(overflow_va), Some((200, 0)));

        /* clear_into drains remaining entries without losing any. */
        let mut drained = [None; MAX_TS_VMAPS];
        let rem = cache.clear_into(&mut drained);
        assert_eq!(rem, MAX_TS_VMAPS - 1);
        assert_eq!(cache.lookup(overflow_va), None);

        Ok(())
    }

    #[test]
    fn test_sparse_bind_prealloc_per_leaf_table() -> Result {
        use crate::uat::{PtAllocNeed, PtPrealloc};

        const SLOT: u64 = 1 << L2_SHIFT;
        const SHADOW: u64 = 1 << L1_SHIFT;
        let p = core::ptr::null_mut();
        let mut pt = PgTable::new_user(p)?;
        let mut need = PtAllocNeed::default();
        let mut seen_l1 = 0;

        // Interleave 64 KiB tiles and their shadows, including slot zero. Every op
        // sees a missing L3 during inspection, but preparation only creates two.
        for i in 0..SLOT / (4 * PG) {
            let va = i * 4 * PG;
            pt.inspect_prepare(va, 4 * PG, true, &mut seen_l1, &mut need)?;
            pt.inspect_prepare(SHADOW + va, 4 * PG, true, &mut seen_l1, &mut need)?;
        }
        assert_eq!((need.l2_indices, need.pages), (2, 4));

        // A partial clear can need the same private table. A map crossing the
        // boundary still needs a new one for its second half.
        pt.inspect_prepare_clear(PG, PG, true, &mut seen_l1, &mut need)?;
        pt.inspect_prepare(SLOT - PG, 2 * PG, true, &mut seen_l1, &mut need)?;
        assert_eq!(need.pages, 5);

        let mut pre = PtPrealloc::new(p, true, true);
        pre.reserve(need)?;
        pt.prepare_from(0, SLOT, &mut pre)?;
        pt.prepare_from(SHADOW, SLOT, &mut pre)?;
        pt.prepare_clear_from(PG, PG, true, &mut pre)?;
        pt.prepare_from(SLOT - PG, 2 * PG, &mut pre)?;
        assert_eq!(pre.pages_len(), 0);
        Ok(())
    }

    #[test]
    fn test_pt_prealloc_and_noalloc_reclaim() -> Result {
        use super::reclaim_bind_batch_pt_noalloc;
        use crate::uat::{PtAllocNeed, PtPrealloc, PTE_GPU_SHARED_RW};

        const SLOT: u64 = 1 << L2_SHIFT;
        const L1_SPAN: u64 = 1 << L1_SHIFT;
        let p = core::ptr::null_mut();

        let mut pt = PgTable::new_user(p)?;
        let base_pages = pt.pt_pages;
        let mut pre = PtPrealloc::new(p, true, true);

        let va_map = L1_SPAN;
        let va_zero = 2 * L1_SPAN;
        let zero_pte = encode_user_pte(0x4000_0000, VM_RO);

        /* 1. Preallocate for MAP + whole-slot MAP_ZERO + partial UNMAP splitting MAP_ZERO. */
        let mut need = PtAllocNeed::default();
        let mut seen_l1 = 0u64;
        let mut seen_const = [false; 2];
        pt.inspect_prepare(va_map, 2 * PG, true, &mut seen_l1, &mut need)?;
        pt.inspect_prepare_const(
            va_zero,
            SLOT,
            CONST_ZERO,
            zero_pte,
            &mut seen_l1,
            &mut seen_const,
            &mut need,
        )?;
        pt.inspect_prepare_clear(va_zero, PG, true, &mut seen_l1, &mut need)?;
        need.freed_pt = need.freed_pt.saturating_add(need.pages);
        pre.reserve(need)?;

        pt.attach_freed_pt_buf(&mut pre.freed_pt);
        pt.prepare_from(va_map, 2 * PG, &mut pre)?;
        pt.prepare_const_from(va_zero, SLOT, CONST_ZERO, zero_pte, &mut pre)?;
        pt.prepare_clear_from(va_zero, PG, true, &mut pre)?;
        pt.write_user(va_map, 2 * PG, VM_RW, |i| 0x5000_0000 + (i as u64) * PG);
        pt.write_const(va_zero, SLOT, CONST_ZERO);
        assert_eq!(pt.clear_range(va_zero, PG), 1);
        assert_eq!(pt.lookup(va_zero), 0);
        assert_eq!(pt.lookup(va_zero + PG) & PTE_ADDR_MASK, 0x4000_0000);
        assert_eq!(pt.lookup(va_map) & PTE_ADDR_MASK, 0x5000_0000);

        /* 2. Full UNMAP of both ranges using zero-alloc reclaim into pre-reserved freed_pt. */
        let mut unmap_need = PtAllocNeed::default();
        pt.inspect_reclaim(va_map, 2 * PG, &mut unmap_need);
        pt.inspect_reclaim(va_zero, SLOT, &mut unmap_need);
        pre.reserve(unmap_need)?;
        pt.attach_freed_pt_buf(&mut pre.freed_pt);

        assert_eq!(pt.clear_range(va_map, 2 * PG), 2);
        assert_eq!(pt.clear_range(va_zero + PG, SLOT - PG), 2047);
        let unmap_ops = [
            (
                make_op(
                    uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
                    va_map,
                    2 * PG,
                ),
                None,
            ),
            (
                make_op(
                    uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
                    va_zero,
                    SLOT,
                ),
                None,
            ),
        ];
        assert!(reclaim_bind_batch_pt_noalloc(&mut pt, &unmap_ops, false));
        let freed = pt.take_freed_pt();
        assert_eq!(freed.len(), 4);
        assert_eq!(pt.l2_dma(1), 0);
        assert_eq!(pt.l2_dma(2), 0);
        /* Only L1 + the constant ZERO L3 table remain. */
        assert_eq!(pt.pt_pages, base_pages + 1);
        PgTable::free_pt_pages(p, freed);

        /* 3. map_fw_pages_from + absorb_prealloc_spare. */
        let fw_va = 3 * L1_SPAN;
        let fw_pages = [0x6000_0000u64, 0x6000_4000u64];
        let mut fw_need = PtAllocNeed::default();
        let mut fw_l1 = 0u64;
        pt.inspect_prepare(fw_va, 2 * PG, true, &mut fw_l1, &mut fw_need)?;
        fw_need.pages += 1; /* Extra clean page to verify spare absorption. */
        pre.reserve(fw_need)?;
        pt.map_fw_pages_from(fw_va, &fw_pages, PTE_GPU_SHARED_RW, &mut pre)?;
        pt.absorb_prealloc_spare(&mut pre);
        assert!(pt.spare_pages() >= 1);
        assert_eq!(pt.lookup(fw_va) & PTE_ADDR_MASK, 0x6000_0000);
        assert_eq!(pt.lookup(fw_va + PG) & PTE_ADDR_MASK, 0x6000_4000);
        assert_eq!(pt.unmap_range(fw_va, 2 * PG), 2);
        PgTable::free_pt_pages(p, pt.take_freed_pt());
        let _ = pt.drain_spare();
        drop(pre);

        Ok(())
    }

    #[test]
    fn test_mappings_displace_fast_and_overflow() -> Result {
        use super::{Mappings, VmMapping};
        use core::cell::Cell;

        let p = core::ptr::null_mut();
        let mut pt = PgTable::new_user(p)?;
        let mut mappings = Mappings::with_spare_capacity(16, GFP_KERNEL)?;
        let scratch = 0x7000_0000u64;
        let vm_cached = VM_RW | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let base = 1u64 << L1_SHIFT;

        /* Insert 10 cached mappings (keyed by bo_offset == 0x4000 for selected, 0 for other)
         * plus 2 fast-path mappings (bo_offset == 0x8000). */
        mappings.reserve(13, GFP_KERNEL)?;
        for i in 0..10u64 {
            let va = base + i * 2 * PG;
            pt.prepare(va, PG)?;
            pt.write_user(va, PG, vm_cached, |_| 0x5000_0000 + i * PG);
            mappings.insert(
                va,
                VmMapping {
                    size: PG,
                    bo_offset: 0x4000,
                    prot: vm_cached,
                    single_page: false,
                    allow_cont: false,
                    evicted: false,
                    kunit_bo_key: 0,
                    _bo: None,
                },
            );
        }
        for i in 0..2u64 {
            let va = base + (20 + i * 2) * PG;
            pt.prepare(va, PG)?;
            pt.write_user(va, PG, VM_RW, |_| 0x5100_0000 + i * PG);
            mappings.insert(
                va,
                VmMapping {
                    size: PG,
                    bo_offset: 0x8000,
                    prot: VM_RW,
                    single_page: false,
                    allow_cont: false,
                    evicted: false,
                    kunit_bo_key: 0,
                    _bo: None,
                },
            );
        }
        let untouched_va = base + 40 * PG;
        pt.prepare(untouched_va, PG)?;
        pt.write_user(untouched_va, PG, VM_RW, |_| 0x5200_0000);
        mappings.insert(
            untouched_va,
            VmMapping {
                size: PG,
                bo_offset: 0,
                prot: VM_RW,
                single_page: false,
                allow_cont: false,
                evicted: false,
                kunit_bo_key: 0,
                _bo: None,
            },
        );

        /* Fast path (<= 8 uncached aliases): 2 flushes (clear + write scratch), marks evicted. */
        let flushes = Cell::new(0usize);
        mappings.displace(
            &mut pt,
            scratch,
            |m| m.bo_offset == 0x8000,
            || flushes.set(flushes.get() + 1),
        );
        assert_eq!(flushes.get(), 2);
        for i in 0..2u64 {
            let va = base + (20 + i * 2) * PG;
            assert_eq!(pt.lookup(va) & PTE_ADDR_MASK, scratch);
            assert!(mappings.find(va).is_some_and(|(_, m)| m.evicted));
        }

        /* Re-running displace on already-evicted aliases is a no-op (0 flushes). */
        flushes.set(0);
        mappings.displace(
            &mut pt,
            scratch,
            |m| m.bo_offset == 0x8000,
            || flushes.set(flushes.get() + 1),
        );
        assert_eq!(flushes.get(), 0);

        /* Overflow path (> 8 cached aliases): 3 flushes (downgrade + clear + scratch). */
        flushes.set(0);
        mappings.displace(
            &mut pt,
            scratch,
            |m| m.bo_offset == 0x4000,
            || flushes.set(flushes.get() + 1),
        );
        assert_eq!(flushes.get(), 3);
        for i in 0..10u64 {
            let va = base + i * 2 * PG;
            assert_eq!(pt.lookup(va) & PTE_ADDR_MASK, scratch);
            assert!(mappings.find(va).is_some_and(|(_, m)| m.evicted && m.prot == vm_cached));
        }
        /* Unselected mapping stays intact. */
        assert_eq!(pt.lookup(untouched_va) & PTE_ADDR_MASK, 0x5200_0000);
        assert!(mappings.find(untouched_va).is_some_and(|(_, m)| !m.evicted));

        let _ = pt.unmap_range(base, 64 * PG);
        PgTable::free_pt_pages(p, pt.take_freed_pt());
        Ok(())
    }

    #[test]
    fn test_bind_retry_preserves_shared_spares() -> Result {
        use super::{
            bind_prealloc_deficits, bind_retry_node_targets, reserve_bo_count_nodes,
            reserve_map_nodes, BoCountNode, MapNode, Mappings, VmMapping, SPARE_MAP_NODES,
        };
        use crate::uat::{PtAllocNeed, PtPrealloc};

        const SLOT: u64 = 1 << L2_SHIFT;
        const L1_SPAN: u64 = 1 << L1_SHIFT;
        let p = core::ptr::null_mut();

        /* Shared spares stay usable on attempt 0 and attempt 1, then drop to 0 on attempt >= 2. */
        assert_eq!(bind_prealloc_deficits(0, 2, 16, 1, 16, 4, 32), (0, 0, 0));
        assert_eq!(bind_prealloc_deficits(1, 2, 16, 1, 16, 4, 32), (0, 0, 0));
        assert_eq!(bind_prealloc_deficits(1, 5, 2, 3, 1, 6, 4), (3, 2, 2));
        assert_eq!(bind_prealloc_deficits(2, 2, 16, 1, 16, 4, 32), (2, 1, 4));
        assert_eq!(bind_retry_node_targets(0, 0, 2, 1), (0, 0));
        assert_eq!(
            bind_retry_node_targets(1, 0, 2, 1),
            (2 + SPARE_MAP_NODES, 1 + SPARE_MAP_NODES)
        );
        assert_eq!(
            bind_retry_node_targets(0, 1, 2, 1),
            (2 + SPARE_MAP_NODES, 1 + SPARE_MAP_NODES)
        );

        /* User PgTable starts with freed_pt capacity and preserves it across empty take_freed_pt
         * and keep_spare when freed pages fit into spare. */
        let mut pt = PgTable::new_user(p)?;
        assert!(pt.freed_pt_capacity() > 0);
        let init_cap = pt.freed_pt_capacity();
        assert!(pt.take_freed_pt().is_empty());
        assert_eq!(pt.freed_pt_capacity(), init_cap);

        let mut maps = Mappings::with_spare_capacity(16, GFP_KERNEL)?;
        maps.reserve(4, GFP_KERNEL)?;

        /* Seed spare page-table pages by mapping and unmapping one slot into spare. */
        let seed_va = L1_SPAN;
        pt.prepare(seed_va, PG)?;
        pt.write_user(seed_va, PG, VM_RW, |_| 0x4000_0000);
        assert_eq!(pt.unmap_range(seed_va, PG), 1);
        let freed = pt.take_freed_pt();
        assert_eq!(freed.len(), 2);
        assert!(pt.keep_spare(freed).is_empty());
        assert_eq!(pt.spare_pages(), 2);
        assert!(pt.freed_pt_capacity() >= 2);

        /* Helper simulating bind_batch_inner's lock-inspect-allocate retry loop for one op. */
        let run_loop = |pt: &mut PgTable,
                        maps: &mut Mappings,
                        op: u32,
                        va: u64,
                        size: u64,
                        init_dropped_cap: usize|
         -> Result<(u32, usize, usize, usize)> {
            let mut dropped_cap = init_dropped_cap;
            let mut prep_nodes: KVec<MapNode> = KVec::new();
            let mut prep_bo_nodes: KVec<BoCountNode> = KVec::new();
            let mut pt_prealloc = PtPrealloc::new(p, true, true);
            let mut attempt = 0u32;
            let is_map = op == uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP;
            let map_ops = usize::from(is_map);
            let inserts = 1 + map_ops;

            loop {
                let mut need_pt = PtAllocNeed::default();
                let mut seen_l1 = 0u64;
                let (removable, _) = maps.count_overlapping_cached(va, size);
                if op == uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP {
                    pt.inspect_reclaim(va, size, &mut need_pt);
                    pt.inspect_prepare_clear(va, size, false, &mut seen_l1, &mut need_pt)?;
                } else {
                    pt.inspect_prepare(va, size, true, &mut seen_l1, &mut need_pt)?;
                }
                need_pt.freed_pt = need_pt.freed_pt.saturating_add(need_pt.pages);
                let (need_nodes, need_bo_nodes, need_pre_pages) = bind_prealloc_deficits(
                    attempt,
                    inserts,
                    maps.spare_len(),
                    map_ops,
                    maps.bo_spare_len(),
                    need_pt.pages,
                    pt.spare_pages(),
                );
                let have_freed_cap = pt
                    .freed_pt_capacity()
                    .max(pt_prealloc.freed_pt_capacity());
                if dropped_cap < removable
                    || prep_nodes.len() < need_nodes
                    || prep_bo_nodes.len() < need_bo_nodes
                    || pt_prealloc.pages_len() < need_pre_pages
                    || pt_prealloc.l2_indices_len() < need_pt.l2_indices
                    || have_freed_cap < need_pt.freed_pt
                {
                    need_pt.pages = need_pre_pages;
                    if dropped_cap < removable {
                        dropped_cap = removable;
                    }
                    let (target_nodes, target_bo_nodes) =
                        bind_retry_node_targets(need_nodes, need_bo_nodes, inserts, map_ops);
                    reserve_map_nodes(&mut prep_nodes, target_nodes)?;
                    reserve_bo_count_nodes(&mut prep_bo_nodes, target_bo_nodes)?;
                    pt_prealloc.reserve(need_pt)?;
                    attempt += 1;
                    continue;
                }
                let lock_rounds = attempt + 1;
                let alloc_nodes = prep_nodes.len();
                let alloc_bo_nodes = prep_bo_nodes.len();
                let alloc_pages = pt_prealloc.pages_len();
                drop(pt_prealloc);
                drop(prep_bo_nodes);
                drop(prep_nodes);
                return Ok((lock_rounds, alloc_nodes, alloc_bo_nodes, alloc_pages));
            }
        };

        /* 1. Single-op UNMAP of one mapping (dropped pre-reserved to 1, freed_pt preserved):
         *    1 lock round, 0 MapNodes / BoCountNodes / DMA-PT pages allocated. */
        let va1 = 2 * L1_SPAN;
        pt.prepare(va1, 2 * PG)?;
        pt.write_user(va1, 2 * PG, VM_RW, |i| 0x5000_0000 + (i as u64) * PG);
        maps.insert(
            va1,
            VmMapping {
                size: 2 * PG,
                bo_offset: 0,
                prot: VM_RW,
                single_page: false,
                allow_cont: false,
                evicted: false,
                kunit_bo_key: 0,
                _bo: None,
            },
        );
        let (rounds, nodes, bo_nodes, pages) = run_loop(
            &mut pt,
            &mut maps,
            uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
            va1,
            2 * PG,
            1,
        )?;
        assert_eq!((rounds, nodes, bo_nodes, pages), (1, 0, 0, 0));

        /* 2. Single-op UNMAP forcing a retry (dropped_cap == 0):
         *    2 lock rounds and STILL 0 throwaway MapNodes / BoCountNodes / DMA-PT pages. */
        let (rounds, nodes, bo_nodes, pages) = run_loop(
            &mut pt,
            &mut maps,
            uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
            va1,
            2 * PG,
            0,
        )?;
        assert_eq!((rounds, nodes, bo_nodes, pages), (2, 0, 0, 0));

        /* 3. Single-op overwrite MAP (dropped_cap == 0 -> 1 retry for dropped):
         *    2 lock rounds, 0 throwaway MapNodes / BoCountNodes / DMA-PT pages. */
        let (rounds, nodes, bo_nodes, pages) = run_loop(
            &mut pt,
            &mut maps,
            uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP,
            va1,
            2 * PG,
            0,
        )?;
        assert_eq!((rounds, nodes, bo_nodes, pages), (2, 0, 0, 0));

        /* 4. Fresh-L3 MAP into an existing L2 backed by cached spares (needs 1 L3 page, 0 L2
         *    index allocs): 1 lock round, 0 MapNodes / BoCountNodes / DMA-PT pages allocated. */
        let va2 = 2 * L1_SPAN + SLOT;
        pt.prepare(va2, PG)?;
        assert_eq!(pt.unmap_range(va2, PG), 0);
        let freed = pt.take_freed_pt();
        assert!(pt.keep_spare(freed).is_empty());
        assert!(pt.spare_pages() >= 1);
        let (rounds, nodes, bo_nodes, pages) = run_loop(
            &mut pt,
            &mut maps,
            uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP,
            va2,
            PG,
            0,
        )?;
        assert_eq!((rounds, nodes, bo_nodes, pages), (1, 0, 0, 0));

        /* 5. Fresh-L1 MAP needing an L2 index allocation (retry for l2_indices) backed by 2 spare
         *    pages: 2 lock rounds, 0 throwaway MapNodes / BoCountNodes / DMA-PT pages. */
        let va3 = 3 * L1_SPAN;
        pt.prepare(va3, PG)?;
        assert_eq!(pt.unmap_range(va3, PG), 0);
        let freed = pt.take_freed_pt();
        assert!(pt.keep_spare(freed).is_empty());
        assert!(pt.spare_pages() >= 2);
        let (rounds, nodes, bo_nodes, pages) = run_loop(
            &mut pt,
            &mut maps,
            uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP,
            va3,
            PG,
            0,
        )?;
        assert_eq!((rounds, nodes, bo_nodes, pages), (2, 0, 0, 0));

        assert_eq!(pt.unmap_range(va1, 2 * PG), 2);
        PgTable::free_pt_pages(p, pt.take_freed_pt());
        let _ = pt.drain_spare();
        Ok(())
    }

    #[test]
    fn test_vm_mapping_allow_cont_split_and_displace() -> Result {
        use crate::uat::{CONT_SIZE, PTE_CONT};

        let p = core::ptr::null_mut();
        let mut pt = PgTable::new_user(p)?;
        let mut maps = Mappings::with_spare_capacity(16, GFP_KERNEL)?;
        maps.reserve(8, GFP_KERNEL)?;

        let va_whole = 0x20_0000_0000u64;
        let va_sparse = va_whole + 2 * CONT_SIZE;
        let va_split = va_whole + 4 * CONT_SIZE;
        let pa_whole = 0x8_0000_0000u64;
        let pa_sparse = 0x9_0000_0000u64;
        let scratch = 0xa_0000_4000u64;

        /* 1. BIND_ON_CREATE mapping (`allow_cont = true`) forms PTE_CONT, while VM_BIND sparse
         *    mapping (`allow_cont = false`) stays on 16 KiB PTEs. */
        pt.prepare(va_whole, CONT_SIZE)?;
        pt.prepare(va_sparse, CONT_SIZE)?;
        pt.write_user_with_cont(va_whole, CONT_SIZE, VM_RW, true, |i| {
            pa_whole + (i as u64) * PG
        });
        pt.write_user_with_cont(va_sparse, CONT_SIZE, VM_RW, false, |i| {
            pa_sparse + (i as u64) * PG
        });
        assert_ne!(pt.lookup(va_whole) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va_sparse) & PTE_CONT, 0);

        maps.insert(
            va_whole,
            VmMapping {
                size: CONT_SIZE,
                bo_offset: 0,
                prot: VM_RW,
                single_page: false,
                allow_cont: true,
                evicted: false,
                kunit_bo_key: 0,
                _bo: None,
            },
        );
        maps.insert(
            va_sparse,
            VmMapping {
                size: CONT_SIZE,
                bo_offset: 0,
                prot: VM_RW,
                single_page: false,
                allow_cont: false,
                evicted: false,
                kunit_bo_key: 0,
                _bo: None,
            },
        );

        /* 2. Displacing to scratch preserves `allow_cont` for restore while writing 16 KiB
         *    scratch PTEs. Restoring with `m.allow_cont` (matching `enter_gpu`) restores PTE_CONT
         *    only for the whole BIND_ON_CREATE mapping, never promoting the sparse mapping. */
        maps.displace(&mut pt, scratch, |_| true, || {});
        assert_eq!(pt.lookup(va_whole) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va_whole) & PTE_ADDR_MASK, scratch);
        assert_eq!(pt.lookup(va_sparse) & PTE_ADDR_MASK, scratch);
        assert!(maps.find(va_whole).is_some_and(|(_, m)| m.evicted && m.allow_cont));
        assert!(maps.find(va_sparse).is_some_and(|(_, m)| m.evicted && !m.allow_cont));

        for (va, pa) in [(va_whole, pa_whole), (va_sparse, pa_sparse)] {
            let (_, m) = maps.find(va).ok_or(EINVAL)?;
            let (sz, prot, allow_cont) = (m.size, m.prot, m.allow_cont);
            pt.clear_range(va, sz);
            pt.write_user_with_cont(va, sz, prot, allow_cont, |i| pa + (i as u64) * PG);
        }
        assert_ne!(pt.lookup(va_whole) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va_sparse) & PTE_CONT, 0);

        /* 3. Partially trimming or splitting an `allow_cont = true` mapping clears `allow_cont` on
         *    both head and tail fragments so later restores keep them on 16 KiB PTEs. */
        let mut dead: KVVec<kernel::sync::aref::ARef<crate::gem::AuroraBo>> = KVVec::new();
        maps.insert(
            va_split,
            VmMapping {
                size: 3 * CONT_SIZE,
                bo_offset: 0,
                prot: VM_RW,
                single_page: false,
                allow_cont: true,
                evicted: false,
                kunit_bo_key: 0,
                _bo: None,
            },
        );
        /* Interior punch splits into head + tail; both lose `allow_cont`. */
        assert!(maps.clear(va_split + CONT_SIZE, 4 * PG, &mut dead));
        assert!(maps.find(va_split).is_some_and(|(_, m)| !m.allow_cont));
        assert!(maps
            .find(va_split + CONT_SIZE + 4 * PG)
            .is_some_and(|(_, m)| !m.allow_cont));

        /* Front trim of an intact `allow_cont = true` mapping also clears `allow_cont` on tail. */
        assert!(maps.clear(va_whole, 4 * PG, &mut dead));
        assert!(maps
            .find(va_whole + 4 * PG)
            .is_some_and(|(_, m)| !m.allow_cont));

        let _ = pt.unmap_range(va_whole, CONT_SIZE);
        let _ = pt.unmap_range(va_sparse, CONT_SIZE);
        PgTable::free_pt_pages(p, pt.take_freed_pt());
        Ok(())
    }
}

/// These run the driver's own `Vm`, `Uat` and `FileQuota`. The rig stands in for the rest: which
/// process submits, which queues have work, and what firmware reports.
#[kernel::macros::kunit_tests(aurora_vm_asid)]
pub(crate) mod asid_tests {
    use super::*;
    use crate::chip::{lookup_by_id, CHIPS};
    use crate::driver::AuroraDrmDriver;
    use crate::file::lend_idle;
    use core::cell::Cell;
    use kernel::drm::UnregisteredDevice;
    use kernel::platform;

    /* As the `assert!`s of a test, which outside of one would stop the kernel. */
    macro_rules! ensure_eq {
        ($left:expr, $right:expr) => {
            kernel::kunit_assert_eq!("aurora_vm_asid", $left, $right)
        };
    }

    const M1_MAX: u32 = 0x6001;
    const COMPOSITOR: usize = 9;

    /// A platform device with no driver.
    struct Parent(*mut bindings::platform_device);

    impl Parent {
        fn new() -> Result<Self> {
            let info = bindings::platform_device_info {
                name: c"aurora-asid-kunit".as_char_ptr(),
                id: -2, /* PLATFORM_DEVID_AUTO */
                dma_mask: u64::MAX,
                ..Default::default()
            };
            // SAFETY: `info` is valid for the call, which copies what it keeps.
            let pdev = unsafe { bindings::platform_device_register_full(&info) };
            Ok(Self(kernel::error::from_err_ptr(pdev)?))
        }

        fn device(&self) -> &platform::Device<Bound> {
            // SAFETY: the device is registered until `drop`, and nothing can unbind it: no
            // driver has its name. `platform::Device` is a transparent `platform_device`.
            unsafe { &*self.0.cast() }
        }
    }

    impl Drop for Parent {
        fn drop(&mut self) {
            // SAFETY: `new` registered it.
            unsafe { bindings::platform_device_unregister(self.0) };
        }
    }

    /// A queue as its VM counts it (`QueueAttach`), without firmware to wait for at the end.
    struct TestQueue(Arc<Vm>);

    impl TestQueue {
        fn new(process: &Process, vm: Arc<Vm>, witnessed: u64, names: u64) -> Result<Self> {
            vm.attach_queue(process, witnessed, names)?;
            Ok(Self(vm))
        }
    }

    impl Drop for TestQueue {
        fn drop(&mut self) {
            count_queue_out(&self.0.active_queues, &self.0.quarantined, false, || ());
            self.0.detach_binding();
        }
    }

    struct Client {
        attach: Option<TestQueue>,
        vm: Arc<Vm>,
        process: usize,
        /// Its queue has work until then.
        busy_until: Cell<u64>,
    }

    /// The fields drop in this order: a VM before the devices that its status page is on.
    pub(crate) struct Rig {
        clients: KVec<Client>,
        uat: Arc<Uat>,
        quota: Arc<FileQuota>,
        ledger: Arc<gem::Ledger>,
        mem: Arc<gem::FileMem>,
        spec: &'static ChipSpec,
        pick: Cell<(u64, u64)>,
        now: Cell<u64>,
        /// What ends the wait for an ASID (`AsidSource::check`).
        pub(crate) stopped: Cell<Option<Error>>,
        wait_ms: u32,
        checks: Cell<u32>,
        ddev: UnregisteredDevice<AuroraDrmDriver>,
        parent: Parent,
    }

    impl Rig {
        fn new(spec: &'static ChipSpec) -> Result<Self> {
            let parent = Parent::new()?;
            Ok(Self {
                clients: KVec::new(),
                uat: Uat::new(core::ptr::null_mut(), spec)?,
                quota: FileQuota::new(spec)?,
                ledger: Arc::new(
                    gem::Ledger::new(1 << 30, 1 << 30).with_private_heap(1 << 31),
                    GFP_KERNEL,
                )?,
                mem: Arc::new(gem::FileMem::new(), GFP_KERNEL)?,
                spec,
                pick: Cell::new((u64::MAX, 0)),
                now: Cell::new(1),
                stopped: Cell::new(None),
                wait_ms: 0,
                checks: Cell::new(0),
                ddev: UnregisteredDevice::new(parent.device(), Ok(()))?,
                parent,
            })
        }

        fn vm(&self) -> Result<Arc<Vm>> {
            let claim = self.quota.claim(QuotaKind::VmObject)?;
            /* The file is only a tag of who may map the status page. */
            let file = core::ptr::NonNull::dangling().as_ptr();
            Vm::new(
                &self.ddev, core::ptr::null_mut(), file, self.spec, self.uat.clone(),
                self.quota.clone(), claim, &self.ledger, &self.mem, 1, 0, 0,
            )
        }

        /// `n` more clients of `process`, each with one idle queue. Returns the first.
        fn open(&mut self, process: usize, n: usize) -> Result<usize> {
            let first = self.clients.len();
            for _ in 0..n {
                let vm = self.vm()?;
                let (witnessed, names) = self.pick.get();
                let attach =
                    TestQueue::new(&Process::fake(process), vm.clone(), witnessed, names)?;
                self.clients.push(
                    Client { attach: Some(attach), vm, process, busy_until: Cell::new(0) },
                    GFP_KERNEL,
                )?;
            }
            Ok(first)
        }

        pub(crate) fn dev(&self) -> &Device<Bound> {
            self.parent.device().as_ref()
        }

        /// 64 clients on M1. All but the last have an ASID, and work that does not end.
        pub(crate) fn all_busy() -> Result<Self> {
            let mut rig = m1_rig()?;
            rig.open(1, 40)?;
            rig.open(2, 24)?;
            for c in rig.clients.iter() {
                c.busy_until.set(u64::MAX);
            }
            Ok(rig)
        }

        /// The VM of the last client, and what its kicks get an ASID from.
        pub(crate) fn last(&self) -> Result<(&Vm, TestAsids<'_>)> {
            let c = self.clients.last().ok_or(EINVAL)?;
            Ok((&*c.vm, TestAsids(self, c.process)))
        }

        fn asid(&self, i: usize) -> u32 {
            self.clients[i].vm.asid()
        }

        /// A kick of client `i` that keeps it busy for `work`.
        fn submit(&self, i: usize, work: u64) -> Result {
            let c = &self.clients[i];
            drop(c.vm.enter_gpu(self.dev(), Some(&TestAsids(self, c.process)))?);
            let now = self.now.get() + 1;
            self.now.set(now);
            /* The timer may read the same for two submits in a row. */
            c.vm.last_submit.store(now, Ordering::Relaxed);
            c.busy_until.set(now + work);
            Ok(())
        }

        fn lend(&self, i: usize, ask: &AsidAsk<'_>) -> bool {
            self.clients[i].vm.lend_asid(ask, || self.pick.get(), |n| self.drained(i, n)).is_some()
        }

        /// As `file::queues_drained`.
        fn drained(&self, i: usize, attached: u32) -> bool {
            let c = &self.clients[i];
            c.busy_until.get() <= self.now.get() && attached == u32::from(c.attach.is_some())
        }

        /// How many VMs are bound. No two share an ASID, a VM without one is closed, and each
        /// process counts for as many as it has.
        fn check(&self) -> usize {
            let mut seen = 0u64;
            let mut held = [0u32; 16];
            for c in self.clients.iter() {
                let asid = c.vm.asid();
                let inner = c.vm.inner.lock();
                ensure_eq!(inner.binding.asid(), asid);
                ensure_eq!(inner.binding_claim.is_some(), (asid != 0));
                if asid == 0 {
                    ensure_eq!(c.vm.residency.closed(), true);
                    continue;
                }
                ensure_eq!(seen & (1u64 << asid), 0);
                seen |= 1u64 << asid;
                held[c.process] += 1;
            }
            for (process, &n) in held.iter().enumerate() {
                ensure_eq!(self.quota.held_by(&Process::fake(process), QuotaKind::Vm), n);
            }
            ensure_eq!(self.uat.taken_asids(), seen);
            seen.count_ones() as usize
        }
    }

    /// The ASIDs a kick of a process gets, without waiting for one.
    pub(crate) struct TestAsids<'a>(&'a Rig, usize);

    impl AsidSource for TestAsids<'_> {
        fn process(&self) -> Process {
            Process::fake(self.1)
        }

        fn pick_state(&self) -> (u64, u64) {
            self.0.pick.get()
        }

        fn lend(&self, ask: &AsidAsk<'_>) -> Option<QuotaClaim> {
            let rig = self.0;
            let mut items = KVec::new();
            for (i, c) in rig.clients.iter().enumerate() {
                items.push((i, &c.vm), GFP_KERNEL).ok()?;
            }
            lend_idle(
                &items,
                |(_, vm)| vm,
                ask,
                || rig.pick.get(),
                |(i, _), attached| rig.drained(*i, attached),
            )
        }

        fn check(&self) -> Result {
            self.0.checks.set(self.0.checks.get() + 1);
            self.0.stopped.get().map_or(Ok(()), Err)
        }

        fn wait_ms(&self) -> u32 {
            self.0.wait_ms
        }
    }

    fn m1_rig() -> Result<Rig> {
        Rig::new(lookup_by_id(M1_MAX).ok_or(ENODEV)?)
    }

    #[test]
    fn test_queues_open_past_last_asid() -> Result {
        let rig = m1_rig()?;
        /* One process, whose share of the 63 ASIDs is 56. */
        let mut open = KVec::new();
        for n in 1..=100usize {
            let vm = rig.vm()?;
            let queue = TestQueue::new(&Process::current(), vm.clone(), u64::MAX, 0);
            assert_eq!(queue.as_ref().err().copied(), None);
            assert_eq!((vm.asid() != 0), (n <= 56));
            open.push((queue?, vm), GFP_KERNEL)?;
        }
        Ok(())
    }

    #[test]
    fn test_clients_share_asids() -> Result {
        let mut rig = m1_rig()?;
        for process in 1..=3 {
            rig.open(process, 40)?;
        }
        assert_eq!(rig.check(), 63);
        /* 120 clients submit in any order, with up to 20 of them busy: each gets an ASID, and
         * no busy one loses its own. */
        let mut seed = 0x9e37_79b9_7f4a_7c15u64;
        let mut below = |n: u64| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed % n
        };
        for _ in 0..2_000 {
            let i = below(120) as usize;
            assert_eq!(rig.submit(i, below(20)).err(), None);
            assert!(rig.asid(i) != 0);
            for c in rig.clients.iter().filter(|c| c.busy_until.get() > rig.now.get()) {
                assert!(c.vm.asid() != 0);
            }
            rig.check();
        }
        /* The one idle longest goes first. */
        rig.now.set(10_000);
        let last = |i: usize| rig.clients[i].vm.last_submit.load(Ordering::Relaxed);
        let ask = AsidAsk { process: &Process::fake(4), high: false, own_only: false };
        let bound = (0..120).filter(|&i| rig.asid(i) != 0);
        let oldest = bound.min_by_key(|&i| last(i)).ok_or(EINVAL)?;
        let asid = rig.asid(oldest);
        assert!(TestAsids(&rig, 4).lend(&ask).is_some());
        assert_eq!(rig.asid(oldest), 0);
        assert_eq!(rig.uat.taken_asids() & (1u64 << asid), 0);
        rig.check();
        /* Closing the queue of a VM without an ASID returns nothing. */
        rig.clients[oldest].attach = None;
        assert_eq!(rig.clients[oldest].vm.active_queues.load(Ordering::Relaxed), 0);
        rig.check();
        Ok(())
    }

    #[test]
    fn test_process_at_its_share_takes_its_own() -> Result {
        let mut rig = m1_rig()?;
        let hog = rig.open(1, 41)?;
        let other = rig.open(2, 20)?;
        /* The other process submitted first, and 2 ASIDs are free. */
        for i in other..other + 20 {
            rig.submit(i, 0)?;
        }
        for i in hog..hog + 41 {
            rig.submit(i, 0)?;
        }
        assert_eq!(rig.check(), 61);
        let late = rig.open(1, 1)?;
        assert_eq!(rig.asid(late), 0);
        /* It takes the ASID of its own oldest VM, and only that one. */
        rig.submit(late, 0)?;
        assert!(rig.asid(late) != 0);
        assert_eq!(rig.asid(hog), 0);
        assert_eq!(rig.check(), 61);
        assert!((other..other + 20).all(|i| rig.asid(i) != 0));
        /* With its own all busy it gets none, and the idle VMs of the other keep theirs. */
        for c in rig.clients.iter().filter(|c| c.process == 1) {
            c.busy_until.set(u64::MAX);
        }
        assert_eq!(rig.submit(hog, 0).err(), Some(ENOSPC));
        assert_eq!(rig.check(), 61);
        assert!((other..other + 20).all(|i| rig.asid(i) != 0));
        /* A process below its share takes the last free ones, then an idle one of any. */
        let small = rig.open(3, 3)?;
        rig.submit(small, 0)?;
        rig.submit(small + 1, 0)?;
        assert_eq!((rig.asid(small + 2), rig.check()), (0, 63));
        rig.submit(small + 2, 0)?;
        assert_eq!((rig.asid(other), rig.check()), (0, 63));
        Ok(())
    }

    #[test]
    fn test_busy_vm_gives_way() -> Result {
        let rig = Rig::all_busy()?;
        let vm = &rig.clients[0].vm;
        let waiters = &rig.uat.asid_waiters;
        /* Without a waiter, a turn has no end. */
        vm.asid_since.store(0, Ordering::Relaxed);
        assert!(!vm.asid_turn_over());
        /* One that gave up is not counted any more. */
        assert_eq!(rig.submit(63, 0).err(), Some(ENOSPC));
        assert_eq!(waiters.load(Ordering::Relaxed), 0);

        let waiter = AsidWaiter::new(waiters);
        assert!(vm.asid_turn_over());
        /* A VM with a HIGH queue, and one without an ASID, have nothing to give. */
        let high = HighQueue::new(vm.clone());
        assert!(!vm.asid_turn_over());
        drop(high);
        assert!(!rig.clients[63].vm.asid_turn_over());
        /* It could not drain in time: it keeps the ASID and has another turn. */
        assert_eq!(vm.yield_asid(&TestAsids(&rig, 1)).err(), None);
        assert!(vm.asid() != 0 && !vm.asid_turn_over());
        /* Drained, it lends to the waiter, and takes another one for its next submit. */
        rig.clients[0].busy_until.set(0);
        assert_eq!(rig.submit(63, 1_000).err(), None);
        assert_eq!((vm.asid(), rig.check()), (0, 63));
        assert!(!vm.asid_turn_over());
        rig.clients[5].busy_until.set(0);
        assert_eq!(rig.submit(0, 0).err(), None);
        assert!(vm.asid() != 0 && !vm.asid_turn_over());
        drop(waiter);
        assert_eq!(waiters.load(Ordering::Relaxed), 0);
        Ok(())
    }

    #[test]
    fn test_yield_on_stopped_gpu_leaves_error_to_kick() -> Result {
        let mut rig = Rig::all_busy()?;
        /* Give the wait a real deadline so the firmware check runs. */
        rig.wait_ms = 1_000;
        let vm = &rig.clients[0].vm;
        let _waiter = AsidWaiter::new(&rig.uat.asid_waiters);
        for stopped in [EIO, ENODEV] {
            vm.asid_since.store(0, Ordering::Relaxed);
            assert!(vm.asid_turn_over());
            rig.stopped.set(Some(stopped));
            /* Only KICK can report the error to the caller's out_syncs. */
            assert_eq!(vm.yield_asid(&TestAsids(&rig, 1)).err(), None);
            assert_eq!(rig.checks.replace(0), 1);
            assert!(vm.asid_since.load(Ordering::Relaxed) != 0);
        }
        Ok(())
    }

    #[test]
    fn test_high_vm_keeps_its_asid() -> Result {
        let mut rig = m1_rig()?;
        let screen = rig.open(COMPOSITOR, 1)?;
        let high = HighQueue::new(rig.clients[screen].vm.clone());
        rig.submit(screen, 0)?;
        let normal = rig.open(1, 31)?;
        rig.open(2, 31)?;
        for i in normal..normal + 62 {
            rig.submit(i, 1_000)?;
        }
        assert_eq!(rig.check(), 63);
        /* Only the compositor is idle, and it keeps its ASID. */
        let late = rig.open(3, 1)?;
        assert_eq!(rig.submit(late, 0).err(), Some(ENOSPC));
        assert!(rig.asid(screen) != 0);
        assert_eq!(rig.submit(screen, 0).err(), None);
        /* An idle VM without a HIGH queue goes first, for a HIGH one too. */
        rig.clients[normal + 7].busy_until.set(0);
        let second = rig.open(COMPOSITOR + 1, 1)?;
        let second_high = HighQueue::new(rig.clients[second].vm.clone());
        rig.submit(second, 0)?;
        assert_eq!(rig.asid(normal + 7), 0);
        assert!(rig.asid(screen) != 0);
        /* With no other left, HIGH takes from HIGH. */
        let third = rig.open(COMPOSITOR + 2, 1)?;
        let third_high = HighQueue::new(rig.clients[third].vm.clone());
        rig.submit(third, 0)?;
        assert_eq!(rig.asid(screen), 0);
        assert!(rig.asid(second) != 0);
        assert_eq!(rig.check(), 63);
        /* A process may take the ASID of its own HIGH VM. */
        let own = rig.open(COMPOSITOR + 1, 1)?;
        rig.submit(own, 1_000)?;
        assert_eq!(rig.asid(second), 0);
        assert!(rig.asid(third) != 0);
        /* Once its HIGH queue is gone, the VM is like the others. */
        assert_eq!(rig.submit(late, 0).err(), Some(ENOSPC));
        drop(third_high);
        rig.submit(late, 0)?;
        assert_eq!(rig.asid(third), 0);
        assert_eq!(rig.check(), 63);
        drop((high, second_high));
        Ok(())
    }

    #[test]
    fn test_teardown_keeps_asid() -> Result {
        let mut rig = m1_rig()?;
        rig.pick.set((1, 0));
        let ask = AsidAsk { process: &Process::fake(2), high: true, own_only: false };
        rig.open(1, 6)?;
        /* What a queue's teardown on another CPU leaves behind, while the VM is looked at
         * (`Queue::drop`): each keeps the ASID, and the VM stays open. */
        let teardown: [&dyn Fn(&Vm); 5] = [
            &|vm| vm.note_quarantine(),
            &|vm| vm.note_asid_fence(2),
            &|vm| rig.pick.set((1, 1u64 << vm.asid())),
            &|vm| vm.user_released.store(true, Ordering::Release),
            &|vm| {
                let fault = uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT;
                // SAFETY: the VM keeps its status page mapped.
                unsafe { core::ptr::write_volatile(&raw mut (*vm.status_page_ptr()).status, fault) }
            },
        ];
        for (i, step) in teardown.iter().enumerate() {
            let vm = &rig.clients[i].vm;
            assert!(vm.asid() != 0);
            let lent = vm.lend_asid(&ask, || rig.pick.get(), |attached| {
                step(vm);
                rig.drained(i, attached)
            });
            assert!(lent.is_none());
            assert!(vm.asid() != 0);
            assert!(!vm.residency.closed());
            rig.pick.set((1, 0));
        }
        /* So does a queue that is attached but not in the file's list, or no longer... */
        let vm = &rig.clients[5].vm;
        vm.active_queues.fetch_add(1, Ordering::Relaxed);
        assert!(!rig.lend(5, &ask));
        vm.active_queues.fetch_sub(1, Ordering::Relaxed);
        /* ...and a submit in progress. */
        let lease = vm.enter_gpu(rig.dev(), None)?;
        assert!(!rig.lend(5, &ask));
        drop(lease);
        assert!(!vm.residency.closed());
        assert!(vm.asid() != 0);
        /* With none of these the ASID goes. A fence that firmware has met does not hold it. */
        vm.note_asid_fence(1);
        assert!(rig.lend(5, &ask));
        assert_eq!(vm.asid(), 0);
        assert!(vm.residency.closed());
        assert!(!rig.lend(5, &ask));
        Ok(())
    }

    #[test]
    fn test_parked_vm_lends_only_after_release() -> Result {
        let mut rig = Rig::all_busy()?;
        let parked = KBox::pin_init(
            ParkedVms::new(KVec::with_capacity(crate::chip::MAX_ASIDS, GFP_KERNEL)?),
            GFP_KERNEL,
        )?;
        let vm = rig.clients[0].vm.clone();
        let asid = vm.asid();
        /* The last queue closes before firmware has finished with the VM. */
        assert!(parked.settle(&vm, |_| ParkVerdict::Keep));
        rig.clients[0].attach = None;
        rig.clients[0].busy_until.set(0);
        assert_eq!(rig.submit(63, 0).err(), Some(ENOSPC));
        assert_eq!((vm.asid(), rig.check()), (asid, 63));

        /* A queue reopens before the parked list is scanned. */
        rig.clients[0].attach = Some(TestQueue::new(&Process::fake(1), vm.clone(), u64::MAX, 0)?);
        parked.reclaim(|_| ParkVerdict::Release);
        assert!(parked.is_empty() && !vm.is_quarantined());
        assert_eq!((vm.asid(), rig.check()), (asid, 63));

        /* Now it can lend. Closing the old queue must leave the borrower's ASID live. */
        rig.submit(63, 1)?;
        assert_eq!(vm.inner.lock().pt.live_asid, 0);
        rig.clients[0].attach = None;
        assert_eq!((vm.asid(), rig.asid(63), rig.check()), (0, asid, 63));
        assert!(rig.uat.asid_is_live(asid));
        Ok(())
    }

    #[test]
    fn test_worker_takes_no_asid() -> Result {
        let mut rig = m1_rig()?;
        rig.open(1, 1)?;
        let vm = rig.clients[0].vm.clone();
        /* A worker enters a VM that has its ASID, also after its idle memory went. */
        assert_eq!(vm.enter_gpu(rig.dev(), None).err(), None);
        vm.residency.note_evicted();
        assert_eq!(vm.enter_gpu(rig.dev(), None).err(), None);
        assert!(!vm.residency.closed());
        /* Once lent, it takes none, though all are free. */
        let ask = AsidAsk { process: &Process::fake(2), high: false, own_only: false };
        assert!(rig.lend(0, &ask));
        assert_eq!(vm.enter_gpu(rig.dev(), None).err(), Some(ENOLINK));
        assert_eq!((vm.asid(), rig.check()), (0, 0));
        assert_eq!(rig.quota.held(QuotaKind::Vm), 0);
        /* The next kick does, for its process. */
        rig.submit(0, 0)?;
        assert_eq!(rig.check(), 1);
        assert_eq!(vm.enter_gpu(rig.dev(), None).err(), None);
        Ok(())
    }

    #[test]
    fn test_only_tier3_opens_without_asid() -> Result {
        let mut tier3 = 0;
        for spec in CHIPS.iter() {
            let rig = Rig::new(spec)?;
            while rig.uat.alloc_asid(0, u64::MAX, 0, 1).is_ok() {}
            let vm = rig.vm()?;
            let queue = TestQueue::new(&Process::fake(1), vm.clone(), u64::MAX, 0);
            let queues = vm.active_queues.load(Ordering::Relaxed);
            assert_eq!(vm.asid(), 0);
            assert_eq!(rig.quota.held_by(&Process::fake(1), QuotaKind::Vm), 0);
            if spec.is_tier3() {
                tier3 += 1;
                assert_eq!(queue.as_ref().err().copied(), None);
                assert_eq!((queues, vm.residency.closed()), (1, true));
            } else {
                assert_eq!(queue.as_ref().err().copied(), Some(ENOSPC));
                assert_eq!((queues, vm.residency.closed()), (0, false));
                assert_eq!(vm.inner.lock().binding.queues, 0);
            }
            drop(queue);
            assert_eq!(vm.active_queues.load(Ordering::Relaxed), 0);
        }
        assert!(tier3 > 0 && tier3 < CHIPS.len());
        Ok(())
    }
}

#[kernel::macros::kunit_tests(aurora_vm_scs_map)]
mod scs_map_tests {
    use super::{
        classic_scs_pool_gva, classic_scs_pte, classic_scs_ranges, classic_scs_render_ranges,
        unmap_ranges, Vm, CLASSIC_SCS_RENDER_POOL_GVA,
    };
    use crate::chip::PAGE_SIZE;
    use crate::uat::{PgTable, Uat, PTE_GPU_CACHED_RW, PTE_GPU_SHARED_RW};
    use core::sync::atomic::Ordering;
    use kernel::prelude::*;

    const PG: u64 = PAGE_SIZE as u64;
    const SEEDS: u32 = 95 * 512;

    /// Pages mapped at the start of range `i`: a few of the pool, one of everything else.
    const fn page_count(i: usize) -> usize {
        if i == 0 {
            4
        } else {
            1
        }
    }

    fn phys(i: usize, page: usize) -> u64 {
        0x4000_0000 + (i * page_count(0) + page) as u64 * PG
    }

    fn map(pt: &mut PgTable, ranges: &[(u64, u64)], pte: fn(usize) -> u64) -> Result {
        let backing: [[u64; page_count(0)]; 6] =
            core::array::from_fn(|i| core::array::from_fn(|page| phys(i, page)));
        let pages: [&[u64]; 6] = core::array::from_fn(|i| &backing[i][..page_count(i)]);
        Vm::map_ranges(pt, ranges, &pages[..ranges.len()], pte)
    }

    /// Whether every page `map` mapped has the attributes `pte` of its range.
    fn mapped_as(pt: &PgTable, ranges: &[(u64, u64)], pte: fn(usize) -> u64) -> bool {
        ranges.iter().enumerate().all(|(i, &(va, _))| {
            (0..page_count(i))
                .all(|page| pt.lookup(va + page as u64 * PG) == phys(i, page) | pte(i))
        })
    }

    #[test]
    fn test_scs_pool_cached_records_shared() -> Result {
        let compute = classic_scs_ranges(1, SEEDS);
        let render = classic_scs_render_ranges(SEEDS);
        assert_eq!(compute[0].0, classic_scs_pool_gva(1));
        assert_eq!(render[0].0, CLASSIC_SCS_RENDER_POOL_GVA);
        for ranges in [&compute[..], &render[..]] {
            let mut pt = PgTable::new(core::ptr::null_mut())?;
            map(&mut pt, ranges, classic_scs_pte)?;
            assert!(mapped_as(&pt, ranges, |i| {
                [
                    PTE_GPU_CACHED_RW, /* pool */
                    PTE_GPU_SHARED_RW, /* free list */
                    PTE_GPU_SHARED_RW, /* page list */
                    PTE_GPU_SHARED_RW, /* preemption buffer, or a render's auxiliary page */
                    PTE_GPU_SHARED_RW, /* context store */
                    PTE_GPU_SHARED_RW, /* auxiliary page */
                ][i]
            }));
            for &(va, size) in ranges {
                let _ = pt.unmap_range(va, size);
            }
            PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());
        }
        Ok(())
    }

    #[test]
    fn test_scs_teardown_downgrades_first() -> Result {
        let spec = crate::chip::lookup_by_id(0x8132).ok_or(ENODEV)?;
        let uat = Uat::new(core::ptr::null_mut(), spec)?;
        let tlbis = || uat.tlbi_count.load(Ordering::Relaxed);
        for ranges in [
            &classic_scs_ranges(0, SEEDS)[..],
            &classic_scs_render_ranges(SEEDS)[..],
        ] {
            let mut pt = PgTable::new(core::ptr::null_mut())?;
            map(&mut pt, ranges, classic_scs_pte)?;
            let before = tlbis();
            let mut steps = 0u64;
            let freed = unmap_ranges(&uat, ranges, |step| {
                /* One TLBI separates the steps. The second starts with every leaf still mapped
                 * and none cached. */
                assert_eq!(tlbis() - before, steps);
                if steps == 1 {
                    assert!(mapped_as(&pt, ranges, |_| PTE_GPU_SHARED_RW));
                }
                step(&mut pt);
                steps += 1;
                2
            });
            assert_eq!(steps, 2);
            assert_eq!(tlbis() - before, 2);
            for &(va, _) in ranges {
                assert_eq!(pt.lookup(va), 0);
            }
            PgTable::free_pt_pages(core::ptr::null_mut(), freed);

            /* Uncached leaves need only the second TLBI, and a VM without an ASID neither. */
            for (asid, expected) in [(2u32, 1u64), (0, 0)] {
                map(&mut pt, ranges, |_| PTE_GPU_SHARED_RW)?;
                let before = tlbis();
                let freed = unmap_ranges(&uat, ranges, |step| {
                    step(&mut pt);
                    asid
                });
                assert_eq!(tlbis() - before, expected);
                PgTable::free_pt_pages(core::ptr::null_mut(), freed);
            }
        }
        Ok(())
    }
}

#[kernel::macros::kunit_tests(aurora_vm_drop)]
mod vm_drop_tests {
    use super::{
        complete_vm_drop, count_queue_out, AsidBinding, ParkVerdict, Parkable, ParkedVms,
    };
    use crate::file::{FileQuota, QuotaClaim, QuotaKind};
    use crate::uat::{PgTable, Uat, PTE_GPU_SHARED_RW};
    use core::mem::ManuallyDrop;
    use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};
    use kernel::prelude::*;
    use kernel::sync::{new_mutex, Arc, Mutex};

    struct DropOrder<'a> {
        step: &'a AtomicU32,
        dropped_at: &'a AtomicU32,
    }

    impl Drop for DropOrder<'_> {
        fn drop(&mut self) {
            let s = self.step.fetch_add(1, Ordering::AcqRel) + 1;
            self.dropped_at.store(s, Ordering::Release);
        }
    }

    #[test]
    fn test_tier3_quarantined_vm_drop_preserves_asid_and_internal_pools() -> Result {
        let spec = crate::chip::lookup_by_id(0x6022).ok_or(ENODEV)?;
        assert!(spec.is_tier3());
        /* `Uat::new(null, tier3)` rejects missing DT `shared-l2`; use a synthetic TTB1-sharing
         * UAT controller while keeping Tier 3's 39-bit page table geometry and `is_tier3()`. */
        let uat_spec = crate::chip::lookup_by_id(0x6050).ok_or(ENODEV)?;
        let uat = Uat::new(core::ptr::null_mut(), uat_spec)?;
        uat.note_vm_created();

        let mut pt = ManuallyDrop::new(PgTable::new_user_with_l1(
            core::ptr::null_mut(),
            spec.uat_l1_entries(),
        )?);
        let internal_va = crate::v27_2_rt::TIER3_COMP_PREEMPT_LOWER_BASE;
        let internal_pa = 0x4000_0000u64;
        pt.map_fw_pages(internal_va, &[internal_pa], PTE_GPU_SHARED_RW)?;

        let (asid, _, _) = uat.alloc_asid(pt.l1_dma, 0, 0, 1)?;
        assert!(uat.asid_is_live(asid));

        let step = AtomicU32::new(0);
        let internal_dropped_at = AtomicU32::new(0);
        let pt_destroyed_at = AtomicU32::new(0);
        let evicted = AtomicU32::new(0);

        let kept = complete_vm_drop(
            &uat,
            1,
            spec.is_tier3(),
            true,
            false,
            asid,
            0,
            DropOrder {
                step: &step,
                dropped_at: &internal_dropped_at,
            },
            Uat::free_asid,
            || {
                evicted.fetch_add(1, Ordering::AcqRel);
            },
            || {
                let s = step.fetch_add(1, Ordering::AcqRel) + 1;
                pt_destroyed_at.store(s, Ordering::Release);
            },
        );

        assert!(kept);
        assert!(uat.address_space_leaked());
        assert_eq!(uat.live_vms(), 0);
        assert!(uat.asid_is_live(asid));
        assert_eq!(evicted.load(Ordering::Acquire), 1);
        assert_eq!(internal_dropped_at.load(Ordering::Acquire), 0);
        assert_eq!(pt_destroyed_at.load(Ordering::Acquire), 0);
        assert_eq!(pt.lookup(internal_va), internal_pa | PTE_GPU_SHARED_RW);

        /* A subsequent allocation must not recycle the quarantined ASID. */
        let (other_asid, _, _) = uat.alloc_asid(pt.l1_dma, 0, 0, 2)?;
        assert_ne!(other_asid, asid);

        /* Clean up test allocations so KUnit does not leak test pages. */
        assert!(uat.free_asid(other_asid, 0));
        assert!(uat.free_asid(asid, 0));
        // SAFETY: `pt` was kept alive by `complete_vm_drop` and both test ASIDs are now detached.
        unsafe { ManuallyDrop::drop(&mut pt) };
        Ok(())
    }

    #[test]
    fn test_vm_drop_retains_internal_pools_on_undrained_render_or_asid_fail() -> Result {
        let spec = crate::chip::lookup_by_id(0x8132).ok_or(ENODEV)?;
        assert!(!spec.is_tier3());

        for undrained_classic_render in [true, false] {
            let uat = Uat::new(core::ptr::null_mut(), spec)?;
            uat.note_vm_created();
            let mut pt = ManuallyDrop::new(PgTable::new_user_with_l1(
                core::ptr::null_mut(),
                spec.uat_l1_entries(),
            )?);
            let internal_va = 0x70_d000_0000u64;
            let internal_pa = 0x4100_0000u64;
            pt.map_fw_pages(internal_va, &[internal_pa], PTE_GPU_SHARED_RW)?;

            let (asid, _, _) = uat.alloc_asid(pt.l1_dma, 0, 0, 1)?;
            let step = AtomicU32::new(0);
            let internal_dropped_at = AtomicU32::new(0);
            let pt_destroyed_at = AtomicU32::new(0);
            let free_asid_called = AtomicU32::new(0);
            let evicted = AtomicU32::new(0);

            let kept = complete_vm_drop(
                &uat,
                2,
                spec.is_tier3(),
                false,
                undrained_classic_render,
                asid,
                0,
                DropOrder {
                    step: &step,
                    dropped_at: &internal_dropped_at,
                },
                |_, _, _| {
                    free_asid_called.fetch_add(1, Ordering::AcqRel);
                    false
                },
                || {
                    evicted.fetch_add(1, Ordering::AcqRel);
                },
                || {
                    let s = step.fetch_add(1, Ordering::AcqRel) + 1;
                    pt_destroyed_at.store(s, Ordering::Release);
                },
            );

            assert!(kept);
            assert!(uat.address_space_leaked());
            assert!(uat.asid_is_live(asid));
            assert_eq!(
                free_asid_called.load(Ordering::Acquire),
                u32::from(!undrained_classic_render)
            );
            assert_eq!(evicted.load(Ordering::Acquire), 1);
            assert_eq!(internal_dropped_at.load(Ordering::Acquire), 0);
            assert_eq!(pt_destroyed_at.load(Ordering::Acquire), 0);
            assert_eq!(pt.lookup(internal_va), internal_pa | PTE_GPU_SHARED_RW);

            assert!(uat.free_asid(asid, 0));
            // SAFETY: `pt` was kept alive by `complete_vm_drop` and `asid` is now detached.
            unsafe { ManuallyDrop::drop(&mut pt) };
        }
        Ok(())
    }

    #[test]
    fn test_vm_drop_releases_drained_classic_quarantined_and_clean_tier3() -> Result {
        for (chip_id, quarantined) in [(0x8132u32, true), (0x6002u32, false)] {
            let spec = crate::chip::lookup_by_id(chip_id).ok_or(ENODEV)?;
            let uat_spec = if spec.is_tier3() {
                crate::chip::lookup_by_id(0x6050).ok_or(ENODEV)?
            } else {
                spec
            };
            let uat = Uat::new(core::ptr::null_mut(), uat_spec)?;
            uat.note_vm_created();
            let mut pt = ManuallyDrop::new(PgTable::new_user_with_l1(
                core::ptr::null_mut(),
                spec.uat_l1_entries(),
            )?);
            let (asid, _, _) = uat.alloc_asid(pt.l1_dma, 0, 0, 1)?;
            assert!(uat.asid_is_live(asid));

            let step = AtomicU32::new(0);
            let internal_dropped_at = AtomicU32::new(0);
            let pt_destroyed_at = AtomicU32::new(0);
            let evicted = AtomicU32::new(0);

            let kept = complete_vm_drop(
                &uat,
                3,
                spec.is_tier3(),
                quarantined,
                false,
                asid,
                0,
                DropOrder {
                    step: &step,
                    dropped_at: &internal_dropped_at,
                },
                Uat::free_asid,
                || {
                    evicted.fetch_add(1, Ordering::AcqRel);
                },
                || {
                    let s = step.fetch_add(1, Ordering::AcqRel) + 1;
                    pt_destroyed_at.store(s, Ordering::Release);
                    // SAFETY: `free_asid` already detached `asid`.
                    unsafe { ManuallyDrop::drop(&mut pt) };
                },
            );

            assert!(!kept);
            assert!(!uat.address_space_leaked());
            assert_eq!(uat.live_vms(), 0);
            assert!(!uat.asid_is_live(asid));
            assert_eq!(evicted.load(Ordering::Acquire), 0);
            /* Page table must be torn down strictly before internal backing pools drop. */
            assert_eq!(pt_destroyed_at.load(Ordering::Acquire), 1);
            assert_eq!(internal_dropped_at.load(Ordering::Acquire), 2);
        }
        Ok(())
    }

    struct Counted(Arc<AtomicU32>);

    impl Drop for Counted {
        fn drop(&mut self) {
            self.0.fetch_add(1, Ordering::AcqRel);
        }
    }

    /// The parts of a Tier 3 `Vm` that its last queue and its drop release.
    #[pin_data(PinnedDrop)]
    struct TestVm {
        uat: Arc<Uat>,
        quarantined: AtomicBool,
        active_queues: AtomicU32,
        #[pin]
        binding: Mutex<(AsidBinding, Option<QuotaClaim>)>,
        #[pin]
        pools: Mutex<Option<Counted>>,
        tables_freed: Arc<AtomicU32>,
    }

    impl TestVm {
        fn queue_opened(&self) -> Result<u32> {
            let asid = self.binding.lock().0.attach(|| Err(EINVAL))?;
            self.active_queues.fetch_add(1, Ordering::AcqRel);
            Ok(asid)
        }

        fn queue_closed(&self) {
            let pinned = self.quarantined.load(Ordering::Acquire);
            let mut b = self.binding.lock();
            if b.0.detach(pinned, |asid| self.uat.free_asid(asid, 0)).is_some() {
                b.1 = None;
            }
        }
    }

    impl Parkable for TestVm {
        fn set_quarantined(&self, on: bool) {
            self.quarantined.store(on, Ordering::Release);
        }

        fn release_binding(&self) {
            let pinned = self.quarantined.load(Ordering::Acquire);
            let mut b = self.binding.lock();
            if b.0.release(pinned, |asid| self.uat.free_asid(asid, 0)).is_some() {
                b.1 = None;
            }
        }
    }

    #[pinned_drop]
    impl PinnedDrop for TestVm {
        fn drop(self: Pin<&mut Self>) {
            let asid = self.binding.lock().0.asid();
            let pools = self.pools.lock().take();
            complete_vm_drop(
                &self.uat,
                1,
                true,
                self.quarantined.load(Ordering::Acquire),
                false,
                asid,
                0,
                pools,
                Uat::free_asid,
                || {},
                || {
                    self.tables_freed.fetch_add(1, Ordering::AcqRel);
                },
            );
        }
    }

    struct ParkRig {
        uat: Arc<Uat>,
        quota: Arc<FileQuota>,
        pt: PgTable,
        parked: Pin<KBox<ParkedVms<TestVm>>>,
        pools_freed: Arc<AtomicU32>,
        tables_freed: Arc<AtomicU32>,
    }

    impl ParkRig {
        fn new() -> Result<Self> {
            let spec = crate::chip::lookup_by_id(0x6050).ok_or(ENODEV)?;
            Ok(Self {
                uat: Uat::new(core::ptr::null_mut(), spec)?,
                quota: FileQuota::new(spec)?,
                pt: PgTable::new_user_with_l1(core::ptr::null_mut(), spec.uat_l1_entries())?,
                parked: KBox::pin_init(
                    ParkedVms::new(KVec::with_capacity(crate::chip::MAX_ASIDS, GFP_KERNEL)?),
                    GFP_KERNEL,
                )?,
                pools_freed: Arc::new(AtomicU32::new(0), GFP_KERNEL)?,
                tables_freed: Arc::new(AtomicU32::new(0), GFP_KERNEL)?,
            })
        }

        /// A VM with one queue. Returns its ASID too.
        fn vm(&self) -> Result<(Arc<TestVm>, u32)> {
            let mut binding = AsidBinding::new();
            let claim = self.quota.claim(QuotaKind::Vm)?;
            let asid = binding.attach(|| Ok(self.uat.alloc_asid(self.pt.l1_dma, 0, 0, 1)?.0))?;
            self.uat.note_vm_created();
            let vm = Arc::pin_init(
                pin_init!(TestVm {
                    uat: self.uat.clone(),
                    quarantined: AtomicBool::new(false),
                    active_queues: AtomicU32::new(1),
                    binding <- new_mutex!((binding, Some(claim))),
                    pools <- new_mutex!(Some(Counted(self.pools_freed.clone()))),
                    tables_freed: self.tables_freed.clone(),
                }),
                GFP_KERNEL,
            )?;
            Ok((vm, asid))
        }

        fn claims(&self) -> u32 {
            self.quota.held(QuotaKind::Vm)
        }

        fn freed(&self) -> (u32, u32) {
            (
                self.pools_freed.load(Ordering::Acquire),
                self.tables_freed.load(Ordering::Acquire),
            )
        }
    }

    fn healthy(idle: bool) -> impl Fn(&TestVm) -> ParkVerdict {
        move |vm| {
            let quarantined = vm.quarantined.load(Ordering::Acquire);
            ParkVerdict::new(false, idle, quarantined, true, false)
        }
    }

    #[test]
    fn test_park_verdict() {
        use ParkVerdict::{Abandon, Keep, Release};
        for (halted, idle, quarantined, healthy, shutting_down, want) in [
            /* An expired wait does not matter once firmware is done. */
            (false, true, false, true, false, Release),
            (false, true, true, true, false, Release),
            (false, false, false, true, false, Keep),
            (false, false, true, true, false, Keep),
            /* A failed firmware clears its slots, which looks idle. */
            (false, true, true, false, false, Abandon),
            (false, false, false, false, false, Abandon),
            (false, true, false, false, false, Release),
            /* The driver's shutdown frees what is parked once firmware has stopped. */
            (false, true, true, false, true, Keep),
            (false, false, false, false, true, Keep),
            (true, false, true, false, true, Release),
        ] {
            assert_eq!(
                ParkVerdict::new(halted, idle, quarantined, healthy, shutting_down),
                want
            );
        }
    }

    #[test]
    fn test_tier3_quarantined_then_drained_frees_everything() -> Result {
        let rig = ParkRig::new()?;
        /* More rounds than there are user ASIDs. */
        for round in 1..=80 {
            let (vm, asid) = rig.vm()?;
            /* The queue's own wait expired, but the drain after it did not. */
            vm.set_quarantined(true);
            assert!(!rig.parked.settle(&vm, healthy(true)));
            vm.queue_closed();
            assert!(rig.parked.is_empty());
            assert!(!rig.uat.asid_is_live(asid));
            assert_eq!(rig.claims(), 0);
            drop(vm);
            assert_eq!(rig.freed(), (round, round));
        }
        assert_eq!(rig.uat.live_vms(), 0);
        assert!(!rig.uat.address_space_leaked());
        Ok(())
    }

    #[test]
    fn test_tier3_busy_vm_parks_until_drained() -> Result {
        let rig = ParkRig::new()?;
        let (vm, asid) = rig.vm()?;
        let (other, other_asid) = rig.vm()?;
        for v in [&vm, &other] {
            assert!(rig.parked.settle(v, healthy(false)));
            v.queue_closed();
        }
        drop(other);

        /* Both keep everything, their quota claims too, however often the worker looks. */
        rig.parked.reclaim(healthy(false));
        rig.parked.reclaim(healthy(false));
        assert!(!rig.parked.is_empty());
        assert!(rig.uat.asid_is_live(asid) && rig.uat.asid_is_live(other_asid));
        assert_eq!(rig.claims(), 2);
        assert_eq!(rig.freed(), (0, 0));

        /* A second queue on a parked VM keeps the ASID it finds, and does not park it twice. */
        let again = vm.queue_opened()?;
        assert_eq!(again, asid);
        assert!(rig.parked.settle(&vm, healthy(false)));
        vm.queue_closed();

        /* The VM userspace still has loses its ASID and claim, the other one goes for good. */
        rig.parked.reclaim(healthy(true));
        assert!(rig.parked.is_empty());
        assert!(!rig.uat.asid_is_live(asid) && !rig.uat.asid_is_live(other_asid));
        assert_eq!(rig.claims(), 0);
        assert_eq!(rig.freed(), (1, 1));
        drop(vm);
        assert_eq!(rig.freed(), (2, 2));
        assert_eq!(rig.uat.live_vms(), 0);
        assert!(!rig.uat.address_space_leaked());
        Ok(())
    }

    #[test]
    fn test_tier3_reclaim_spares_vm_with_new_queue() -> Result {
        let rig = ParkRig::new()?;
        let (vm, asid) = rig.vm()?;
        assert!(rig.parked.settle(&vm, healthy(false)));
        vm.queue_closed();
        vm.queue_opened()?;
        rig.parked.reclaim(healthy(true));
        assert!(rig.parked.is_empty());
        assert!(rig.uat.asid_is_live(asid));
        assert_eq!(rig.claims(), 1);

        /* The last queue then finds it idle. */
        assert!(!rig.parked.settle(&vm, healthy(true)));
        vm.queue_closed();
        assert!(!rig.uat.asid_is_live(asid));
        assert_eq!(rig.claims(), 0);
        Ok(())
    }

    /* A queue whose create fails can outlive the VM's other queues, and is then the last one. */
    #[test]
    fn test_tier3_failed_create_settles_vm() -> Result {
        let rig = ParkRig::new()?;
        for (timed_out, idle) in [(true, true), (true, false), (false, false)] {
            let (vm, asid) = rig.vm()?;
            vm.queue_opened()?;
            let mut settled = 0;
            let mut close = |timed_out: bool| {
                count_queue_out(&vm.active_queues, &vm.quarantined, timed_out, || {
                    settled += 1;
                    rig.parked.settle(&vm, healthy(idle));
                });
                vm.queue_closed();
                settled
            };
            assert_eq!(close(timed_out), 0);
            assert_eq!(close(false), 1);
            drop(vm);
            assert_eq!(rig.parked.is_empty(), idle);
            assert_eq!(rig.uat.asid_is_live(asid), !idle);
            assert_eq!(rig.claims(), u32::from(!idle));
            rig.parked.reclaim(healthy(true));
            assert!(!rig.uat.asid_is_live(asid));
            assert_eq!(rig.claims(), 0);
        }
        assert_eq!(rig.freed(), (3, 3));
        assert!(!rig.uat.address_space_leaked());
        Ok(())
    }

    #[test]
    fn test_tier3_failed_firmware_abandons_parked_vm() -> Result {
        let rig = ParkRig::new()?;
        let (vm, asid) = rig.vm()?;
        assert!(rig.parked.settle(&vm, healthy(false)));
        vm.queue_closed();
        drop(vm);
        rig.parked.reclaim(|vm| {
            let quarantined = vm.quarantined.load(Ordering::Acquire);
            ParkVerdict::new(false, true, quarantined, false, false)
        });
        assert!(rig.parked.is_empty());
        assert!(rig.uat.asid_is_live(asid));
        assert!(rig.uat.address_space_leaked());
        assert_eq!(rig.freed(), (0, 0));
        /* Nothing frees the ASID of an abandoned VM: detach it before `rig` frees its tables. */
        assert!(rig.uat.free_asid(asid, 0));
        Ok(())
    }
}
