// SPDX-License-Identifier: GPL-2.0-only
// Host model of the deferred VM_BIND TLB flush: `merge_tlbi_ranges` and
// `flush_deferred_tlbi` are pasted from mmu.rs, `may_be_global` from mem.rs.
#![allow(dead_code)]
use std::cell::RefCell;
use std::collections::BTreeSet;
use std::ops::{Deref, DerefMut};

const UAT_NUM_CTX: usize = 64;
const PAGE: u64 = 0x4000;
const UPPER: u64 = 1 << 63;

#[derive(Debug, Clone, PartialEq)]
enum Op {
    Sync,
    Range(u8, u64, u64),
    Asid(u8),
}
thread_local!(static OPS: RefCell<Vec<Op>> = RefCell::new(Vec::new()));
fn record(op: Op) {
    OPS.with(|o| o.borrow_mut().push(op));
}

mod mem {
    use super::{record, Op};
    pub fn sync() {
        record(Op::Sync);
    }
    pub fn tlbi_asid(asid: u8) {
        record(Op::Asid(asid));
    }
    pub fn tlbi_range(asid: u8, va: usize, len: usize) {
        record(Op::Range(asid, va as u64, len as u64));
    }
    pub fn tlbi_range_or_asid(asid: u8, va: usize, len: usize) {
        record(Op::Range(asid, va as u64, len as u64));
    }
    /* mem */
}

#[derive(Default)]
struct KVec(Vec<(u64, u64)>);
impl Deref for KVec {
    type Target = Vec<(u64, u64)>;
    fn deref(&self) -> &Vec<(u64, u64)> {
        &self.0
    }
}
impl DerefMut for KVec {
    fn deref_mut(&mut self) -> &mut Vec<(u64, u64)> {
        &mut self.0
    }
}

#[derive(Clone, Copy, PartialEq)]
enum UatFirmware {
    Handoff,
    PublishedRoots { no_peer: bool },
}
impl UatFirmware {
    fn is_no_peer(&self) -> bool {
        matches!(self, UatFirmware::PublishedRoots { no_peer: true })
    }
}
struct Roots(u64);
impl Roots {
    fn contexts_naming_root(&self, _: u64, _: bool) -> u64 {
        self.0
    }
}
struct UatInner {
    firmware: UatFirmware,
    m4_adopted: bool,
    contexts: u64,
}
impl UatInner {
    fn lock(&self) -> Roots {
        Roots(self.contexts)
    }
}
struct VmInner {
    deferred_tlbi: Option<KVec>,
    uat_inner: UatInner,
    slot: Option<u32>,
}
impl VmInner {
    fn slot(&self) -> Option<u32> {
        self.slot
    }
    fn ttb(&self) -> u64 {
        0
    }
    fn tlbi_range(&self, asid: u8, iova: u64, size: usize) {
        record(Op::Range(asid, iova, size as u64));
    }
    /* flush */
}

/* merge */

/// Flushes `ranges` with slot 7 and contexts 3 and 9 naming the root.
fn flush(ranges: &[(u64, u64)], firmware: UatFirmware) -> Vec<Op> {
    OPS.with(|o| o.borrow_mut().clear());
    let mut vm = VmInner {
        deferred_tlbi: Some(KVec(ranges.to_vec())),
        uat_inner: UatInner {
            firmware,
            m4_adopted: false,
            contexts: (1 << 3) | (1 << 9),
        },
        slot: Some(7),
    };
    vm.flush_deferred_tlbi();
    assert!(vm.deferred_tlbi.is_none());
    OPS.with(|o| o.borrow().clone())
}

fn pages(ranges: &[(u64, u64)]) -> BTreeSet<u64> {
    ranges
        .iter()
        .flat_map(|&(a, s)| (a / PAGE..(a + s).div_ceil(PAGE)).map(|p| p * PAGE))
        .collect()
}

/// Every input page is invalidated for each ASID, and range operations reach nothing else.
fn check_cover(ranges: &[(u64, u64)], ops: &[Op]) {
    let want = pages(ranges);
    for asid in [7u8, 3, 9] {
        if ops.contains(&Op::Asid(asid)) {
            continue;
        }
        let got: Vec<_> = ops
            .iter()
            .filter_map(|op| match *op {
                Op::Range(a, va, len) if a == asid => Some((va, len)),
                _ => None,
            })
            .collect();
        assert_eq!(pages(&got), want, "ASID {asid}");
    }
}

fn ranges_of(ops: &[Op], asid: u8) -> usize {
    ops.iter()
        .filter(|op| matches!(op, Op::Range(a, ..) if *a == asid))
        .count()
}

const PUBLISHED: UatFirmware = UatFirmware::PublishedRoots { no_peer: false };

#[test]
fn adjacent_tiles_merge_into_one_range() {
    // 1024 adjacent tiles, unbound in reverse order.
    let ranges: Vec<_> = (0..1024u64)
        .rev()
        .map(|i| (0x100_0000 + i * PAGE, PAGE))
        .collect();
    let ops = flush(&ranges, PUBLISHED);
    let span = Op::Range(7, 0x100_0000, 1024 * PAGE);
    assert_eq!(ops.iter().filter(|op| **op == span).count(), 1);
    for asid in [7, 3, 9] {
        assert_eq!(ranges_of(&ops, asid), 1);
    }
    check_cover(&ranges, &ops);
}

#[test]
fn unsorted_and_overlapping_ranges_merge_to_their_union() {
    let ranges = [
        (0x40_0000, 0x8000),
        (0x10_0000, 0x4000),
        (0x40_4000, 0x10000),
        (0x10_0000, 0x4000),
        (0x20_0000, 0x4000),
        (0x10_4000, 0x4000),
        (0x41_0000, 0),
    ];
    let ops = flush(&ranges, PUBLISHED);
    let slot: Vec<_> = ops
        .iter()
        .filter(|op| matches!(op, Op::Range(7, ..)))
        .cloned()
        .collect();
    assert_eq!(
        slot,
        [
            Op::Range(7, 0x10_0000, 0x8000),
            Op::Range(7, 0x20_0000, 0x4000),
            Op::Range(7, 0x40_0000, 0x14000)
        ]
    );
    check_cover(&ranges, &ops);
}

#[test]
fn more_than_64_merged_ranges_flush_each_asid_whole() {
    let gaps = |n: u64| -> Vec<_> { (0..n).map(|i| (0x100_0000 + i * 2 * PAGE, PAGE)).collect() };
    let ops = flush(&gaps(64), PUBLISHED);
    assert!(!ops.iter().any(|op| matches!(op, Op::Asid(_))));
    assert_eq!(ranges_of(&ops, 7), 64);
    let ops = flush(&gaps(65), PUBLISHED);
    assert_eq!(
        ops.iter().filter(|op| matches!(op, Op::Range(..))).count(),
        0
    );
    assert_eq!(
        ops.iter()
            .filter(|op| matches!(op, Op::Asid(_)))
            .cloned()
            .collect::<Vec<_>>(),
        [Op::Asid(7), Op::Asid(3), Op::Asid(9)]
    );
    // 130 tiles that merge into 65 runs also take the cutoff.
    let pairs: Vec<_> = (0..65u64)
        .flat_map(|i| {
            [
                (0x100_0000 + i * 3 * PAGE + PAGE, PAGE),
                (0x100_0000 + i * 3 * PAGE, PAGE),
            ]
        })
        .collect();
    assert!(flush(&pairs, PUBLISHED)
        .iter()
        .all(|op| !matches!(op, Op::Range(..))));
    // Under Handoff without adopted M4 roots only the slot is flushed.
    assert_eq!(
        flush(&gaps(65), UatFirmware::Handoff)
            .iter()
            .filter(|op| matches!(op, Op::Asid(_)))
            .count(),
        1
    );
}

#[test]
fn upper_half_ranges_are_never_flushed_by_asid() {
    let ranges: Vec<_> = (0..100u64).map(|i| (UPPER + i * 2 * PAGE, PAGE)).collect();
    let ops = flush(&ranges, PUBLISHED);
    assert!(!ops.iter().any(|op| matches!(op, Op::Asid(_))));
    check_cover(&ranges, &ops);
}

#[test]
fn barriers_bracket_the_slot_and_context_flushes() {
    let ops = flush(
        &[(0x10_0000, PAGE)],
        UatFirmware::PublishedRoots { no_peer: true },
    );
    assert_eq!(ops.first(), Some(&Op::Sync));
    assert_eq!(ops.last(), Some(&Op::Sync));
    assert!(flush(&[], PUBLISHED).is_empty());
}

#[test]
fn random_batches_invalidate_every_unmapped_page() {
    let mut seed = 0x2545_f491_4f6c_dd1d_u64;
    let mut rand = |n: u64| {
        seed = seed
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        (seed >> 33) % n
    };
    for _ in 0..2000 {
        let ranges: Vec<_> = (0..rand(150) + 1)
            .map(|_| (0x100_0000 + rand(400) * PAGE, (rand(4) + 1) * PAGE))
            .collect();
        let ops = flush(&ranges, PUBLISHED);
        check_cover(&ranges, &ops);
        assert!(ranges_of(&ops, 7) <= 64 && ranges_of(&ops, 7) <= ranges.len());
    }
}
