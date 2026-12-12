#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Exercise compute kick installation with a busy VM and changing UAT contexts.

Compile the queue, object, mapping and UAT publication methods together.
Record the barriers and invalidations in order. The VM reservation is unavailable
throughout, including when a previously installed ring is installed again.
"""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ASAHI = Path(__file__).resolve().parents[2] / "drivers/gpu/drm/asahi"

MUTATIONS = {
    "lock-owner": ("let uat = &self.0.uat_inner;", "self.0.owner.lock_inner(); let uat = &self.0.uat_inner;"),
    "skip-low": ("low.publish_to_contexts()?;", ""),
    "lower-only": ("|| slot.ttb1.load(Ordering::Acquire) == expected", ""),
    "stale-contexts": ("uat.tlbi_context_mask(", "let contexts = *self.0.cached.get_or_init(|| contexts); uat.tlbi_context_mask("),
    "no-peer-asid": ("if no_peer {", "if no_peer && false {"),
    "skip-empty-sync": ("mem::sync();\n        if contexts == 0", "if contexts != 0 { mem::sync(); }\n        if contexts == 0"),
    "skip-handoff": ("for asid in 0..4 {", "for asid in 0..3 {"),
}


def item(source, anchor):
    assert source.count(anchor) == 1, anchor
    start = source.index(anchor)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def constants(source, *names):
    return "\n".join(re.search(rf"const {name}: [^;]+;", source)[0] for name in names)


def build(mutation=None):
    mmu = (ASAHI / "mmu.rs").read_text()
    obj = (ASAHI / "g17/object.rs").read_text()
    kick = (ASAHI / "g17/kick.rs").read_text().split("impl Queue {", 1)[1]
    wire = (ASAHI / "g17/fw/kick.rs").read_text()

    # Every mapping, including an alias split from a different VM's guard,
    # takes its root from the destination VM while its reservation is held.
    assert "root: u64," in item(mmu, "struct KernelMappingInner {")
    for path, count in (("mmu.rs", 4), ("mmu/m3.rs", 1), ("mmu/t8152.rs", 1)):
        source = (ASAHI / path).read_text()
        payloads = re.findall(r"(?<!struct )\bKernelMappingInner\s*\{([^{}]*)\}", source)
        assert len(payloads) == count, path
        for payload in payloads:
            assert "root: inner.ttb()," in payload, path

    src = HARNESS % {
        "constants": constants(mmu, "UAT_NUM_CTX", "TTBR_VALID", "TTBR_ASID_SHIFT")
        + "\n" + constants(wire, "KICK_SLOTS", "KICK_ENTRY_STRIDE", "KICK_RING_SIZE"),
        "firmware": item(mmu, "enum UatFirmware {"),
        "no_peer": item(mmu, "const fn is_no_peer("),
        "slot": item(mmu, "struct SlotTTBS {"),
        "tag": item(mmu, "const fn tagged_root("),
        "mask": item(mmu, "fn contexts_naming_root_in_either_half("),
        "tlbi": item(mmu.split("impl UatInner {", 1)[1], "fn tlbi_context_mask("),
        "mapping": "\n".join(item(mmu, f"pub(crate) fn {method}(&self)") for method in
                            ("iova", "size", "tracks_contexts", "publish_to_contexts")),
        "object": "\n".join(item(obj, f"fn {method}(&self)") for method in
                           ("gpu_va", "publish_to_contexts")),
        "queue": "\n".join(item(kick, f"fn {method}(&self)") for method in
                          ("low_va", "firmware_va", "prepare_compute_install")),
    }
    if mutation:
        old, new = MUTATIONS[mutation]
        assert src.count(old) == 1, mutation
        src = src.replace(old, new)
    return src


HARNESS = r"""
#![allow(dead_code, unused_variables)]
use std::cell::{OnceCell, RefCell};
use std::rc::Rc;
use std::sync::atomic::{AtomicU64, Ordering};
type Result = std::result::Result<(), i32>;
const EINVAL: i32 = -22;
%(constants)s

#[derive(Debug, PartialEq)]
enum Event { Sync, Range(u8, usize, usize), RangeOrAsid(u8, usize, usize) }
use Event::*;
mod mem {
    use super::*;
    thread_local! { static EVENTS: RefCell<Vec<Event>> = RefCell::new(Vec::new()); }
    pub fn sync() { EVENTS.with(|e| e.borrow_mut().push(Sync)); }
    pub fn tlbi_range(ctx: u8, va: usize, size: usize) {
        EVENTS.with(|e| e.borrow_mut().push(Range(ctx, va, size)));
    }
    pub fn tlbi_range_or_asid(ctx: u8, va: usize, size: usize) {
        EVENTS.with(|e| e.borrow_mut().push(RangeOrAsid(ctx, va, size)));
    }
    pub fn check(expected: &[Event]) { assert_eq!(EVENTS.with(|e| e.take()), expected); }
}

#[derive(Clone, Copy, PartialEq, Eq)]
%(firmware)s
impl UatFirmware { %(no_peer)s }
#[derive(Default)]
%(slot)s
%(tag)s
struct UatShared([SlotTTBS; UAT_NUM_CTX]);
impl UatShared {
    fn ttbs(&self) -> &[SlotTTBS; UAT_NUM_CTX] { &self.0 }
    %(mask)s
}
struct UatInner { firmware: UatFirmware, shared: UatShared }
impl UatInner {
    fn lock(&self) -> &UatShared {
        assert!(self.firmware != UatFirmware::Handoff);
        &self.shared
    }
    %(tlbi)s
    fn set(&self, ctx: usize, lower: u64, upper: u64) {
        let tag = |root| if root == 0 { 0 } else { tagged_root(root, ctx) };
        self.shared.0[ctx].ttb0.store(tag(lower), Ordering::Release);
        self.shared.0[ctx].ttb1.store(tag(upper), Ordering::Release);
    }
}

struct Reservation;
impl Reservation {
    fn lock_inner(&self) { panic!("kick publication waited for the VM reservation"); }
}
struct Node {
    uat_inner: Rc<UatInner>, owner: Reservation, root: u64,
    va: usize, mapped_size: usize, cached: OnceCell<u64>,
}
impl Node { fn start(&self) -> u64 { self.va as u64 } }
struct KernelMapping(Node);
impl KernelMapping { %(mapping)s }
struct KernelObject { mapping: Option<KernelMapping> }
impl KernelObject { %(object)s }
struct Ring { storage: Storage }
struct Storage { low: KernelMapping, high: KernelObject }
enum Backing { Compute { high: KernelMapping, low: KernelObject }, Render(Ring) }
struct Queue { backing: Backing }
impl Queue { %(queue)s }

const L: u64 = 0x4000;
const H: u64 = 0x8000;
const LOW: usize = 0x1000_0000;
const HIGH: usize = 0xffff_0000_1000_0000;
const N: usize = KICK_RING_SIZE;
fn ring(firmware: UatFirmware) -> (Rc<UatInner>, Queue) {
    let uat = Rc::new(UatInner { firmware, shared: UatShared(std::array::from_fn(|_| SlotTTBS::default())) });
    let mapping = |root, va| KernelMapping(Node {
        uat_inner: uat.clone(), owner: Reservation, root, va, mapped_size: N, cached: OnceCell::new(),
    });
    let low = KernelObject { mapping: Some(mapping(L, LOW)) };
    let high = mapping(H, HIGH);
    (uat, Queue { backing: Backing::Compute { high, low } })
}

fn main() {
    let (uat, queue) = ring(UatFirmware::PublishedRoots { secondary_root_offset: None });
    uat.set(0, L, H);
    uat.set(1, L, L); // Both halves name one root. Invalidate this ASID once.
    uat.set(63, 0, H);
    // Right address, wrong ASID tag.
    uat.shared.0[3].ttb1.store(tagged_root(H, 2), Ordering::Release);
    queue.prepare_compute_install().unwrap();
    mem::check(&[Sync, RangeOrAsid(0, LOW, N), RangeOrAsid(1, LOW, N), Sync,
                Sync, RangeOrAsid(0, HIGH, N), RangeOrAsid(63, HIGH, N), Sync]);

    // Keep the mappings, change the table. Either half can name either root.
    uat.set(0, 0, 0);
    uat.set(1, 0, 0);
    uat.set(63, 0, 0);
    uat.set(7, H, L);
    queue.prepare_compute_install().unwrap();
    mem::check(&[Sync, RangeOrAsid(7, LOW, N), Sync, Sync, RangeOrAsid(7, HIGH, N), Sync]);
    uat.set(7, 0, 0);
    queue.prepare_compute_install().unwrap();
    mem::check(&[Sync, Sync]);

    let (uat, queue) = ring(UatFirmware::NoPeerRoots { secondary_root_offset: 0 });
    uat.set(5, L, H);
    queue.prepare_compute_install().unwrap();
    mem::check(&[Sync, Range(5, LOW, N), Sync, Sync, Range(5, HIGH, N), Sync]);

    let (_, queue) = ring(UatFirmware::Handoff);
    let Backing::Compute { high, low } = &queue.backing else { unreachable!() };
    low.publish_to_contexts().unwrap();
    high.publish_to_contexts();
    mem::check(&[]);
    queue.prepare_compute_install().unwrap();
    let mut expected = vec![Sync];
    for ctx in 0..4 {
        expected.extend([RangeOrAsid(ctx, LOW, N), RangeOrAsid(ctx, HIGH, N)]);
    }
    expected.push(Sync);
    mem::check(&expected);
    println!("PASS compute kick publication across live UAT contexts");
}
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--mutation", choices=MUTATIONS)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / "kick.rs"
        binary = source.with_suffix("")
        source.write_text(build(args.mutation))
        subprocess.run([os.environ.get("RUSTC", "rustc"), "--edition=2021", "--cfg",
                        "CONFIG_DRM_ASAHI_G18", str(source), "-o", str(binary)], check=True)
        return subprocess.run([str(binary)], check=False).returncode


if __name__ == "__main__":
    raise SystemExit(main())
