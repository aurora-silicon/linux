#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host checks of production G15 admission and pure recovery/buffer logic.

No GPU access or kernel build. Kernel services are mocked; this cannot establish
that a GPU boots, that cache maintenance works, or that the driver compiles.
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[6]
G15 = ROOT / "drivers/gpu/drm/asahi/g15"

MEMORY_PREFIX = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uint64_t u64;
#define PAGE_SIZE 0x4000UL
#define PAGE_SHIFT 14
#define IS_ALIGNED(x, a) (!((x) & ((a) - 1)))
#define PHYS_PFN(x) ((unsigned long)((x) >> PAGE_SHIFT))
#define check_add_overflow(a, b, out) __builtin_add_overflow(a, b, out)
#define IORESOURCE_SYSTEM_RAM 1
#define IORES_DESC_NONE 0
#define REGION_INTERSECTS 1
#define REGION_DISJOINT 0
#define MEMREMAP_WB 1
#define MEMREMAP_WC 4
struct page { bool valid, ram, reserved; };
static struct page pages[8];
static bool pfn_valid(unsigned long pfn) { return pfn < 8 && pages[pfn].valid; }
static bool page_is_ram(unsigned long pfn) { return pfn < 8 && pages[pfn].ram; }
static struct page *pfn_to_page(unsigned long pfn) { return &pages[pfn]; }
#define PageReserved(p) ((p)->reserved)
/* Model the documented API: RAM plus undefined holes is INTERSECTS. */
static int region_intersects(u64 start, u64 size, int flags, int desc)
{
    unsigned long first = PHYS_PFN(start);
    (void)flags; (void)desc;
    if (!size || start + size < start)
        return REGION_DISJOINT;
    for (unsigned long p = first; p < 8 && p <= PHYS_PFN(start + size - 1); p++)
        if (pages[p].ram)
            return REGION_INTERSECTS;
    return REGION_DISJOINT;
}
'''

MEMORY_CASES = r'''
static int failures;
static void check(const char *name, u64 start, u64 size, bool expected)
{
    bool actual = asahi_g15_ram_within(start, size);
    printf("%s: %s\n", name, actual == expected ? "PASS" : "FAIL");
    failures += actual != expected;
}
static void mode(const char *name, u64 start, u64 size, unsigned int expected)
{
    unsigned int actual = asahi_g15_memory_mode(start, size);
    printf("%s: %s\n", name, actual == expected ? "PASS" : "FAIL");
    failures += actual != expected;
}
int main(void)
{
    for (int i = 0; i < 8; i++)
        pages[i] = (struct page){true, true, true};
    check("reserved RAM", PAGE_SIZE, 3 * PAGE_SIZE, true);
    mode("reserved mapping is WB", PAGE_SIZE, 3 * PAGE_SIZE, MEMREMAP_WB);
    mode("non-RAM mapping is WC", 8 * PAGE_SIZE, PAGE_SIZE, MEMREMAP_WC);
    mode("mapping rejects empty range", PAGE_SIZE, 0, 0);
    mode("mapping rejects unaligned address", PAGE_SIZE + 1, PAGE_SIZE, 0);
    mode("mapping rejects unaligned size", PAGE_SIZE, PAGE_SIZE - 1, 0);
    mode("mapping rejects overflow", UINT64_MAX & ~(PAGE_SIZE - 1), PAGE_SIZE, 0);
    check("last complete page", 7 * PAGE_SIZE, PAGE_SIZE, true);
    check("empty range", PAGE_SIZE, 0, false);
    check("unaligned address", PAGE_SIZE + 1, PAGE_SIZE, false);
    check("unaligned size", PAGE_SIZE, PAGE_SIZE - 1, false);
    check("overflow", UINT64_MAX & ~(PAGE_SIZE - 1), PAGE_SIZE, false);
    pages[2].ram = false;
    check("RAM plus undefined hole", PAGE_SIZE, 3 * PAGE_SIZE, false);
    mode("mapping rejects RAM plus hole", PAGE_SIZE, 3 * PAGE_SIZE, 0);
    pages[2].ram = true;
    pages[2].reserved = false;
    check("allocator-owned page", PAGE_SIZE, 3 * PAGE_SIZE, false);
    mode("mapping rejects allocator page", PAGE_SIZE, 3 * PAGE_SIZE, 0);
    pages[2].reserved = true;
    pages[2].valid = false;
    check("invalid PFN", PAGE_SIZE, 3 * PAGE_SIZE, false);
    mode("mapping rejects invalid PFN", PAGE_SIZE, 3 * PAGE_SIZE, 0);
    return failures ? 1 : 0;
}
'''

RUST_PREFIX = r'''
#![allow(dead_code)]
extern crate self as kernel;
pub mod prelude {
    pub type Error = i32;
    pub type Result<T = ()> = std::result::Result<T, Error>;
    pub const ENOENT: Error = -2;
    pub const EACCES: Error = -13;
    pub const EINVAL: Error = -22;
    pub const EFAULT: Error = -14;
    pub const ENOSPC: Error = -28;
    pub use crate::{pr_err, pr_warn, static_assert};
}
#[macro_export]
macro_rules! pr_err { ($($arg:tt)*) => { let _ = format_args!($($arg)*); } }
#[macro_export]
macro_rules! pr_warn { ($($arg:tt)*) => { let _ = format_args!($($arg)*); } }
#[macro_export]
macro_rules! static_assert { ($e:expr) => { const _: () = assert!($e); } }
pub mod mmu {
    use crate::prelude::*;
    use std::cell::{Cell, RefCell};
    use std::ops::Range;
    pub const UAT_PGSZ: usize = 0x4000;
    pub const UAT_PGMSK: usize = UAT_PGSZ - 1;
    /// Addresses from here on are mapped and readable without backing in the mock VM.
    pub const SYNTHETIC: u64 = 1 << 40;
    thread_local! {
        /// covers_range() calls: the page-table walks made.
        pub static WALKS: Cell<u32> = Cell::new(0);
        /// The VM's mapping epoch (None while a mutation is in progress).
        pub static EPOCH: Cell<Option<u64>> = Cell::new(Some(0));
        /// Mapped but not GPU-writable.
        pub static READ_ONLY: RefCell<Vec<Range<u64>>> = RefCell::new(Vec::new());
    }
    /// Bytes `0..len` are mapped, as is everything from [`SYNTHETIC`] on.
    pub struct Vm(pub Vec<u8>);
    pub type VmReadGuard<'a> = Vm;
    impl Vm {
        pub fn read_user(&self, va: u64, out: &mut [u8]) -> Result {
            let start = usize::try_from(va).map_err(|_| EFAULT)?;
            let end = start.checked_add(out.len()).ok_or(EFAULT)?;
            out.copy_from_slice(self.0.get(start..end).ok_or(EFAULT)?);
            Ok(())
        }
        pub fn epoch(&self) -> Option<u64> {
            EPOCH.with(|e| e.get())
        }
        pub fn covers_range(&mut self, first: u64, size: u64, _read: bool, write: bool) -> bool {
            WALKS.with(|w| w.set(w.get() + 1));
            let end = first + size;
            let mapped = first >= SYNTHETIC || end <= self.0.len() as u64;
            let read_only = READ_ONLY.with(|r| r.borrow().iter().any(|ro| ro.start < end && first < ro.end));
            mapped && !(write && read_only)
        }
    }
}
mod command { pub const USC_WINDOW: u64 = 1 << 32; }
mod hw { pub const USER_RANGE: core::ops::Range<u64> = 0x4000..(1 << 48); }
mod vm {
    pub const RESERVED: core::ops::Range<u64> = 0x7000_0000..0x7000_8000;
    pub fn reserved_ranges() -> [core::ops::Range<u64>; 1] { [RESERVED] }
}
mod params { pub fn stream_gate() -> bool { true } }
'''

GATE_CASES = r'''
#[cfg(test)]
mod gate_regressions {
    use crate::{gate, mmu, prelude::*, proof::ProofCache};
    fn cdm(vm: &mut mmu::Vm, usc: u64, base: u64) -> Result {
        gate::cdm(vm, &mut ProofCache::new(), usc, base)
    }
    fn vm(words: &[u32]) -> mmu::Vm {
        let mut bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
        bytes.resize(bytes.len() + 256, 0);
        mmu::Vm(bytes)
    }
    #[test]
    fn terminator_and_known_barrier() {
        assert_eq!(cdm(&mut vm(&[0x40000000]), 0, 0), Ok(()));
        assert_eq!(cdm(&mut vm(&[0x60000160, 0x40000000]), 0, 0), Ok(()));
    }
    #[test]
    fn cyclic_links_are_rejected() {
        assert_eq!(cdm(&mut vm(&[0x20000000, 0]), 0, 0), Err(EINVAL));
    }
    /// Words of 4 bytes that fill the byte budget: the root block and one per link.
    const BUDGET_WORDS: usize = 65 * 0x10000 / 4;
    #[test]
    fn byte_budget_requires_a_terminator() {
        assert_eq!(cdm(&mut vm(&vec![0x60000160; BUDGET_WORDS + 1]), 0, 0), Err(EINVAL));
    }
    #[test]
    fn final_record_may_terminate() {
        let mut words = vec![0x60000160; BUDGET_WORDS + 1];
        words[BUDGET_WORDS - 1] = 0x40000000;
        assert_eq!(cdm(&mut vm(&words), 0, 0), Ok(()));
        words[BUDGET_WORDS - 1] = 0x60000160;
        words[BUDGET_WORDS] = 0x40000000;
        assert_eq!(cdm(&mut vm(&words), 0, 0), Err(EINVAL));
    }
    #[test]
    fn more_than_8192_records_are_admitted() {
        // 1024 draws of ten records each, as a tessellated multi-draw writes them.
        let mut words = vec![0x60000160; 10240];
        words.push(0x40000000);
        assert_eq!(cdm(&mut vm(&words), 0, 0), Ok(()));
    }
    #[test]
    fn link_budget_still_bounds_the_walk() {
        // 65 links, each to the next: the 65th is refused.
        let mut words = Vec::new();
        for i in 0..65u32 {
            words.extend([0x20000000, (i + 1) * 8]);
        }
        words.push(0x40000000);
        assert_eq!(cdm(&mut vm(&words), 0, 0), Err(EINVAL));
        let mut words = Vec::new();
        for i in 0..64u32 {
            words.extend([0x20000000, (i + 1) * 8]);
        }
        words.push(0x40000000);
        assert_eq!(cdm(&mut vm(&words), 0, 0), Ok(()));
    }
    /// The USC window of these cases and its first program, both in the mock's mapped range.
    const USC: u64 = mmu::SYNTHETIC;
    /// A 24-byte indirect launch of the window's first program with its arguments at `args`.
    fn indirect(args: u64) -> [u32; 6] {
        [0x10080000, ((USC >> 38) as u32) << 22, (USC >> 6) as u32,
         0x40000000 | ((USC >> 40) & 0xff) as u32, (args >> 32) as u32 & 0xffff, args as u32]
    }
    /// `n` indirect launches, launch `i` with its arguments at `args(i)`, then TERMINATE.
    fn launches(n: usize, args: impl Fn(usize) -> u64) -> Vec<u32> {
        let mut words: Vec<u32> = (0..n).flat_map(|i| indirect(args(i))).collect();
        words.push(0x40000000);
        words
    }
    /// The walk's result and the page-table walks it made.
    fn covers(words: &[u32]) -> (Result, u32) {
        mmu::WALKS.with(|c| c.set(0));
        let r = cdm(&mut vm(words), USC, 0);
        (r, mmu::WALKS.with(|c| c.get()))
    }
    const PAGE: u64 = mmu::UAT_PGSZ as u64;
    #[test]
    fn repeated_argument_pages_are_checked_once() {
        // 1000 launches with their arguments in one page: the program page and that page.
        let base = 2 * USC;
        assert_eq!(covers(&launches(1000, |i| base + (i as u64 % 100) * 12)), (Ok(()), 2));
        // Alternating between two pages: each page is walked once, then proven.
        assert_eq!(covers(&launches(10, |i| base + (i as u64 % 2) * PAGE)), (Ok(()), 3));
        // Arguments that cross a page are checked each time, but walked once.
        assert_eq!(covers(&launches(3, |_| base + PAGE - 8)), (Ok(()), 2));
    }
    #[test]
    fn page_check_budget_bounds_the_walk() {
        let base = 2 * USC;
        // The program page and 16383 argument pages: 16384 checks, admitted.
        assert_eq!(covers(&launches(16383, |i| base + i as u64 * PAGE)), (Ok(()), 16384));
        // One more page: refused at the 16385th check, which is not made.
        assert_eq!(covers(&launches(16384, |i| base + i as u64 * PAGE)), (Err(EINVAL), 16384));
    }
    #[test]
    fn a_large_stream_of_reused_pages_is_admitted() {
        // 170000 launches (4 MB, inside the byte budget) over 16 argument pages.
        let base = 2 * USC;
        let words = launches(170000, |i| base + (i as u64 / 10625) * PAGE + (i as u64 % 1000) * 12);
        assert_eq!(covers(&words), (Ok(()), 17));
    }
    #[test]
    fn malformed_and_unreadable_streams_are_rejected() {
        assert_eq!(cdm(&mut vm(&[0xffffffff]), 0, 0), Err(EINVAL));
        assert_eq!(cdm(&mut vm(&[0x20000000, 2]), 0, 0), Err(EINVAL));
        assert_eq!(cdm(&mut mmu::Vm(vec![]), 0, 0), Err(EFAULT));
    }
}
'''

PROOF_CASES = r'''
#[cfg(test)]
mod proof_regressions {
    use crate::{gate, mmu, prelude::*, proof::{cover, ProofCache}};
    const PAGE: u64 = mmu::UAT_PGSZ as u64;
    /// A VM with `pages` pages mapped from 0, at epoch 0, nothing read-only.
    fn vm(pages: u64) -> mmu::Vm {
        mmu::EPOCH.with(|e| e.set(Some(0)));
        mmu::READ_ONLY.with(|r| r.borrow_mut().clear());
        mmu::Vm(vec![0; (pages * PAGE) as usize])
    }
    /// The result of one check and the page-table walks it made.
    fn walk(vm: &mut mmu::Vm, p: &mut ProofCache, start: u64, end: u64, w: bool) -> (Result, u32) {
        mmu::WALKS.with(|c| c.set(0));
        let r = cover(vm, p, start, end, !w, w);
        (r, mmu::WALKS.with(|c| c.get()))
    }
    #[test]
    fn hit_skips_the_walk() {
        let (mut v, mut p) = (vm(64), ProofCache::new());
        assert_eq!(walk(&mut v, &mut p, PAGE, 9 * PAGE, false), (Ok(()), 1));
        assert_eq!(walk(&mut v, &mut p, PAGE, 9 * PAGE, false), (Ok(()), 0));
        // Any sub-span of a proof, at any offset in its pages.
        assert_eq!(walk(&mut v, &mut p, 3 * PAGE + 5, 4 * PAGE - 3, false), (Ok(()), 0));
        // Past the proof: walked.
        assert_eq!(walk(&mut v, &mut p, 8 * PAGE, 10 * PAGE, false), (Ok(()), 1));
        // Adjacent read proofs merged: one proof covers both.
        assert_eq!(walk(&mut v, &mut p, PAGE, 10 * PAGE, false), (Ok(()), 0));
    }
    #[test]
    fn mutation_invalidates() {
        let (mut v, mut p) = (vm(64), ProofCache::new());
        assert_eq!(walk(&mut v, &mut p, 32 * PAGE, 33 * PAGE, false), (Ok(()), 1));
        // Unmapped: the epoch advances, the cached proof no longer applies.
        v.0.truncate((16 * PAGE) as usize);
        mmu::EPOCH.with(|e| e.set(Some(1)));
        assert_eq!(walk(&mut v, &mut p, 32 * PAGE, 33 * PAGE, false), (Err(ENOENT), 2));
        // While a mutation is in progress there is no epoch: nothing is cached.
        mmu::EPOCH.with(|e| e.set(None));
        assert_eq!(walk(&mut v, &mut p, PAGE, 2 * PAGE, false), (Ok(()), 1));
        assert_eq!(walk(&mut v, &mut p, PAGE, 2 * PAGE, false), (Ok(()), 1));
    }
    #[test]
    fn addition_preserves() {
        let (mut v, mut p) = (vm(16), ProofCache::new());
        assert_eq!(walk(&mut v, &mut p, PAGE, 4 * PAGE, false), (Ok(()), 1));
        // A new mapping of unmapped addresses keeps the epoch.
        v.0.resize((64 * PAGE) as usize, 0);
        assert_eq!(walk(&mut v, &mut p, PAGE, 4 * PAGE, false), (Ok(()), 0));
        assert_eq!(walk(&mut v, &mut p, 32 * PAGE, 33 * PAGE, false), (Ok(()), 1));
    }
    #[test]
    fn read_proof_is_not_a_write_proof() {
        let (mut v, mut p) = (vm(16), ProofCache::new());
        mmu::READ_ONLY.with(|r| r.borrow_mut().push(4 * PAGE..8 * PAGE));
        assert_eq!(walk(&mut v, &mut p, 4 * PAGE, 8 * PAGE, false), (Ok(()), 1));
        assert_eq!(walk(&mut v, &mut p, 4 * PAGE, 8 * PAGE, true), (Err(EACCES), 2));
        // A writable neighbour is not merged into the read-only proof.
        assert_eq!(walk(&mut v, &mut p, 8 * PAGE, 9 * PAGE, true), (Ok(()), 1));
        assert_eq!(walk(&mut v, &mut p, 7 * PAGE, 9 * PAGE, true), (Err(EACCES), 2));
        // Nor does a write-only proof prove reads.
        assert_eq!(walk(&mut v, &mut p, 8 * PAGE, 9 * PAGE, false), (Ok(()), 1));
    }
    #[test]
    fn error_precedence_is_unchanged() {
        let (mut v, mut p) = (vm(16), ProofCache::new());
        let reserved = crate::vm::RESERVED;
        assert_eq!(walk(&mut v, &mut p, PAGE, PAGE, false), (Err(EINVAL), 0));
        assert_eq!(walk(&mut v, &mut p, u64::MAX - 8, u64::MAX, false), (Err(EINVAL), 0));
        assert_eq!(walk(&mut v, &mut p, reserved.start, reserved.start + 8, false), (Err(ENOENT), 0));
        // A reserved range wins over a range outside the user range.
        assert_eq!(walk(&mut v, &mut p, reserved.end - 8, 1 << 50, false), (Err(ENOENT), 0));
        assert_eq!(walk(&mut v, &mut p, 0, 8, false), (Err(EINVAL), 0));
        assert_eq!(walk(&mut v, &mut p, reserved.end, 1 << 50, false), (Err(EINVAL), 0));
        assert_eq!(walk(&mut v, &mut p, 32 * PAGE, 33 * PAGE, false), (Err(ENOENT), 2));
    }
    #[test]
    fn a_full_cache_starts_over() {
        let (mut v, mut p) = (vm(512), ProofCache::new());
        // 200 separate proofs: past the cache, each still checked correctly.
        for i in 0..200 {
            assert_eq!(walk(&mut v, &mut p, 2 * i * PAGE + PAGE, 2 * i * PAGE + 2 * PAGE, false).0, Ok(()));
        }
        assert_eq!(walk(&mut v, &mut p, 399 * PAGE, 400 * PAGE, false), (Ok(()), 0));
        assert_eq!(walk(&mut v, &mut p, PAGE, 2 * PAGE, false), (Ok(()), 1));
    }
    #[test]
    fn cdm_proofs_persist_across_submits() {
        const USC: u64 = mmu::SYNTHETIC;
        let launch = |args: u64| [0x10080000, ((USC >> 38) as u32) << 22, (USC >> 6) as u32,
            0x40000000 | ((USC >> 40) & 0xff) as u32, (args >> 32) as u32 & 0xffff, args as u32];
        let base = 2 * USC;
        let mut words: Vec<u32> = (0..8).flat_map(|i| launch(base + (i % 4) * 2 * PAGE)).collect();
        words.push(0x40000000);
        let mut bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
        bytes.resize(bytes.len() + 256, 0);
        let mut v = mmu::Vm(bytes);
        mmu::EPOCH.with(|e| e.set(Some(0)));
        let mut p = ProofCache::new();
        let walks = |v: &mut mmu::Vm, p: &mut ProofCache| {
            mmu::WALKS.with(|c| c.set(0));
            let r = gate::cdm(v, p, USC, 0);
            (r, mmu::WALKS.with(|c| c.get()))
        };
        // The program and four argument pages, then nothing on the next SUBMIT.
        assert_eq!(walks(&mut v, &mut p), (Ok(()), 5));
        assert_eq!(walks(&mut v, &mut p), (Ok(()), 0));
        mmu::EPOCH.with(|e| e.set(Some(1)));
        assert_eq!(walks(&mut v, &mut p), (Ok(()), 5));
    }
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix="asahi-g15-host-") as temp:
        temp = Path(temp)
        glue = (G15 / "glue.c").read_text()
        # The UAT adoption's helpers, shared with the T8122 runtime.
        uat_glue = (G15 / "uat_glue.c").read_text()
        functions = []
        for signature in ["bool asahi_g15_ram_disjoint", "bool asahi_g15_ram_within",
                          "unsigned int asahi_g15_memory_mode"]:
            marker = signature + "(u64 start, u64 size)\n{"
            start = uat_glue.index(marker)
            end = uat_glue.index("\n}", start) + 2
            functions.append(uat_glue[start:end])
        c_source = temp / "memory.c"
        c_source.write_text(MEMORY_PREFIX + "\n".join(functions) + MEMORY_CASES)
        subprocess.run([os.environ.get("HOSTCC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                        "-Werror", "-Wno-unused-function", str(c_source),
                        "-o", str(temp / "memory")], check=True)
        memory = subprocess.run([str(temp / "memory")]).returncode

        start = glue.index("bool asahi_g15_reserved_uat(u32 index, u64 start, u64 size)\n{")
        end = glue.index("\n}", start) + 2
        (temp / "uat-production.h").write_text(glue[start:end])
        subprocess.run([os.environ.get("HOSTCC", "cc"), "-std=c11", "-Wall", "-Wextra",
                        "-Werror", "-I", str(temp),
                        str(Path(__file__).with_name("uat-owner.c")),
                        "-o", str(temp / "uat-owner")], check=True)
        subprocess.run([str(temp / "uat-owner")], check=True)

        pmp = []
        for name in ["prepare", "get"]:
            start = glue.index("int asahi_g15_pmp_" + name + "(struct device *dev)\n{")
            end = glue.index("\n}", start) + 2
            pmp.append(glue[start:end])
        (temp / "pmp-production.h").write_text("\n".join(pmp))
        # This module has one maintained PMP bridge, not SF's old alternate stack.
        # Supplier-readiness behavior is covered with the maintained PMP implementation's
        # own tests; this fixture verifies the consumer's gate, defer, ACK and vote contract.
        output = temp / "pmp-maintained"
        subprocess.run([os.environ.get("HOSTCC", "cc"), "-std=c11", "-Wall", "-Wextra",
                        "-Werror", "-Wno-unused-function", "-I", str(temp),
                        str(Path(__file__).with_name("pmp-bridge.c")), "-o", str(output)], check=True)
        subprocess.run([str(output)], check=True)

        owner = (ROOT / "drivers/soc/apple/pmp-export.c").read_text()
        start = owner.index("static struct apple_pmp_bridge *apple_pmp_only_bridge(")
        end = owner.index("\n}", start) + 2
        vote = owner[start:end] + "\n"
        start = owner.index("int apple_pmp_set_device_power(")
        end = owner.index("\n}", start) + 2
        vote += owner[start:end]
        start = owner.index("int apple_pmp_t6030_gpu_ready(")
        end = owner.index("\n}", start) + 2
        (temp / "pmp-vote-production.h").write_text(vote + "\n" + owner[start:end])
        output = temp / "pmp-vote"
        subprocess.run([os.environ.get("HOSTCC", "cc"), "-std=c11", "-Wall", "-Wextra",
                        "-Werror", "-I", str(temp),
                        str(Path(__file__).with_name("pmp-vote.c")), "-o", str(output)], check=True)
        subprocess.run([str(output)], check=True)

        # Native wire layout is a private per-backend facade. Its independent host test
        # checks that canonical normal/G17 UAPI remains unchanged; there is no global
        # Rust bindgen header selector in this integration.
        harness = RUST_PREFIX + f'\n#[path = "{G15 / "gate.rs"}"] mod gate;\n'
        harness += f'#[path = "{G15 / "proof.rs"}"] mod proof;\n'
        encode = (G15 / "encode.rs").read_text()
        start = encode.index("pub(crate) const fn stamp_seed(")
        end = encode.index("\n}", start) + 2
        harness += encode[start:end] + '''
#[test]
fn firmware_stamp_wrap() {
    for seed in [0xc1000000u32, 0x7a000000, 0x3d000000] {
        let wrap = ((1u64 << 32) - seed as u64) / 0x100;
        assert_eq!(stamp_seed(seed, 0), seed);
        assert_eq!(stamp_seed(seed, wrap - 1), 0xffffff00);
        assert_eq!(stamp_seed(seed, wrap), 0);
        assert_eq!(stamp_seed(seed, wrap + 1), 0x100);
        assert_eq!(stamp_seed(seed, 1 << 24), seed);
        assert_eq!(stamp_seed(seed, u64::MAX), seed.wrapping_sub(0x100));
    }
}
'''
        harness += f'#[path = "{G15 / "recovery/logic.rs"}"] mod recovery;\n'
        recovery_src = (G15 / "recovery.rs").read_text()
        start = recovery_src.index("pub(crate) fn push_completion(")
        end = recovery_src.index("\n}", start) + 2
        push_completion_fn = recovery_src[start:end]
        harness += '''
mod completion_fallback {
    use std::sync::{
        atomic::{AtomicBool, AtomicU32, Ordering},
        Arc, Mutex,
    };
    use crate::prelude::{Error, Result};
    const EIO: Error = -5;
    const ETIMEDOUT: Error = -110;
    const ENOMEM: Error = -12;
    const GFP_KERNEL: u32 = 0;

    struct Timeline {
        pending: Mutex<Vec<(u64, Option<Result>)>>,
        signalled: Mutex<Vec<(u64, Result)>>,
    }

    impl Timeline {
        fn new() -> Arc<Self> {
            Arc::new(Self {
                pending: Mutex::new(Vec::new()),
                signalled: Mutex::new(Vec::new()),
            })
        }

        fn next(self: &Arc<Self>, id: u64) -> Arc<Job> {
            self.pending.lock().unwrap().push((id, None));
            Arc::new(Job {
                id,
                timeline: self.clone(),
                signaled: AtomicBool::new(false),
                completions: AtomicU32::new(0),
            })
        }

        fn complete(&self, id: u64, result: Result) {
            let mut pending = self.pending.lock().unwrap();
            let Some(entry) = pending.iter_mut().find(|(entry_id, _)| *entry_id == id) else {
                return;
            };
            if entry.1.is_some() {
                return;
            }
            entry.1 = Some(result);
            let mut count = 0;
            let mut signalled = self.signalled.lock().unwrap();
            for (entry_id, entry_res) in pending.iter() {
                let Some(res) = *entry_res else {
                    break;
                };
                signalled.push((*entry_id, res));
                count += 1;
            }
            pending.drain(..count);
        }
    }

    pub(crate) struct Job {
        pub(crate) id: u64,
        timeline: Arc<Timeline>,
        signaled: AtomicBool,
        completions: AtomicU32,
    }

    impl Job {
        pub(crate) fn complete(&self, result: Result) {
            if self.signaled.swap(true, Ordering::AcqRel) {
                return;
            }
            self.completions.fetch_add(1, Ordering::SeqCst);
            self.timeline.complete(self.id, result);
        }
    }

    pub(crate) struct Completions {
        entries: Vec<(Arc<Job>, Result)>,
        fail_push: bool,
    }

    impl Completions {
        fn new(fail_push: bool) -> Self {
            Self {
                entries: Vec::new(),
                fail_push,
            }
        }

        fn iter(&self) -> std::slice::Iter<'_, (Arc<Job>, Result)> {
            self.entries.iter()
        }

        fn push(&mut self, entry: (Arc<Job>, Result), _flags: u32) -> Result {
            if self.fail_push {
                return Err(ENOMEM);
            }
            self.entries.push(entry);
            Ok(())
        }

        fn complete_all(self) {
            for (job, result) in self.entries {
                job.complete(result);
            }
        }
    }

''' + push_completion_fn + '''

    #[test]
    fn oom_push_completion_signals_in_place_without_leak() {
        let timeline = Timeline::new();
        let first = timeline.next(1);
        let second = timeline.next(2);
        let mut done = Completions::new(false);

        // Normal push queues once and deduplicates repeated pushes.
        push_completion(&mut done, &first, Err(ETIMEDOUT));
        push_completion(&mut done, &first, Err(EIO));
        assert_eq!(done.entries.len(), 1);
        assert_eq!(first.completions.load(Ordering::SeqCst), 0);

        // Simulate OOM when pushing the second job: it must complete in place rather than leak.
        done.fail_push = true;
        push_completion(&mut done, &second, Err(EIO));
        assert_eq!(second.completions.load(Ordering::SeqCst), 1);
        assert_eq!(Arc::strong_count(&second), 1, "OOM fallback must not leak job");

        // Second fence waits for the first in timeline order; once deferred completions drain,
        // both fences signal cleanly in queue order.
        assert!(timeline.signalled.lock().unwrap().is_empty());

        // Repeat push after OOM fallback remains idempotent even if memory recovers.
        done.fail_push = false;
        push_completion(&mut done, &second, Err(ETIMEDOUT));
        done.complete_all();

        assert_eq!(first.completions.load(Ordering::SeqCst), 1);
        assert_eq!(second.completions.load(Ordering::SeqCst), 1);
        assert_eq!(
            *timeline.signalled.lock().unwrap(),
            vec![(1, Err(ETIMEDOUT)), (2, Err(EIO))]
        );
        assert_eq!(Arc::strong_count(&first), 1);
        assert_eq!(Arc::strong_count(&second), 1);
    }
}
'''
        harness += f'#[path = "{G15 / "power/idle.rs"}"] mod idle;\n'
        harness += f'#[path = "{G15 / "power/pstate.rs"}"] mod pstate;\n'
        harness += f'#[path = "{G15.parent / "retain.rs"}"] mod retain;\n'
        harness += ("mod firmware_identity {\n" +
                    f'#[path = "{G15 / "identity/matching.rs"}"] pub mod matching;\n' +
                    f'#[path = "{G15 / "identity/lookup.rs"}"] pub mod lookup;\n' + "}\n")
        # The T6031 board-data builders (the J516C fixture cases stay ignored: they need
        # off-tree machine data).
        harness += ("mod board {\n" +
                    f'#[path = "{G15 / "board/template.rs"}"] pub mod template;\n' +
                    "pub(crate) use template::{Line, Template};\n" +
                    f'#[path = "{G15 / "board/data.rs"}"] pub mod data;\n' +
                    f'#[path = "{G15 / "board/words.rs"}"] pub mod words;\n' +
                    f'#[path = "{G15 / "board/record.rs"}"] pub mod record;\n' + "}\n")
        harness += ("mod g15 { pub mod fw {\n" +
                    f'#[path = "{G15 / "fw/channels.rs"}"] pub mod channels;\n' +
                    f'#[path = "{G15 / "fw/buffer.rs"}"] pub mod buffer;\n' +
                    "} pub mod object {\n" +
                    f'#[path = "{G15 / "object/geometry.rs"}"] pub mod geometry;\n' +
                    "} pub mod pools {\n" +
                    f'#[path = "{G15 / "pools/growth.rs"}"] pub mod growth;\n' + "}}\n")
        rust_source = temp / "host.rs"
        rust_source.write_text(harness + GATE_CASES + PROOF_CASES)
        subprocess.run([os.environ.get("HOSTRUSTC", "rustc"), "--edition=2021", "--test",
                        str(rust_source), "-o", str(temp / "host")], check=True)
        rust = subprocess.run([str(temp / "host")]).returncode
        return int(bool(memory or rust))


if __name__ == "__main__":
    raise SystemExit(main())
