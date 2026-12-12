#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host test for the G18 monotonic compute pool and same-VM alias cache.

Compiles the production `G18ComputeDemand`, `G18ComputeInputs`, `G18ComputeDirectory`,
`G18ComputePlan` (`covers`, `union`, `from_descriptor`), `AliasCacheKey`,
`PoolReplacement`, `select_pool_replacement`, `ApplicationComputeKnobs`,
`ApplicationCompute`, and `G18FirmwareMemory` application-compute lifecycle from
`drivers/gpu/drm/asahi/g18/` against a host model with exact `DYNAMIC_HIGH`
capacity (`0x0e98_0000`), retained-vs-fresh scratch GEM accounting, VM-scoped
kernel mappings, and `compute_session.rs` refusal classification.

What it verifies:
- `G18ComputePlan::covers()` checks every dimension and `union()` stays within
  `G18_COMPUTE_MAX_BYTES` / `CHUNKS_PER_USC` (returning `None` on overflow) and
  covers both inputs;
- alternating compatible/covered workloads perform at most one high-water
  replacement and hit the same-VM alias + `driver_preempt` cache while zeroing
  preemption storage in place before `compute.prepare()`;
- when a high-water `union()` replacement fails before publication (either from
  `DYNAMIC_HIGH` `ENOSPC` on 61-block + 4-block UAPI shaders or from fresh-block
  `ENOMEM` on incomparable 4-block + 4-block -> 5-block UAPI shaders), the
  driver falls back to exact-plan replacement and succeeds;
- early pre-clear refusals while retired cached aliases are held (replacement
  `ENOSPC`/`ENOMEM`, concurrently closed VM `ENOENT`, `driver_range` outside
  `vm.kernel_range()`, validation/descriptor/legacy refusals) as well as late
  `attempt` failures on a cache hit all leave `application_compute_unpublished()
  == true` (`JobFailure::Refused`, never `Failure::Fatal`);
- genuinely unretired/published states stay fatal (`application_compute_unpublished()
  == false`);
- cache invalidation holds across VM switches, pool generation bumps,
  `preempt_mode` switches (`1 <-> 0`), `driver_preempt` geometry mismatches,
  recovery (`retire_recovered_application_compute`), quarantine
  (`quarantine_application_compute`), and diagnostic/pool-test bypasses.

--mutations requires every targeted mutant to fail.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
G18 = 'drivers/gpu/drm/asahi/g18/'
ADDR_MAP = G18 + 'address_map.rs'
INPUTS = G18 + 'uapi/compute_inputs.rs'
PLAN = G18 + 'uapi/compute_plan.rs'
COMPUTE = G18 + 'initdata/application_compute.rs'
COMPUTE_SESSION = G18 + 'boot/compute_session.rs'


def item(source, signature):
    assert source.count(signature) == 1, signature
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def const_line(source, name):
    m = re.search(rf'^pub\(crate\) const {re.escape(name)}:[^;]+;$', source, re.M)
    assert m, f'missing const {name}'
    return m.group(0)


def extract_plan(source):
    # Remove pool_state() which references crate::g18::fw::uma.
    start = source.index('    /// Serialize the ideal plan')
    end = source.index('    /// Bounded compute-only descriptor')
    return source[:start] + source[end:]


def extract_application_compute(source):
    parts = [
        'const SMA_PAIRS: [[u64; 2]; 3] = [[30, 11], [30, 12], [16, 6]];',
        '#[derive(Clone, Copy)]\n' + item(source, 'pub(crate) struct ApplicationComputeKnobs {'),
        item(source, 'impl ApplicationComputeKnobs {'),
        '#[derive(Clone, Copy, PartialEq, Eq)]\n' + item(source, 'struct AliasCacheKey {'),
        '#[derive(Clone, Copy, Debug, PartialEq, Eq)]\n' + item(source, 'struct PoolReplacement {'),
        item(source, 'fn select_pool_replacement('),
        item(source, 'pub(super) struct ApplicationCompute {').replace('pub(super) ', 'pub(crate) ', 1),
        item(source, 'impl G18FirmwareMemory {'),
    ]
    return '\n\n'.join(parts)


HARNESS = r'''
#![allow(dead_code, unused_variables, unused_mut, unused_imports, clippy::all)]
use std::cell::RefCell;
use std::ops::Range;
use std::rc::Rc;
use std::sync::atomic::{AtomicU32, Ordering};

type Result<T = ()> = std::result::Result<T, i32>;
const ENOENT: i32 = 2;
const EIO: i32 = 5;
const ENOMEM: i32 = 12;
const EFAULT: i32 = 14;
const EBUSY: i32 = 16;
const EINVAL: i32 = 22;
const ENOSPC: i32 = 28;
const EOVERFLOW: i32 = 75;
const ENOTSUPP: i32 = 524;

#[derive(Clone, Copy)]
struct Flags;
const GFP_KERNEL: Flags = Flags;

type KBox<T> = Box<T>;
struct KBoxHelper;
impl KBoxHelper {
    fn new<T>(v: T, _: Flags) -> Result<Box<T>> { Ok(Box::new(v)) }
}

struct KVec<T>(Vec<T>);
impl<T> KVec<T> {
    fn new() -> Self { KVec(Vec::new()) }
    fn push(&mut self, v: T, _: Flags) -> Result { self.0.push(v); Ok(()) }
    fn clear(&mut self) { self.0.clear() }
    fn len(&self) -> usize { self.0.len() }
    fn is_empty(&self) -> bool { self.0.is_empty() }
}

macro_rules! dev_err { ($($t:tt)*) => {}; }
macro_rules! dev_info { ($($t:tt)*) => {}; }
macro_rules! pr_err { ($($t:tt)*) => {}; }
#[macro_export]
macro_rules! g18_kick_info { ($($t:tt)*) => {}; }

struct AsahiDrmDevice;
impl AsahiDrmDevice { fn as_ref(&self) -> &Self { self } }

pub mod g18 {
    pub mod address_map {
        @@ADDRESS_MAP@@
    }
    pub mod drm {
        pub(crate) const G18_COMPUTE_STREAM_BYTES: u64 = 0x10_0000;
    }
    pub mod uapi {
        pub mod compute_inputs {
            @@COMPUTE_INPUTS@@
        }
        pub mod compute_plan {
            @@COMPUTE_PLAN@@
        }
        pub mod command {
            #[derive(Clone, Default)]
            pub(crate) struct TranslatedComputeCommand {
                pub(crate) sampler_heap: u64,
                pub(crate) sampler_count: u32,
                pub(crate) g17p_add3_buffers: Option<()>,
                pub(crate) control_stream_base: u64,
                pub(crate) control_stream_end: u64,
                pub(crate) control_stream_terminator: u64,
                pub(crate) g18_texture_state: bool,
                pub(crate) g18_resource_descriptor: Option<[u32; 23]>,
            }
        }
    }
    pub mod fw {
        pub mod compute {
            #[derive(Default, Clone, Copy)]
            pub(crate) struct G18ComputeCompletionState {
                pub(crate) stamp: u32,
                pub(crate) index: u32,
                pub(crate) entries: u32,
                pub(crate) generation: u32,
                pub(crate) base: u32,
            }
            #[derive(Default, Clone, Copy)]
            pub(crate) struct G18ComputeCommandInputs {
                pub(crate) sequence: u64,
                pub(crate) d100: u64,
                pub(crate) completion: G18ComputeCompletionState,
                pub(crate) d4e0: u64,
                pub(crate) d7b8: u64,
                pub(crate) _pad: u64,
            }
            #[derive(Default, Clone, Copy)]
            pub(crate) struct G18ComputeRegisterInputs {
                pub(crate) program: [u64; 6],
                pub(crate) d550: u64,
                pub(crate) d558: u64,
                pub(crate) d774: u64,
                pub(crate) d5c4: u64,
                pub(crate) d420: u8,
                pub(crate) d418: u8,
                pub(crate) d50c: u64,
                pub(crate) d514: u32,
                pub(crate) d62a: u8,
                pub(crate) context_id: u32,
                pub(crate) pool_slot: u32,
                pub(crate) sma_units: u64,
                pub(crate) a10aac: u64,
                pub(crate) a6d0: u64,
                pub(crate) clusters: u32,
                pub(crate) cluster_width: u32,
                pub(crate) _pad: u64,
            }
            #[derive(Clone, Copy, Debug)]
            pub(crate) struct G18PreparedComputeCommand {
                pub(crate) preempt: u64,
                pub(crate) context_id: u32,
                pub(crate) pool_slot: u32,
                pub(crate) sma_units: u64,
            }
        }
        pub mod uma {
            #[derive(Clone, Copy, Debug, PartialEq, Eq)]
            pub(crate) struct G18ComputeScratchPlan {
                pub(crate) block_bytes: u64,
                pub(crate) block_count: u32,
                pub(crate) register_pair: [u64; 2],
                pub(crate) chunk_counters: [u32; 2],
            }
        }
    }
}

use crate::g18::address_map as va;
use crate::g18::fw::compute::*;
use crate::g18::fw::uma::G18ComputeScratchPlan;
use crate::g18::uapi::command::TranslatedComputeCommand;
use crate::g18::uapi::compute_inputs::{
    G18ComputeDemand, G18ComputeInputs, G18ComputeShader, G18_TGMEM_POLICY,
};
use crate::g18::uapi::compute_plan::{
    G18ComputeAllocation, G18ComputeDirectory, G18ComputePlan,
    G18_COMPUTE_BLOCK_BYTES, G18_COMPUTE_MAX_BYTES,
};

mod knob_d514 { pub(super) static VALUE: super::AtomicU32 = super::AtomicU32::new(0xffff_ffff); }
mod knob_a731 { pub(super) static VALUE: super::AtomicU32 = super::AtomicU32::new(0); }
mod knob_sma_pair { pub(super) static VALUE: super::AtomicU32 = super::AtomicU32::new(0x6_0010); }
mod knob_sma_units { pub(super) static VALUE: super::AtomicU32 = super::AtomicU32::new(0); }
mod knob_prepare_test { pub(super) static VALUE: super::AtomicU32 = super::AtomicU32::new(0); }
mod knob_pool_test { pub(super) static VALUE: super::AtomicU32 = super::AtomicU32::new(0); }
mod knob_preempt_mode { pub(super) static VALUE: super::AtomicU32 = super::AtomicU32::new(1); }
mod knob_d62a { pub(super) static VALUE: super::AtomicU32 = super::AtomicU32::new(1); }

#[derive(Clone)]
struct LiveMap {
    key: usize,
    vm_id: u64,
    addr: u64,
    size: u64,
    data: Rc<RefCell<Vec<u8>>>,
}

#[derive(Default)]
struct ModelState {
    next_map_key: usize,
    live_maps: Vec<LiveMap>,
    high_used: u64,
    fresh_block_budget: Option<usize>,
    force_replace_err: Option<i32>,
    fail_compute_prepare: Option<i32>,
    alias_calls: usize,
    dp_allocs: usize,
    replace_attempts: Vec<(u32, u32, std::result::Result<(), i32>)>,
    quarantined_guards: usize,
    last_preempt_zero_at_prepare: bool,
}

thread_local! {
    static STATE: RefCell<ModelState> = RefCell::new(ModelState::default());
}

fn reset_state() {
    STATE.with(|s| *s.borrow_mut() = ModelState::default());
    knob_d514::VALUE.store(0xffff_ffff, Ordering::Relaxed);
    knob_a731::VALUE.store(0, Ordering::Relaxed);
    knob_sma_pair::VALUE.store(0x6_0010, Ordering::Relaxed);
    knob_sma_units::VALUE.store(0, Ordering::Relaxed);
    knob_prepare_test::VALUE.store(0, Ordering::Relaxed);
    knob_pool_test::VALUE.store(0, Ordering::Relaxed);
    knob_preempt_mode::VALUE.store(1, Ordering::Relaxed);
    knob_d62a::VALUE.store(1, Ordering::Relaxed);
}

mod mmu {
    use super::*;
    pub const UAT_PGSZ: usize = 0x4000;
    #[derive(Clone, Copy)]
    pub struct Prot;
    pub const PROT_GPU_FW_SHARED_RW: Prot = Prot;
    pub const PROT_GPU_SHARED_RW: Prot = Prot;

    #[derive(Clone)]
    pub struct Vm {
        pub id: u64,
        pub closed: bool,
        pub kernel_range: Range<u64>,
    }
    impl Vm {
        pub fn new(id: u64) -> Self {
            Self {
                id,
                closed: false,
                kernel_range: va::APPLICATION_COMPUTE_PREEMPT_DRIVER
                    ..va::APPLICATION_COMPUTE_PREEMPT_DRIVER + 0x10_0000,
            }
        }
        pub fn id(&self) -> u64 { self.id }
        pub fn kernel_range(&self) -> Range<u64> { self.kernel_range.clone() }
        pub fn retain_t8140_job(&self) -> Result<T8140VmJobGuard> {
            if self.closed { Err(ENOENT) } else { Ok(T8140VmJobGuard { vm_id: self.id }) }
        }
        pub fn translate_iova(&self, addr: u64) -> Result<u64> {
            STATE.with(|s| {
                let s = s.borrow();
                for m in &s.live_maps {
                    if m.vm_id == self.id && addr >= m.addr && addr < m.addr + m.size {
                        return Ok(0x8000_0000 + (addr - m.addr));
                    }
                }
                Err(EFAULT)
            })
        }
    }

    pub struct T8140VmJobGuard {
        pub vm_id: u64,
    }
    impl T8140VmJobGuard {
        pub fn quarantine(&self) {
            STATE.with(|s| s.borrow_mut().quarantined_guards += 1);
        }
    }

    pub struct Uat {
        pub lower: Vm,
    }
    impl Uat {
        pub fn new() -> Self {
            Self { lower: Vm { id: 0, closed: false, kernel_range: 0..u64::MAX } }
        }
        pub fn kernel_lower_vm(&self) -> &Vm { &self.lower }
    }

    pub struct KernelMapping {
        key: usize,
    }
    impl KernelMapping {
        pub fn new(vm_id: u64, addr: u64, size: u64, data: Rc<RefCell<Vec<u8>>>) -> Self {
            let key = STATE.with(|s| {
                let mut s = s.borrow_mut();
                assert!(
                    !s.live_maps.iter().any(|m| m.vm_id == vm_id && m.addr == addr),
                    "double mapping of VA {:#x} in VM {}", addr, vm_id
                );
                s.next_map_key += 1;
                let key = s.next_map_key;
                s.live_maps.push(LiveMap { key, vm_id, addr, size, data });
                key
            });
            Self { key }
        }
    }
    impl Drop for KernelMapping {
        fn drop(&mut self) {
            STATE.with(|s| s.borrow_mut().live_maps.retain(|m| m.key != self.key));
        }
    }
}

struct MappedObject {
    iova: u64,
    logical_size: usize,
    data: Rc<RefCell<Vec<u8>>>,
    _mapping: Option<mmu::KernelMapping>,
}
impl MappedObject {
    fn new_wc_in_range(_: &AsahiDrmDevice, vm: &mmu::Vm, range: Range<u64>,
        size: usize, _: u64, _: mmu::Prot) -> Result<Self> {
        let data = Rc::new(RefCell::new(vec![0u8; size]));
        let mapping = mmu::KernelMapping::new(vm.id(), range.start, size as u64, data.clone());
        Ok(Self { iova: range.start, logical_size: size, data, _mapping: Some(mapping) })
    }
    fn new_wc_in_range_with_guards(_: &AsahiDrmDevice, vm: &mmu::Vm, range: Range<u64>,
        size: usize, _: u64, _: mmu::Prot, _: usize) -> Result<Self> {
        STATE.with(|s| s.borrow_mut().dp_allocs += 1);
        let data = Rc::new(RefCell::new(vec![0u8; size]));
        let mapping = mmu::KernelMapping::new(vm.id(), range.start, size as u64, data.clone());
        Ok(Self { iova: range.start, logical_size: size, data, _mapping: Some(mapping) })
    }
    fn iova(&self) -> u64 { self.iova }
    fn with_bytes_mut<R>(&mut self, f: impl FnOnce(&mut [u8]) -> Result<R>) -> Result<R> {
        let mut guard = self.data.borrow_mut();
        f(&mut guard[..])
    }
    fn map_alias_at(&mut self, vm: &mmu::Vm, addr: u64, _: mmu::Prot) -> Result<mmu::KernelMapping> {
        Ok(mmu::KernelMapping::new(vm.id(), addr, self.logical_size as u64, self.data.clone()))
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct G18UmaPoolBinding {
    pub(crate) state: u64,
    pub(crate) generation: u64,
    pub(crate) slot: u32,
}

struct G18UmaPoolMemory {
    shared_plan: Option<G18ComputePlan>,
    scratch: G18ComputeScratchPlan,
    high_bytes: u64,
    low_bias: u64,
    encoded: bool,
    state_iova: u64,
}

impl G18UmaPoolMemory {
    fn pool_high_bytes(plan: G18ComputePlan) -> Result<u64> {
        let dir = G18ComputeDirectory::for_blocks(plan.ideal.block_count).ok_or(EINVAL)?;
        // Scratch blocks + 1 guard page each + committed directory pages + block_list/state/counter.
        let blocks = u64::from(plan.ideal.block_count);
        let scratch = blocks * (G18_COMPUTE_BLOCK_BYTES + mmu::UAT_PGSZ as u64);
        let dir_bytes = u64::from(dir.committed_pages()) * mmu::UAT_PGSZ as u64;
        let overhead = 4 * mmu::UAT_PGSZ as u64;
        Ok(scratch + dir_bytes + overhead)
    }

    fn alloc_high(high: Range<u64>, needed: u64) -> Result<()> {
        let cap = high.end - high.start;
        STATE.with(|s| {
            let mut s = s.borrow_mut();
            if s.high_used + needed > cap {
                return Err(ENOSPC);
            }
            s.high_used += needed;
            Ok(())
        })
    }

    fn new_shared_compute(_: &AsahiDrmDevice, _: &mmu::Uat, high: Range<u64>,
        plan: G18ComputePlan) -> Result<Self> {
        let high_bytes = Self::pool_high_bytes(plan)?;
        Self::alloc_high(high, high_bytes)?;
        Ok(Self {
            shared_plan: Some(plan),
            scratch: G18ComputeScratchPlan {
                block_bytes: G18_COMPUTE_BLOCK_BYTES,
                block_count: plan.ideal.block_count,
                register_pair: plan.ideal.register_pair.map(u64::from),
                chunk_counters: plan.ideal.chunk_counters,
            },
            high_bytes,
            low_bias: 0x4000_0000,
            encoded: false,
            state_iova: 0xffff_fc20_0200_0000,
        })
    }

    fn new_application_compute(_: &AsahiDrmDevice, _: &mmu::Uat, high: Range<u64>) -> Result<Self> {
        let high_bytes = 4 * (G18_COMPUTE_BLOCK_BYTES + mmu::UAT_PGSZ as u64) + 17 * mmu::UAT_PGSZ as u64;
        Self::alloc_high(high, high_bytes)?;
        Ok(Self {
            shared_plan: None,
            scratch: G18ComputeScratchPlan {
                block_bytes: G18_COMPUTE_BLOCK_BYTES,
                block_count: 4,
                register_pair: [30, 12],
                chunk_counters: [0, 260],
            },
            high_bytes,
            low_bias: 0x4000_0000,
            encoded: false,
            state_iova: 0xffff_fc20_0200_0000,
        })
    }

    fn replacement_shared_compute(&self, _: &AsahiDrmDevice, _: &mmu::Uat,
        high: Range<u64>, plan: G18ComputePlan) -> Result<Self> {
        let res = (|| -> Result<Self> {
            if let Some(err) = STATE.with(|s| s.borrow().force_replace_err) {
                return Err(err);
            }
            let high_bytes = Self::pool_high_bytes(plan)?;
            let fresh_blocks = (plan.ideal.block_count as usize)
                .saturating_sub(self.scratch.block_count as usize);
            STATE.with(|s| {
                let s = s.borrow();
                if let Some(budget) = s.fresh_block_budget {
                    if fresh_blocks > budget {
                        return Err(ENOMEM);
                    }
                }
                Ok(())
            })?;
            Self::alloc_high(high, high_bytes)?;
            let next_bias = if self.low_bias == 0x2_4000_0000 { 0x3_4000_0000 } else { 0x2_4000_0000 };
            Ok(Self {
                shared_plan: Some(plan),
                scratch: G18ComputeScratchPlan {
                    block_bytes: G18_COMPUTE_BLOCK_BYTES,
                    block_count: plan.ideal.block_count,
                    register_pair: plan.ideal.register_pair.map(u64::from),
                    chunk_counters: plan.ideal.chunk_counters,
                },
                high_bytes,
                low_bias: next_bias,
                encoded: false,
                state_iova: self.state_iova + 0x1_0000,
            })
        })();
        STATE.with(|s| {
            s.borrow_mut().replace_attempts.push((
                plan.ideal.block_count,
                plan.sma_units,
                res.as_ref().map(|_| ()).map_err(|&e| e),
            ));
        });
        res
    }

    fn prepare_binding(&mut self) -> Result<G18UmaPoolBinding> {
        if self.encoded { return Err(EBUSY); }
        self.encoded = true;
        Ok(G18UmaPoolBinding { state: self.state_iova, generation: 0, slot: 1 })
    }

    fn load_hardware_descriptor(&mut self, _: &AsahiDrmDevice, _: &mut (),
        _: G18UmaPoolBinding, _: [u64; 4]) -> Result { Ok(()) }

    fn replace_hardware_descriptor(&mut self, _: &AsahiDrmDevice, _: &mut (),
        _: G18UmaPoolBinding, _: &mut Self, _: G18UmaPoolBinding, _: [u64; 4]) -> Result { Ok(()) }

    fn verify_replacement_rollback(&mut self, _: &AsahiDrmDevice, _: &mmu::Uat,
        _: G18ComputePlan) -> Result { Ok(()) }

    fn shared_compute_plan(&self) -> Option<G18ComputePlan> { self.shared_plan }
    fn scratch_plan(&self) -> Option<G18ComputeScratchPlan> { Some(self.scratch) }

    fn compute_application_aliases(&mut self, _: &AsahiDrmDevice, _: &mmu::Uat,
        vm: &mmu::Vm) -> Result<KVec<mmu::KernelMapping>> {
        STATE.with(|s| s.borrow_mut().alias_calls += 1);
        let mut v = KVec::new();
        let data = Rc::new(RefCell::new(vec![0u8; mmu::UAT_PGSZ]));
        v.push(mmu::KernelMapping::new(vm.id(), 0x70_0200_0000 + self.low_bias, mmu::UAT_PGSZ as u64, data), GFP_KERNEL)?;
        Ok(v)
    }
}

impl Drop for G18UmaPoolMemory {
    fn drop(&mut self) {
        STATE.with(|s| {
            let mut s = s.borrow_mut();
            s.high_used = s.high_used.checked_sub(self.high_bytes).expect("high_used underflow");
        });
    }
}

fn j873_sma_device_words(_: u32, _: u32) -> Result<[u64; 4]> { Ok([0; 4]) }

#[derive(Clone, Copy)]
struct SchedulerSnapshot {
    submitted: u32,
    completed: u32,
    linked: u32,
}
struct Scheduler {
    armed: bool,
    submitted: u32,
    completed: u32,
}
impl Scheduler {
    fn new() -> Self { Self { armed: false, submitted: 0, completed: 0 } }
    fn prepare(&mut self, _: usize, _: u32) -> Result { self.armed = true; Ok(()) }
    fn binding(&self, _: usize) -> Result<u64> { if self.armed { Ok(1) } else { Err(EINVAL) } }
    fn snapshot(&self, _: usize) -> Result<SchedulerSnapshot> {
        Ok(SchedulerSnapshot { submitted: self.submitted, completed: self.completed, linked: 0 })
    }
}

struct ComputeEngine {
    bound_vm: Option<u64>,
    published: bool,
}
impl ComputeEngine {
    fn new() -> Self { Self { bound_vm: None, published: false } }
    fn unpublished_idle(&self) -> bool { self.bound_vm.is_none() && !self.published }
    fn bind_process(&mut self, _: &AsahiDrmDevice, _: &mmu::Uat, vm: &mmu::Vm) -> Result<u32> {
        self.bound_vm = Some(vm.id());
        Ok(3)
    }
    fn prepare(&mut self, _: u64, _: &G18ComputeCommandInputs,
        registers: &G18ComputeRegisterInputs) -> Result<G18PreparedComputeCommand> {
        if let Some(err) = STATE.with(|s| s.borrow().fail_compute_prepare) {
            return Err(err);
        }
        let vm_id = self.bound_vm.ok_or(EIO)?;
        let preempt = registers.program[0];
        let all_zero = STATE.with(|s| {
            let s = s.borrow();
            let m = s.live_maps.iter().find(|m| m.vm_id == vm_id && m.addr == preempt)
                .expect("preempt buffer must be mapped in job VM");
            let zero = m.data.borrow().iter().all(|&b| b == 0);
            zero
        });
        STATE.with(|s| s.borrow_mut().last_preempt_zero_at_prepare = all_zero);
        self.published = true;
        Ok(G18PreparedComputeCommand {
            preempt,
            context_id: registers.context_id,
            pool_slot: registers.pool_slot,
            sma_units: registers.sma_units,
        })
    }
    fn abort_unpublished_process(&mut self) -> Result {
        self.bound_vm = None;
        self.published = false;
        Ok(())
    }
    fn retire_application(&mut self, _: u32) -> Result {
        self.bound_vm = None;
        self.published = false;
        Ok(())
    }
    fn retire_recovered(&mut self) -> Result {
        self.bound_vm = None;
        self.published = false;
        Ok(())
    }
}

struct G18FirmwareMemory {
    uat: mmu::Uat,
    uma: (),
    scheduler: Scheduler,
    compute: ComputeEngine,
    application_compute: Option<Box<ApplicationCompute>>,
    completion_masks: [u64; 2],
}

impl G18FirmwareMemory {
    fn new() -> Self {
        Self {
            uat: mmu::Uat::new(),
            uma: (),
            scheduler: Scheduler::new(),
            compute: ComputeEngine::new(),
            application_compute: None,
            completion_masks: [0; 2],
        }
    }
}

@@APP_COMPUTE@@

fn shader_descriptor(regs16: u32, scratch: u32, local_bytes: u32, local: [u32; 3]) -> ([u32; 23], G18ComputePlan) {
    let sh = G18ComputeShader {
        registers_16: regs16,
        scratch_bytes: scratch,
        staging_known: true,
        local_bytes,
        ..Default::default()
    };
    let demand = G18ComputeDemand::from_shader_element_indices(sh, Some(local), 0)
        .expect("valid shader demand");
    let mut inputs = G18ComputeInputs::new();
    inputs.merge(demand, G18_TGMEM_POLICY).expect("valid inputs merge");
    let desc = inputs.descriptor();
    let plan = G18ComputePlan::from_descriptor(&desc).expect("valid plan");
    (desc, plan)
}

fn cmd_with(desc: Option<[u32; 23]>) -> TranslatedComputeCommand {
    TranslatedComputeCommand {
        control_stream_base: 0x1_0000,
        control_stream_end: 0x1_0100,
        control_stream_terminator: 0x1_0100,
        g18_resource_descriptor: desc,
        ..Default::default()
    }
}

#[derive(Debug, PartialEq, Eq)]
enum SubmitOutcome {
    Ok(u32),
    Refused(i32),
    Fatal(i32),
}

fn submit(mem: &mut G18FirmwareMemory, dev: &AsahiDrmDevice, vm: &mmu::Vm,
    cmd: &TranslatedComputeCommand, retire: bool) -> SubmitOutcome {
    match mem.prepare_application_compute(dev, vm, cmd) {
        Ok((prepared, _binding, gen, _knobs)) => {
            mem.scheduler.submitted = gen;
            mem.scheduler.completed = gen;
            if retire {
                mem.retire_application_compute(gen, prepared.context_id).unwrap();
            }
            SubmitOutcome::Ok(gen)
        }
        Err(err) => {
            if mem.application_compute_unpublished() {
                SubmitOutcome::Refused(err)
            } else {
                SubmitOutcome::Fatal(err)
            }
        }
    }
}

fn dirty_preempt(vm_id: u64, addr: u64) {
    STATE.with(|s| {
        let s = s.borrow();
        let m = s.live_maps.iter().find(|m| m.vm_id == vm_id && m.addr == addr)
            .expect("preempt mapping must exist to dirty");
        m.data.borrow_mut().fill(0xa5);
    });
}

fn test_plan_bounds() {
    let (_, p61) = shader_descriptor(64, 3200, 0, [32, 1, 1]);
    let (_, p4_sma) = shader_descriptor(64, 0, 32768, [1024, 1, 1]);
    assert_eq!(p61.ideal.block_count, 61);
    assert_eq!(p61.sma_units, 252);
    assert_eq!(p4_sma.ideal.block_count, 4);
    assert_eq!(p4_sma.sma_units, 344);
    assert!(p61.covers(&p61) && p4_sma.covers(&p4_sma));
    assert!(!p61.covers(&p4_sma) && !p4_sma.covers(&p61));

    let u = p61.union(&p4_sma).expect("61+4 union fits 2 GiB plan limit");
    assert!(u.covers(&p61) && u.covers(&p4_sma), "union must cover both inputs");
    assert_eq!(u.ideal.block_count, 61);
    assert_eq!(u.sma_units, 344);
    assert!(G18ComputeDirectory::for_blocks(u.ideal.block_count).is_some());

    // Every field of covers() must be checked.
    let mut bump = p61;
    bump.sma_units += 1;
    assert!(!p61.covers(&bump), "covers() must reject larger sma_units");
    let mut bump = p61;
    bump.ideal.block_count += 1;
    assert!(!p61.covers(&bump), "covers() must reject larger block_count");
    let mut bump = p61;
    bump.ideal.bytes += G18_COMPUTE_BLOCK_BYTES;
    assert!(!p61.covers(&bump), "covers() must reject larger bytes");
    let mut bump = p61;
    bump.ideal.register_pair[0] += 1;
    assert!(!p61.covers(&bump), "covers() must reject larger register_pair[0]");
    let mut bump = p61;
    bump.ideal.register_pair[1] += 1;
    assert!(!p61.covers(&bump), "covers() must reject larger register_pair[1]");
    let mut bump = p61;
    bump.ideal.chunk_counters[0] += 1;
    assert!(!p61.covers(&bump), "covers() must reject larger chunk_counters[0]");
    let mut bump = p61;
    bump.ideal.chunk_counters[1] += 1;
    assert!(!p61.covers(&bump), "covers() must reject larger chunk_counters[1]");
    let mut bump = p61;
    bump.ideal.chunks_per_usc += 64;
    assert!(!p61.covers(&bump), "covers() must reject larger chunks_per_usc");

    // Incomparable 4-block + 4-block -> 5-block union must recompute bytes/blocks.
    let (_, p4a) = shader_descriptor(32, 0, 16384, [512, 1, 1]);
    let (_, p4b) = shader_descriptor(32, 48, 0, [256, 1, 1]);
    assert_eq!(p4a.ideal.block_count, 4);
    assert_eq!(p4b.ideal.block_count, 4);
    assert!(!p4a.covers(&p4b) && !p4b.covers(&p4a));
    let u45 = p4a.union(&p4b).expect("4+4 union fits");
    assert_eq!(u45.ideal.block_count, 5, "incomparable 4-block plans must grow to 5 blocks");
    assert_eq!(u45.ideal.bytes, 5 * G18_COMPUTE_BLOCK_BYTES);
    assert!(u45.covers(&p4a) && u45.covers(&p4b));

    // Overflow / exceeding G18_COMPUTE_MAX_BYTES must return None cleanly.
    let mut huge = p61;
    huge.sma_units = u32::MAX;
    assert!(p61.union(&huge).is_none(), "u32::MAX sma_units must return None");
    let mut over_max = p61;
    over_max.ideal.bytes = G18_COMPUTE_MAX_BYTES + G18_COMPUTE_BLOCK_BYTES;
    assert!(p61.union(&over_max).is_none(), "bytes > G18_COMPUTE_MAX_BYTES must return None");
    let sel = select_pool_replacement(Some(p61), over_max, true).expect("fallback to incoming");
    assert_eq!(sel, PoolReplacement { primary: over_max, fallback: None });

    println!("PASS plan: covers() and union() bounds, monotonicity, 4+4->5 recomputation, and overflow guards");
}

fn test_dynamic_high_fallback() {
    reset_state();
    let dev = AsahiDrmDevice;
    let mut mem = G18FirmwareMemory::new();
    let vm1 = mmu::Vm::new(1);
    let (d1, p1) = shader_descriptor(64, 3200, 0, [32, 1, 1]);     // 61 blocks, sma=252
    let (d2, p2) = shader_descriptor(64, 0, 32768, [1024, 1, 1]);  // 4 blocks, sma=344

    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(d1)), true), SubmitOutcome::Ok(1));
    assert_eq!(mem.application_compute.as_ref().unwrap().pool.shared_compute_plan(), Some(p1));

    // Shader 2: union (61 blocks) alongside old 61-block pool exceeds DYNAMIC_HIGH (233.5 MiB) -> ENOSPC;
    // must fall back cleanly to exact 4-block plan (61 + 4 = 65 blocks) and succeed!
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(d2)), true), SubmitOutcome::Ok(2));
    assert_eq!(mem.application_compute.as_ref().unwrap().pool.shared_compute_plan(), Some(p2));
    STATE.with(|s| {
        let s = s.borrow();
        assert_eq!(s.replace_attempts.len(), 2, "must try union then exact fallback");
        assert_eq!(s.replace_attempts[0], (61, 344, Err(ENOSPC)));
        assert_eq!(s.replace_attempts[1], (4, 344, Ok(())));
    });

    // Now returning to Shader 1 from 4-block pool: union (61 blocks, sma=344) fits alongside 4 blocks!
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(d1)), true), SubmitOutcome::Ok(3));
    let u = p2.union(&p1).unwrap();
    assert_eq!(mem.application_compute.as_ref().unwrap().pool.shared_compute_plan(), Some(u));
    let before = STATE.with(|s| (s.borrow().replace_attempts.len(), s.borrow().alias_calls));
    // Subsequent Shader 2 -> Shader 1 -> Shader 2 hit covers() + same-VM cache with 0 replacements / 0 remaps!
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(d2)), true), SubmitOutcome::Ok(4));
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(d1)), true), SubmitOutcome::Ok(5));
    let after = STATE.with(|s| (s.borrow().replace_attempts.len(), s.borrow().alias_calls));
    assert_eq!(after, before, "steady-state alternating shaders must reuse covered pool and cached aliases");

    println!("PASS fallback: 61+4 DYNAMIC_HIGH union ENOSPC falls back to exact plan and converges to zero-replacement steady state");
}

fn test_fresh_block_enomem_fallback() {
    reset_state();
    let dev = AsahiDrmDevice;
    let mut mem = G18FirmwareMemory::new();
    let vm1 = mmu::Vm::new(1);
    let (da, pa) = shader_descriptor(32, 0, 16384, [512, 1, 1]); // 4 blocks
    let (db, pb) = shader_descriptor(32, 48, 0, [256, 1, 1]);    // 4 blocks; union = 5 blocks

    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(da)), true), SubmitOutcome::Ok(1));
    assert_eq!(mem.application_compute.as_ref().unwrap().pool.shared_compute_plan(), Some(pa));

    // Disallow fresh 2 MiB scratch block allocations: 5-block union fails with ENOMEM,
    // exact 4-block replacement reuses all 4 retained scratch blocks and succeeds.
    STATE.with(|s| s.borrow_mut().fresh_block_budget = Some(0));
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(db)), true), SubmitOutcome::Ok(2));
    assert_eq!(mem.application_compute.as_ref().unwrap().pool.shared_compute_plan(), Some(pb));
    STATE.with(|s| {
        let s = s.borrow();
        assert_eq!(s.replace_attempts.len(), 2);
        assert_eq!(s.replace_attempts[0].0, 5);
        assert_eq!(s.replace_attempts[0].2, Err(ENOMEM));
        assert_eq!(s.replace_attempts[1].0, 4);
        assert_eq!(s.replace_attempts[1].2, Ok(()));
    });

    println!("PASS fallback: 4+4->5 fresh-block ENOMEM falls back to exact 4-block replacement reusing retained scratch");
}

fn test_early_refusals_and_cache_lifecycle() {
    reset_state();
    let dev = AsahiDrmDevice;
    let mut mem = G18FirmwareMemory::new();
    let vm1 = mmu::Vm::new(1);
    let vm2 = mmu::Vm::new(2);
    let (da, _) = shader_descriptor(32, 0, 16384, [512, 1, 1]);
    let (db, _) = shader_descriptor(32, 48, 0, [256, 1, 1]);

    // 1. Prime cached aliases + driver_preempt on VM 1 (preempt_mode=1).
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(da)), true), SubmitOutcome::Ok(1));
    assert!(!mem.application_compute.as_ref().unwrap().aliases.is_empty());
    assert!(mem.application_compute_unpublished(), "retired owner with cached aliases must stay unpublished");

    // 2. Same-VM cache hit must re-zero driver_preempt in place and skip alias/GEM rebuild.
    let before = STATE.with(|s| (s.borrow().alias_calls, s.borrow().dp_allocs));
    dirty_preempt(vm1.id(), va::APPLICATION_COMPUTE_PREEMPT_DRIVER);
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(da)), true), SubmitOutcome::Ok(2));
    let after = STATE.with(|s| (s.borrow().alias_calls, s.borrow().dp_allocs, s.borrow().last_preempt_zero_at_prepare));
    assert_eq!((after.0, after.1), before, "same-VM steady submit must hit alias and driver_preempt cache");
    assert!(after.2, "cached driver_preempt must be zeroed in place before compute.prepare()");

    // 3. Every early pre-clear refusal while cached aliases are held must be JobFailure::Refused, never Fatal.
    // 3a. Replacement fails for both union and exact (ENOMEM).
    STATE.with(|s| s.borrow_mut().force_replace_err = Some(ENOMEM));
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(db)), true), SubmitOutcome::Refused(ENOMEM));
    STATE.with(|s| s.borrow_mut().force_replace_err = None);

    // 3b. Concurrently closed client VM failing vm.retain_t8140_job() (ENOENT).
    let mut closed_vm = mmu::Vm::new(99);
    closed_vm.closed = true;
    assert_eq!(submit(&mut mem, &dev, &closed_vm, &cmd_with(Some(da)), true), SubmitOutcome::Refused(ENOENT));

    // 3c. driver_range outside vm.kernel_range() (EINVAL).
    let mut bad_range_vm = mmu::Vm::new(98);
    bad_range_vm.kernel_range = 0x1000..0x2000;
    assert_eq!(submit(&mut mem, &dev, &bad_range_vm, &cmd_with(Some(da)), true), SubmitOutcome::Refused(EINVAL));

    // 3d. Early validation refusal (sampler_count != 0 -> ENOTSUPP).
    let mut bad_cmd = cmd_with(Some(da));
    bad_cmd.sampler_count = 1;
    assert_eq!(submit(&mut mem, &dev, &vm1, &bad_cmd, true), SubmitOutcome::Refused(ENOTSUPP));

    // 3e. Invalid metadata descriptor (EINVAL).
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some([0; 23])), true), SubmitOutcome::Refused(EINVAL));

    // 3f. Legacy command exceeding retained metadata pool (ENOTSUPP: plan A has register_pair=[28,9] < [30,12]).
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(None), true), SubmitOutcome::Refused(ENOTSUPP));

    // Session is still completely alive and VM 1's cache still serves cleanly!
    let before = STATE.with(|s| s.borrow().alias_calls);
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(da)), true), SubmitOutcome::Ok(3));
    assert_eq!(STATE.with(|s| s.borrow().alias_calls), before, "refused early checks left VM 1 cache intact");

    // 4. Late failure inside attempt on a cache hit must drop cached aliases/preempt and stay Refused.
    STATE.with(|s| s.borrow_mut().fail_compute_prepare = Some(ENOMEM));
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(da)), true), SubmitOutcome::Refused(ENOMEM));
    STATE.with(|s| s.borrow_mut().fail_compute_prepare = None);
    {
        let job = mem.application_compute.as_ref().unwrap();
        assert!(job.aliases.is_empty() && job.driver_preempt.is_none() && job.alias_cache.is_none(),
            "cache-hit attempt failure must clear cached aliases, driver_preempt and cache key");
    }
    let before = STATE.with(|s| s.borrow().alias_calls);
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(da)), true), SubmitOutcome::Ok(4));
    assert_eq!(STATE.with(|s| s.borrow().alias_calls), before + 1, "post-failure submit must rebuild aliases");

    // 5. VM switch must invalidate cache (miss), while repeating new VM hits cache.
    let before = STATE.with(|s| s.borrow().alias_calls);
    assert_eq!(submit(&mut mem, &dev, &vm2, &cmd_with(Some(da)), true), SubmitOutcome::Ok(5));
    assert_eq!(STATE.with(|s| s.borrow().alias_calls), before + 1, "VM switch must miss cache");
    assert_eq!(submit(&mut mem, &dev, &vm2, &cmd_with(Some(da)), true), SubmitOutcome::Ok(6));
    assert_eq!(STATE.with(|s| s.borrow().alias_calls), before + 1, "same VM2 repeat must hit cache");

    // 6. Pool generation bump (monotonic union A -> B) must miss cache; next same-VM job hits.
    let before = STATE.with(|s| s.borrow().alias_calls);
    assert_eq!(submit(&mut mem, &dev, &vm2, &cmd_with(Some(db)), true), SubmitOutcome::Ok(7));
    assert_eq!(STATE.with(|s| s.borrow().alias_calls), before + 1, "pool gen bump must miss cache");
    assert_eq!(submit(&mut mem, &dev, &vm2, &cmd_with(Some(da)), true), SubmitOutcome::Ok(8));
    assert_eq!(STATE.with(|s| s.borrow().alias_calls), before + 1, "covered plan on same gen/VM must hit cache");
    // Direct pool_gen mismatch (even with replacement == None) must also miss cache.
    mem.application_compute.as_mut().unwrap().binding.generation += 1;
    assert_eq!(submit(&mut mem, &dev, &vm2, &cmd_with(Some(da)), true), SubmitOutcome::Ok(9));
    assert_eq!(STATE.with(|s| s.borrow().alias_calls), before + 2, "pool_gen key mismatch must miss cache");

    // 7. preempt_mode switch 1 -> 0 -> 0 -> 1 must miss on switches and hit on mode-0 repeat (zeroing job.preempt).
    let before = STATE.with(|s| (s.borrow().alias_calls, s.borrow().dp_allocs));
    knob_preempt_mode::VALUE.store(0, Ordering::Relaxed);
    assert_eq!(submit(&mut mem, &dev, &vm2, &cmd_with(Some(da)), true), SubmitOutcome::Ok(10));
    assert!(mem.application_compute.as_ref().unwrap().driver_preempt.is_none());
    assert_eq!(STATE.with(|s| s.borrow().alias_calls), before.0 + 1, "preempt_mode 1->0 must miss cache");
    let mode0_preempt = mem.application_compute.as_ref().unwrap().preempt.iova();
    dirty_preempt(vm2.id(), mode0_preempt);
    assert_eq!(submit(&mut mem, &dev, &vm2, &cmd_with(Some(da)), true), SubmitOutcome::Ok(11));
    assert_eq!(STATE.with(|s| s.borrow().alias_calls), before.0 + 1, "preempt_mode 0 repeat must hit cache");
    assert!(STATE.with(|s| s.borrow().last_preempt_zero_at_prepare), "cached mode-0 preempt must be zeroed in place");

    knob_preempt_mode::VALUE.store(1, Ordering::Relaxed);
    assert_eq!(submit(&mut mem, &dev, &vm2, &cmd_with(Some(da)), true), SubmitOutcome::Ok(12));
    assert_eq!(STATE.with(|s| s.borrow().alias_calls), before.0 + 2, "preempt_mode 0->1 must miss cache");
    assert_eq!(STATE.with(|s| s.borrow().dp_allocs), before.1 + 1, "preempt_mode 0->1 must allocate driver_preempt");

    // 8. Recovery invalidation: retire_recovered clears aliases, driver_preempt, alias_cache, successful_retirement.
    assert_eq!(submit(&mut mem, &dev, &vm2, &cmd_with(Some(da)), false), SubmitOutcome::Ok(13));
    // While unretired, a second submit MUST stay Fatal (never misclassified as Refused).
    assert_eq!(submit(&mut mem, &dev, &vm2, &cmd_with(Some(da)), true), SubmitOutcome::Fatal(EBUSY));
    mem.retire_recovered_application_compute(13, 0, false).unwrap();
    {
        let job = mem.application_compute.as_ref().unwrap();
        assert!(job.aliases.is_empty() && job.driver_preempt.is_none()
            && job.alias_cache.is_none() && !job.successful_retirement);
    }
    let before = STATE.with(|s| s.borrow().alias_calls);
    assert_eq!(submit(&mut mem, &dev, &vm2, &cmd_with(Some(da)), true), SubmitOutcome::Ok(14));
    assert_eq!(STATE.with(|s| s.borrow().alias_calls), before + 1, "post-recovery submit must miss cache");

    // 9. Quarantine invalidation: keeps guard + aliases retained while clearing alias_cache.
    assert_eq!(submit(&mut mem, &dev, &vm2, &cmd_with(Some(da)), false), SubmitOutcome::Ok(15));
    mem.quarantine_application_compute();
    {
        let job = mem.application_compute.as_ref().unwrap();
        assert!(job.guard.is_some() && !job.aliases.is_empty(), "quarantine must retain stranded guard and aliases");
        assert!(job.alias_cache.is_none(), "quarantine must clear alias_cache");
    }
    assert_eq!(STATE.with(|s| s.borrow().quarantined_guards), 1);

    // 10. driver_preempt geometry mismatch forces cache miss and fresh allocation.
    drop(mem);
    reset_state();
    let mut mem = G18FirmwareMemory::new();
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(da)), true), SubmitOutcome::Ok(1));
    mem.application_compute.as_mut().unwrap().driver_preempt.as_mut().unwrap().logical_size -= mmu::UAT_PGSZ;
    let before = STATE.with(|s| (s.borrow().alias_calls, s.borrow().dp_allocs));
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(Some(da)), true), SubmitOutcome::Ok(2));
    let after = STATE.with(|s| (s.borrow().alias_calls, s.borrow().dp_allocs));
    assert_eq!(after, (before.0 + 1, before.1 + 1), "driver_preempt geometry mismatch must miss cache");

    // 11. Diagnostic bypass (g18_app_prepare_test=1 on legacy command): fastpath_active=false, checkpoints clear cache.
    drop(mem);
    reset_state();
    let mut mem = G18FirmwareMemory::new();
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(None), true), SubmitOutcome::Ok(1));
    assert!(!mem.application_compute.as_ref().unwrap().aliases.is_empty());
    let before = STATE.with(|s| s.borrow().alias_calls);
    knob_prepare_test::VALUE.store(1, Ordering::Relaxed);
    assert_eq!(submit(&mut mem, &dev, &vm1, &cmd_with(None), true), SubmitOutcome::Ok(2));
    assert!(STATE.with(|s| s.borrow().alias_calls) > before, "diagnostic prepare_test must bypass alias cache");
    drop(mem);
    assert_eq!(STATE.with(|s| s.borrow().high_used), 0, "all DYNAMIC_HIGH allocations released on teardown");

    println!("PASS lifecycle: early pre-clear refusals stay Refused, cache hits re-zero in place, and VM/gen/mode/recovery/quarantine/diagnostic invalidations hold");
}

fn main() {
    test_plan_bounds();
    test_dynamic_high_fallback();
    test_fresh_block_enomem_fallback();
    test_early_refusals_and_cache_lifecycle();
}
'''


def sub(old, new):
    def apply(code):
        assert old in code, 'mutation anchor missing: ' + old
        return code.replace(old, new, 1)
    return apply


MUTATIONS = {
    'unpublished-checks-aliases': sub(
        'Some(job) => job.retired && job.guard.is_none()\n                && job.previous_pool.is_none()',
        'Some(job) => job.retired && job.guard.is_none() && job.aliases.is_empty()\n                && job.previous_pool.is_none()',
    ),
    'no-union-fallback': sub(
        '                Err(error) => match req.fallback {\n'
        '                    Some(exact) => build_replacement(exact)?,\n'
        '                    None => return Err(error),\n'
        '                },',
        '                Err(error) => return Err(error),',
    ),
    'covers-ignores-sma': sub(
        '&& self.sma_units >= other.sma_units',
        '&& true',
    ),
    'union-skips-recompute': sub(
        'let bytes = min_bytes\n            .max(a.bytes)\n            .max(b.bytes)',
        'let bytes = a.bytes\n            .max(b.bytes)',
    ),
    'cache-ignores-vm': sub(
        'vm_id: vm.id(),',
        'vm_id: 0,',
    ),
    'cache-ignores-pool-gen': sub(
        'pool_gen: binding.generation,',
        'pool_gen: 0,',
    ),
    'cache-ignores-preempt-mode': sub(
        'preempt_mode: knobs.preempt_mode,',
        'preempt_mode: 0,',
    ),
    'cache-skips-driver-preempt-zero': sub(
        'let dp = job.driver_preempt.as_mut().ok_or(EIO)?;\n                    dp.with_bytes_mut(|bytes| { bytes.fill(0); Ok(()) })?;',
        'let dp = job.driver_preempt.as_mut().ok_or(EIO)?;',
    ),
    'cache-skips-mode0-preempt-zero': sub(
        'let preempt = job.preempt.iova();\n                    job.preempt.with_bytes_mut(|bytes| { bytes.fill(0); Ok(()) })?;\n                    knobs.preempt_bytes = 0x4000;',
        'let preempt = job.preempt.iova();\n                    knobs.preempt_bytes = 0x4000;',
    ),
    'attempt-err-keeps-cache': sub(
        '                if reuse_vm_cache {\n'
        '                    job.aliases.clear();\n'
        '                    job.driver_preempt = None;\n'
        '                    job.alias_cache = None;\n'
        '                }',
        '',
    ),
    'recovery-keeps-cache': sub(
        '        job.aliases.clear();\n'
        '        job.driver_preempt = None;\n'
        '        job.alias_cache = None;\n'
        '        job.guard = None;',
        '        job.guard = None;',
    ),
    'quarantine-keeps-cache': sub(
        '        if let Some(job) = &mut self.application_compute {\n'
        '            if let Some(guard) = &job.guard { guard.quarantine(); }\n'
        '            job.alias_cache = None;\n'
        '        }',
        '        if let Some(job) = &mut self.application_compute {\n'
        '            if let Some(guard) = &job.guard { guard.quarantine(); }\n'
        '        }',
    ),
}


def build(read):
    addr_src = read(ADDR_MAP)
    addr_lines = '\n        '.join(
        const_line(addr_src, name)
        for name in (
            'KERNEL_BASE',
            'COMPACT_BIAS',
            'DYNAMIC_HIGH_START',
            'DYNAMIC_HIGH_END',
            'APPLICATION_COMPUTE_PREEMPT_DRIVER',
            'APPLICATION_COMPUTE_PREEMPT_DRIVER_BYTES',
        )
    )
    app_src = extract_application_compute(read(COMPUTE))
    # Adapt kernel::KBox::new to host Box wrapper without touching production code.
    app_src = app_src.replace('KBox::new(', 'KBoxHelper::new(')
    return (
        HARNESS
        .replace('@@ADDRESS_MAP@@', addr_lines)
        .replace('@@COMPUTE_INPUTS@@', read(INPUTS))
        .replace('@@COMPUTE_PLAN@@', extract_plan(read(PLAN)))
        .replace('@@APP_COMPUTE@@', app_src)
    )


def source_checks(read):
    compute_session = item(read(COMPUTE_SESSION), 'pub(super) fn submit_application_compute(')
    arm = compute_session[compute_session.index('.prepare_application_compute(&self.dev, vm, translated)'):]
    arm = arm[:arm.index('if generation == 1')]
    assert 'memory.application_compute_unpublished()' in arm \
        and 'Failure::Job(JobFailure::Refused(error))' in arm \
        and 'Failure::Fatal(error)' in arm, arm
    print('PASS source: submit_application_compute classifies prepare errors via application_compute_unpublished()')


def compile_run(code, out, name, rustc):
    path = out / (name + '.rs')
    path.write_text(code)
    binary = out / name
    built = subprocess.run(
        rustc + ['--edition=2021', '-O', str(path), '-o', str(binary)],
        capture_output=True, text=True,
    )
    if built.returncode != 0:
        raise SystemExit(f'{name}: host build failed\n{built.stderr}')
    return subprocess.run([str(binary)], capture_output=True, text=True)


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument('--output', type=Path, help='Work directory (default: a temporary one)')
    p.add_argument('--rustc', default=os.environ.get('HOSTRUSTC') or os.environ.get('RUSTC', 'rustc'))
    p.add_argument('--mutations', action='store_true',
                   help='Also require every targeted mutant to fail')
    a = p.parse_args()
    out = (a.output or Path(tempfile.mkdtemp(prefix='g18-compute-fastpath-'))).resolve()
    out.mkdir(parents=True, exist_ok=True)
    rustc = [a.rustc]

    def tip(path):
        return (ROOT / path).read_text()

    source_checks(tip)
    result = compile_run(build(tip), out, 'fixed', rustc)
    if result.returncode != 0:
        sys.exit('FAIL fixed code\n' + result.stdout + result.stderr)
    print(result.stdout.strip())
    if not a.mutations:
        return
    killed = 0
    for name, apply in MUTATIONS.items():
        code = apply(build(tip))
        result = compile_run(code, out, 'mutant-' + name, rustc)
        if result.returncode == 0 or 'panicked at' not in result.stderr:
            sys.exit(f'FAIL mutant {name} survived\n{result.stdout}{result.stderr}')
        reason = next(
            (l for l in result.stderr.splitlines() if l and 'panicked at' not in l and 'note:' not in l),
            '',
        )
        print(f'PASS mutant killed: {name}: {reason.strip()}')
        killed += 1
    print(f'PASS {killed}/{len(MUTATIONS)} mutants killed')


if __name__ == '__main__':
    main()
