// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Start-full render UMA pool backing (`2048`-page permanent base + `6 x 1024`-page
//! detachable pieces = `8192` pages / 32 MiB), 5 s idle shrink (`8192 -> 2048`),
//! firmware-cache safety invariants, circular free-list re-grow math, and
//! high-water / proactive re-grow policy (pure functions).
//!
//! Hardware layout (G16G / T8132 and shared `Placement::Base` on G15S / T6030, G15G / T8122):
//! - `state` is a 16384-entry u64 circular ring buffer (`0x20000` bytes).
//! - UMA descriptor `+0x1c` = 16384 (ring capacity), `+0x20` = consumer/head index (mod 16384),
//!   `+0x24` = producer/tail index (mod 16384), `+0x2c` = total seeded page count,
//!   `+0x48` = valid pool-table row words (`8 * rows`), `+0x54` = ASC completion count
//!   (advances by +2 per render alongside `submitted`).
//! - Hardware DUPM + PTC reserves consume `3 * 96 + 1024 = 1312` pages (5.125 MiB).
//! - Starting full at `8192` pages (matching `uma_manager::SEEDS`) guarantees the first heavy
//!   render pass has full parameter-buffer headroom (avoiding TA-stage starvation that stalled
//!   the first render pair's `0x70` TA event on smaller initial pools). After [`IDLE_SHRINK_MS`]
//!   (5000 ms) of VM render quiescence, shrinking displaced base pools to `2048` pages returns
//!   24 MiB per shrunk allocator while staying safely above the 1312-page reserve floor.

/// Idle render quiescence delay in milliseconds before shrinking a full 32 MiB base render UMA
/// pool down to 8 MiB.
pub(crate) const IDLE_SHRINK_MS: u32 = 5000;

/// Permanent base backing for a shrinkable render UMA pool: 2048 x 4 KiB = 8 MiB (4 rows).
pub(crate) const BASE_PAGES: u32 = 2048;

/// Bytes in the permanent base backing (8 MiB).
pub(crate) const BASE_BYTES: usize = BASE_PAGES as usize * 0x1000;

/// Pages per 2 MiB `list` row (stride 64 bytes).
pub(crate) const ROW_PAGES: u32 = 512;

/// Number of 2 MiB `list` rows in the permanent 8 MiB base (`0..4`).
pub(crate) const BASE_ROWS: usize = (BASE_PAGES / ROW_PAGES) as usize;

/// Pages per detachable/re-growable UMA piece (4 MiB = 2 x 2 MiB `list` rows).
pub(crate) const PIECE_PAGES: u32 = 1024;

/// Bytes per detachable UMA piece (4 MiB).
pub(crate) const PIECE_BYTES: usize = PIECE_PAGES as usize * 0x1000;

/// Number of 2 MiB `list` rows covered by each 4 MiB piece.
pub(crate) const PIECE_ROWS: usize = (PIECE_PAGES / ROW_PAGES) as usize;

/// Full qualified render UMA pool size: 8192 x 4 KiB = 32 MiB (`2048` base + `6 x 1024` pieces).
pub(crate) const FULL_PAGES: u32 = 8192;

/// Total 2 MiB `list` rows in a full 32 MiB render UMA pool (`0..16`).
pub(crate) const FULL_ROWS: usize = (FULL_PAGES / ROW_PAGES) as usize;

/// Number of 4 MiB detachable pieces above the 8 MiB base (`(8192 - 2048) / 1024 = 6`).
pub(crate) const DETACH_PIECES: usize = ((FULL_PAGES - BASE_PAGES) / PIECE_PAGES) as usize;

/// Ring capacity of `state` (`0x20000 / 8`), matching descriptor `+0x1c`.
pub(crate) const RING_CAPACITY: u32 = 16384;

/// Bitmask for circular ring indices modulo [`RING_CAPACITY`].
pub(crate) const RING_MASK: u32 = RING_CAPACITY - 1;

/// Minimum hardware reserves: 3 engines x 96 PTC max + 1024 DUPM self reserve = 1312 pages.
#[allow(dead_code)]
pub(crate) const HW_RESERVE_PAGES: u32 = 3 * 96 + 1024;

/// Number of free pages currently queued in the circular `state` ring: `(w24 - w20) & 0x3fff`.
pub(crate) const fn ring_free(w20: u32, w24: u32) -> u32 {
    w24.wrapping_sub(w20) & RING_MASK
}

/// Producer cursor advance between two quiescent `+0x24` observations, modulo [`RING_CAPACITY`].
pub(crate) const fn ring_delta(prev_w24: u32, cur_w24: u32) -> u32 {
    cur_w24.wrapping_sub(prev_w24) & RING_MASK
}

/// Whole-descriptor quiescence check across all prepared/published renders on the VM.
pub(crate) const fn is_quiescent(submitted: u64, completed: u64, render_out: u32) -> bool {
    submitted == completed && render_out == 0
}

/// Whether the VM has been render-idle for at least `ms` milliseconds.
pub(crate) const fn idle_long(since: u64, now: u64, ms: u32) -> bool {
    ms != 0 && since != 0 && now >= since && now - since >= ms as u64 * 1_000_000
}

/// Remaining milliseconds before `idle_long(since, now, ms)` becomes true (0 if already due).
pub(crate) const fn remaining_idle_ms(since: u64, now: u64, ms: u32) -> u32 {
    if ms == 0 || since == 0 {
        return ms;
    }
    let need_ns = ms as u64 * 1_000_000;
    let elapsed = now.saturating_sub(since);
    if elapsed >= need_ns {
        0
    } else {
        let rem_ns = need_ns - elapsed;
        let rem_ms = rem_ns.div_ceil(1_000_000);
        if rem_ms > u32::MAX as u64 {
            u32::MAX
        } else {
            rem_ms as u32
        }
    }
}

/// Firmware-cache safety invariant required before host stores to a published (`FwCoherent`,
/// ASC-cached) render UMA descriptor (both shrink and re-grow):
/// - The physical PB/UMA allocator slot has no in-flight, pending, or quarantined work
///   (`slot_free`).
/// - Another lease has displaced this descriptor in firmware's global UMA table
///   (`slot_displaced`), so firmware no longer names or caches this descriptor.
pub(crate) const fn fw_cache_safe(slot_free: bool, slot_displaced: bool) -> bool {
    slot_free && slot_displaced
}

/// Verifies that the circular `state` ring is settled and valid before shrinking `backed`
/// back down to [`BASE_PAGES`].
pub(crate) const fn can_shrink(w20: u32, w24: u32, w2c: u32, backed: u32) -> bool {
    backed > BASE_PAGES
        && backed <= FULL_PAGES
        && backed % PIECE_PAGES == 0
        && w20 < RING_CAPACITY
        && w24 < RING_CAPACITY
        && w2c == backed
        && ring_free(w20, w24) == backed
}

/// Verifies that the circular `state` ring is settled and valid before appending a 4 MiB piece.
pub(crate) const fn can_append(w20: u32, w24: u32, w2c: u32, backed: u32) -> bool {
    backed >= BASE_PAGES
        && backed < FULL_PAGES
        && backed % PIECE_PAGES == 0
        && w20 < RING_CAPACITY
        && w24 < RING_CAPACITY
        && w2c == backed
        && ring_free(w20, w24) == backed
}

/// Splits an append of `count` entries starting at circular ring tail `tail` into at most two
/// contiguous `(start_index, len)` slices within `0..RING_CAPACITY` (handling wrap at 16384).
pub(crate) const fn append_ranges(tail: u32, count: u32) -> [(u32, u32); 2] {
    let start = tail & RING_MASK;
    let avail = RING_CAPACITY - start;
    if count <= avail {
        [(start, count), (0, 0)]
    } else {
        [(start, avail), (0, count - avail)]
    }
}

/// Circular ring tail after appending `count` entries at `tail`.
pub(crate) const fn next_tail(tail: u32, count: u32) -> u32 {
    tail.wrapping_add(count) & RING_MASK
}

/// Average UMA page churn per completed render since `last_completed`.
///
/// Each render advances descriptor `+0x54` (`completed`) by +2. Dividing `delta_w24` by the
/// number of retired renders prevents multi-frame pipelined bursts from falsely summing churn
/// across consecutive idle frames.
pub(crate) const fn per_render_churn(delta_w24: u32, completed: u64, last_completed: u64) -> u32 {
    let renders = completed.saturating_sub(last_completed) / 2;
    if renders == 0 {
        0
    } else {
        (delta_w24 as u64 / renders) as u32
    }
}

/// Whether per-render UMA ring churn exceeds half of [`BASE_PAGES`], requiring [`FULL_PAGES`].
pub(crate) const fn churn_needs_full(render_churn: u32) -> bool {
    render_churn > BASE_PAGES / 2
}

/// Fixed proactive re-grow policy for a shrunk render UMA pool.
///
/// - Normal single/double/triple-buffered desktop compositor frames with no heavy history
///   (`high_water <= BASE_PAGES`, `renders_in_batch <= 3`, `demand <= 3`, no extension render
///   tier, no PB heap growth, per-render churn `<= backed / 2`): stay at `backed` (`2048` pages).
/// - Pre-shrink heavy history (`high_water > BASE_PAGES`) or heavy signals (`pb_grown ||
///   ext_render || renders_in_batch >= 4 || demand >= 4 || render_churn > backed / 2`): pre-grow
///   directly to [`FULL_PAGES`] (8192 pages = 32 MiB) via circular-ring append before publishing.
pub(crate) const fn want_pages(
    backed: u32,
    high_water: u32,
    renders_in_batch: usize,
    demand: usize,
    ext_render: bool,
    pb_grown: bool,
    render_churn: u32,
) -> u32 {
    if backed >= FULL_PAGES {
        return FULL_PAGES;
    }
    if high_water > BASE_PAGES
        || pb_grown
        || ext_render
        || renders_in_batch >= 4
        || demand >= 4
        || render_churn > backed / 2
    {
        return FULL_PAGES;
    }
    backed
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn geometry_constants_match_m4_hardware() {
        assert_eq!(IDLE_SHRINK_MS, 5000);
        assert_eq!(BASE_PAGES, 2048);
        assert_eq!(BASE_BYTES, 8 * 1024 * 1024);
        assert_eq!(BASE_ROWS, 4);
        assert_eq!(PIECE_PAGES, 1024);
        assert_eq!(PIECE_BYTES, 4 * 1024 * 1024);
        assert_eq!(ROW_PAGES, 512);
        assert_eq!(PIECE_ROWS, 2);
        assert_eq!(FULL_PAGES, 8192);
        assert_eq!(FULL_ROWS, 16);
        assert_eq!(DETACH_PIECES, 6);
        assert_eq!(
            BASE_PAGES + DETACH_PIECES as u32 * PIECE_PAGES,
            FULL_PAGES
        );
        assert_eq!(RING_CAPACITY, 16384);
        assert_eq!(RING_MASK, 0x3fff);
        assert_eq!(HW_RESERVE_PAGES, 1312);
        assert!(BASE_PAGES > HW_RESERVE_PAGES);
    }

    #[test]
    fn idle_timing_and_remaining_ms() {
        assert!(!idle_long(0, 10_000_000_000, 5000));
        assert!(!idle_long(1_000_000_000, 10_000_000_000, 0));
        assert!(!idle_long(1_000_000_000, 5_999_999_999, 5000));
        assert!(idle_long(1_000_000_000, 6_000_000_000, 5000));
        assert_eq!(remaining_idle_ms(1_000_000_000, 3_500_000_000, 5000), 2500);
        assert_eq!(remaining_idle_ms(1_000_000_000, 6_000_000_000, 5000), 0);
        assert_eq!(remaining_idle_ms(0, 6_000_000_000, 5000), 5000);
    }

    #[test]
    fn fw_cache_safety_requires_slot_free_and_displacement() {
        assert!(!fw_cache_safe(false, true));
        assert!(!fw_cache_safe(false, false));
        assert!(!fw_cache_safe(true, false));
        assert!(fw_cache_safe(true, true));
    }

    #[test]
    fn can_shrink_and_can_append_enforce_ring_invariants() {
        assert!(can_shrink(0, 8192, 8192, 8192));
        assert!(can_shrink(12000, (12000 + 8192) & RING_MASK, 8192, 8192));
        assert!(!can_shrink(0, 2048, 2048, 2048));
        assert!(!can_shrink(0, 8191, 8192, 8192));
        assert!(!can_shrink(0, 8192, 8000, 8192));
        assert!(!can_shrink(16384, 8192, 8192, 8192));

        assert!(can_append(0, 2048, 2048, 2048));
        assert!(can_append(15872, 1536, 2048, 2048));
        assert!(!can_append(0, 8192, 8192, 8192));
        assert!(!can_append(0, 1024, 1024, 1024));
        assert!(!can_append(10, 2057, 2048, 2048));
    }

    #[test]
    fn per_render_churn_divides_by_retired_renders() {
        assert_eq!(ring_delta(16000, 1216), 1600);
        assert!(is_quiescent(18, 18, 0));
        assert!(!is_quiescent(18, 16, 0));
        assert!(!is_quiescent(18, 18, 1));
        // 4 pipelined frames (completed +8) with 1600 pages total churn = 400/render.
        assert_eq!(per_render_churn(1600, 18, 10), 400);
        // 1 heavy render (completed +2) with 1500 pages churn = 1500/render.
        assert_eq!(per_render_churn(1500, 12, 10), 1500);
        // Zero retired renders never divides by zero.
        assert_eq!(per_render_churn(1500, 10, 10), 0);
        assert_eq!(per_render_churn(1500, 11, 10), 0);
    }

    #[test]
    fn want_pages_preserves_high_water_and_ignores_light_compositor() {
        // Double-buffered and triple-buffered desktop frames without heavy history stay at 2048.
        assert_eq!(want_pages(2048, 2048, 1, 1, false, false, 0), 2048);
        assert_eq!(want_pages(2048, 2048, 1, 2, false, false, 400), 2048);
        assert_eq!(want_pages(2048, 2048, 2, 2, false, false, 400), 2048);
        assert_eq!(want_pages(2048, 2048, 1, 3, false, false, 1024), 2048);
        assert!(!churn_needs_full(1024));
        assert!(churn_needs_full(1025));

        // Pre-shrink heavy history (high_water == FULL_PAGES) pre-grows on first submit.
        assert_eq!(want_pages(2048, 8192, 1, 1, false, false, 0), 8192);

        // Heavy signals re-grow directly to FULL_PAGES (8192).
        assert_eq!(want_pages(2048, 2048, 1, 4, false, false, 0), 8192);
        assert_eq!(want_pages(2048, 2048, 4, 4, false, false, 0), 8192);
        assert_eq!(want_pages(2048, 2048, 1, 1, true, false, 0), 8192);
        assert_eq!(want_pages(2048, 2048, 1, 1, false, true, 0), 8192);
        assert_eq!(want_pages(2048, 2048, 1, 1, false, false, 1025), 8192);
    }

    #[test]
    fn full_lifecycle_start_full_shrink_and_regrow_bijection() {
        let pool_va: u64 = 0x70_1000_0000;
        let mut ring = [0u64; RING_CAPACITY as usize];
        let mut backed: u32 = FULL_PAGES;
        for i in 0..backed {
            ring[i as usize] = pool_va + u64::from(i) * 0x1000;
        }
        let mut w20: u32 = 0;
        let mut w24: u32 = FULL_PAGES;
        let mut w2c: u32 = FULL_PAGES;

        // Simulate heavy Render #1 churn while full, wrapping past 16384.
        for _ in 0..14000 {
            let p = ring[w20 as usize];
            w20 = (w20 + 1) & RING_MASK;
            ring[w24 as usize] = p;
            w24 = (w24 + 1) & RING_MASK;
        }
        assert!(can_shrink(w20, w24, w2c, backed));

        // Idle shrink: rewrite state[0..2048], reset w20=0, w24=2048, w2c=2048.
        for i in 0..BASE_PAGES {
            ring[i as usize] = pool_va + u64::from(i) * 0x1000;
        }
        w20 = 0;
        w24 = BASE_PAGES;
        w2c = BASE_PAGES;
        backed = BASE_PAGES;
        assert_eq!(ring_free(w20, w24), BASE_PAGES);

        // Simulate desktop churn at 2048 across wrap, then re-grow all 6 pieces back to 8192.
        for step in 0..DETACH_PIECES {
            for _ in 0..(15900 + step * 113) {
                let p = ring[w20 as usize];
                w20 = (w20 + 1) & RING_MASK;
                ring[w24 as usize] = p;
                w24 = (w24 + 1) & RING_MASK;
            }
            assert!(can_append(w20, w24, w2c, backed));
            let piece_va = pool_va + u64::from(backed) * 0x1000;
            let mut idx = 0u32;
            for (start, len) in append_ranges(w24, PIECE_PAGES) {
                for off in 0..len {
                    ring[(start + off) as usize] = piece_va + u64::from(idx) * 0x1000;
                    idx += 1;
                }
            }
            assert_eq!(idx, PIECE_PAGES);
            w24 = next_tail(w24, PIECE_PAGES);
            backed += PIECE_PAGES;
            w2c = backed;
        }
        assert_eq!(backed, FULL_PAGES);
        assert_eq!(ring_free(w20, w24), FULL_PAGES);

        // Verify exact bijection over all 8192 pages after shrink -> churn -> full re-grow.
        let mut seen = [false; FULL_PAGES as usize];
        for step in 0..FULL_PAGES {
            let addr = ring[((w20 + step) & RING_MASK) as usize];
            let idx = ((addr - pool_va) / 0x1000) as usize;
            assert!(idx < FULL_PAGES as usize && !seen[idx]);
            seen[idx] = true;
        }
        assert!(seen.iter().all(|&x| x));
    }
}
