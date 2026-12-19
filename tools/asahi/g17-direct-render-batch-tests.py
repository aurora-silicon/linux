#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host tests for G17 bounded same-slot direct render batch loans.

Compiles the production `Shared::{note_render_missed_events, clear_render_missed_event,
render_missed_event}` (`g17/mod.rs`), `Registry::render_missed_event_mask()`
(`runtime/render.rs`), `MAX_LOAN_BATCH` / `QueuedBatchOutcome` / `DrainNext` /
`RtQueue::peek_next()` / `RtInner::{pop_published_locked, drain}` (`job.rs`),
`Firmware::{lend_render_batch, return_render_batch}` and `Backend::render_direct_batch()`
(`runtime/render/direct.rs`), and `Backend::try_render_queued_batch()`
(`runtime/render/submit.rs`), alongside structural checks on `runtime/events.rs`,
`runtime/render/observe.rs`, and `runtime/backend.rs`, to verify:

1. 4-packet same-slot batch lends and returns the pair once (`lend == 1`, `return == 1`),
   publishes in strict FIFO order, releases `port.render_lock()` between packets (never
   held across `pair.prepare()`), and coalesces doorbells (first rings, middle defer,
   last rings -> 2 doorbells).
2. 9-packet tail burst (`[4, 4, 1]`) completes in strict FIFO order with 3 total lends
   (3x fewer `shared.state.lock()` pairs) and 2 coalesced doorbells.
3. Mid-batch `render_missed_events` bit set by `rt_ev` after packet 1 causes immediate
   early yield before packet 2, clean rollback of unused packets 2..3 (pool preps,
   buffer refs, render leases, publication claims, backlog), immediate
   `observe_returned_render()`, mirror bit clearing, and lossless drain on the next turn.
4. Sibling-slot admission switch on packet 2 splits cleanly into `[0, 1]` on slot 1 and
   `[2, 3]` on slot 2 without ever merging packets across different slots.
5. Mid-batch hard error and mid-batch recovery open preserve published packets `0..j`,
   cleanly roll back unused packets `j..k`, flush pending doorbells, and preserve recovery
   return-before-lease-drop ordering.
6. External `sources()`, tight `pair.room_count()`, and `host_growth_target()` cleanly
   truncate batch extension without leaking resources.

  --mutation NAME   break the production source first; the run must fail
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

G17 = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi/g17'

MUTATIONS = {
    'ignore-missed-event-break': (
        'direct',
        '                if self.shared.render_missed_event(slot)\n',
        '                if false\n',
    ),
    'skip-unused-rollback': (
        'direct',
        '            } else {\n'
        '                let rollback = self.rollback_render_pool(prep);\n'
        '                if let Err(err) = self.queues.buffers.release(loan.items[j].buffer) {\n',
        '            } else {\n'
        '                let _ = prep;\n'
        '                let rollback: Result = Ok(());\n'
        '                if let Err(err) = Ok::<(), Error>(()) {\n',
    ),
    'merge-different-slots': (
        'submit',
        '            if lease_i.slot() != slot {\n'
        '                drop(lease_i);\n'
        '                break;\n'
        '            }\n',
        '            let _ = lease_i.slot();\n',
    ),
    'skip-clear-missed-mirror': (
        'direct',
        '        let missed_event = self.queues.render.take_missed_event(slot);\n'
        '        self.primary.state.shared.clear_render_missed_event(slot);\n',
        '        let missed_event = self.queues.render.take_missed_event(slot);\n',
    ),
    'skip-note-missed-mirror': (
        'observe',
        '        if matched != [0; 2] {\n'
        '            let missed = self.queues.render_missed_event_mask();\n'
        '            self.primary.state.shared.note_render_missed_events(missed);\n'
        '        }\n',
        '        let _ = matched;\n',
    ),
    'allow-sources-in-batch': (
        'submit',
        '                || pkt.completion.sources().is_some()\n',
        '                || false\n',
    ),
    'skip-batch-doorbell-flush': (
        'direct',
        '            } else if recovery_started || returned.is_err() || batch_err || !can_defer_tail {\n',
        '            } else if recovery_started {\n',
    ),
    'skip-fast-observe-clear': (
        'observe',
        '            self.primary\n'
        '                .state\n'
        '                .shared\n'
        '                .clear_render_missed_event(slot as u8);\n',
        '',
    ),
    'early-return-discard-prepared': (
        'direct',
        '                                if let Err(err) = pair.discard_prepared(pkt) {\n'
        '                                    if first_err.is_none() {\n'
        '                                        first_err = Some(err);\n'
        '                                    }\n'
        '                                }\n',
        '                                pair.discard_prepared(pkt)?;\n',
    ),
    'drop-published-wdog-on-err': (
        'job',
        '                                            let keep_wdog = outcome.results[i].is_ok()\n'
        '                                                || refs[i].is_published();\n',
        '                                            let keep_wdog = outcome.results[i].is_ok();\n',
    ),
}


def replace_once(text: str, old: str, new: str) -> str:
    assert text.count(old) == 1, f'{old!r}: {text.count(old)} matches, expected 1'
    return text.replace(old, new, 1)


def item(source: str, signature: str) -> str:
    assert source.count(signature) == 1, f'{signature!r}: {source.count(signature)} matches'
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def ordered_ok(source: str, *parts: str) -> bool:
    pos = -1
    for part in parts:
        idx = source.find(part, pos + 1)
        if idx < 0:
            return False
        pos = idx
    return True


def build_harness(src: dict) -> str:
    mod_src = src['mod']
    render_src = src['render']
    events_src = src['events']
    observe_src = src['observe']
    direct_src = src['direct']
    submit_src = src['submit']
    backend_src = src['backend']
    job_src = src['job']
    sleep_src = src['sleep']

    # Extract production items.
    note_missed_fn = item(mod_src, '    pub(in crate::g17) fn note_render_missed_events(')
    clear_missed_fn = item(mod_src, '    pub(in crate::g17) fn clear_render_missed_event(')
    check_missed_fn = item(mod_src, '    pub(in crate::g17) fn render_missed_event(')
    missed_mask_fn = item(render_src, '    pub(in crate::g17) fn render_missed_event_mask(')

    batch_outcome_struct = item(job_src, 'pub(crate) struct QueuedBatchOutcome')
    guard_trait = item(job_src, 'pub(crate) trait InlineDoorbellBackend')
    guard_struct = item(
        job_src, "pub(crate) struct InlineDoorbellGuard<'a, B: InlineDoorbellBackend>"
    )
    guard_impl = item(
        job_src, "impl<'a, B: InlineDoorbellBackend> InlineDoorbellGuard<'a, B>"
    )
    guard_drop = item(
        job_src, "impl<B: InlineDoorbellBackend> Drop for InlineDoorbellGuard<'_, B>"
    )
    drain_next_enum = item(job_src, 'enum DrainNext')
    reap_fn = item(job_src, '    fn reap_completed(&mut self,')
    oldest_fn = item(job_src, '    fn oldest_active_fence(&self) -> Option<Fence>')
    peek_fn = item(job_src, '    fn peek_next(')
    pop_fn = item(job_src, '    fn pop_published_locked(')
    drain_fn = item(job_src, '    fn drain(&self, nonblocking: bool) -> bool')

    batch_item_struct = item(direct_src, 'struct BatchLoanItem')
    batch_item_impl = item(direct_src, 'impl BatchLoanItem')
    batch_loan_struct = item(direct_src, 'pub(in crate::g17::runtime) struct BatchLoan')
    lend_batch_fn = item(direct_src, '    fn lend_render_batch(')
    return_batch_fn = item(direct_src, '    fn return_render_batch(')
    render_batch_fn = item(direct_src, '    pub(in crate::g17::runtime) fn render_direct_batch(')
    try_batch_fn = item(submit_src, '    pub(in crate::g17) fn try_render_queued_batch(')

    # Structural checks across runtime wiring.
    events_retain_fn = item(events_src, '    fn retain_render_completions(&mut self, masks: [u64; 2])')
    observe_drain_fn = item(observe_src, '    pub(in crate::g17::runtime) fn drain_render_deferred(')
    observe_fast_fn = item(observe_src, '    fn fast_observe_renders(')
    return_single_fn = item(direct_src, '    fn return_render(')
    backend_batch_fn = item(backend_src, '    fn try_publish_queued_batch(')

    events_mirror_ok = ordered_ok(
        events_retain_fn,
        'let matched = self.firmware.queues.retain_render_completions(masks);',
        'if matched != [0; 2] {',
        'let missed = self.firmware.queues.render_missed_event_mask();',
        'note_render_missed_events(missed);',
    )
    observe_mirror_ok = ordered_ok(
        observe_drain_fn,
        'let matched = self.queues.retain_render_completions(masks);',
        'if matched != [0; 2] {',
        'let missed = self.queues.render_missed_event_mask();',
        'self.primary.state.shared.note_render_missed_events(missed);',
    )
    fast_observe_clear_ok = ordered_ok(
        observe_fast_fn,
        'let missed = self.queues.render.take_missed_event(slot as u8);',
        'clear_render_missed_event(slot as u8);',
    )
    cold_boot_clear_ok = ordered_ok(
        sleep_src,
        'self.queues.retire_for_cold_boot();',
        'shared.clear_all_render_missed_events();',
    )
    return_single_clear_ok = ordered_ok(
        return_single_fn,
        'let missed = self.queues.render.take_missed_event(slot);',
        'self.primary.state.shared.clear_render_missed_event(slot);',
    )
    backend_wire_ok = ordered_ok(
        backend_batch_fn,
        'Engine::Render => self.try_render_queued_batch(',
        'packets,',
        'doorbells,',
        'drain_started,',
        'has_more_after_batch,',
        'Engine::Compute => None,',
    )
    render_lock_scope_ok = ordered_ok(
        render_batch_fn,
        'for j in 0..k {',
        'pair.prepare(',
        'let render = port.render_lock();',
        'let mut host = DirectHost {',
        'pair.publish(',
        'drop(host);',
    )

    def adapt(code: str) -> str:
        return (
            code.replace('pub(in crate::g17::runtime) ', '')
            .replace('pub(in crate::g17) ', '')
            .replace('pub(crate) ', '')
            .replace('pub(super) ', '')
            .replace('crate::g17::job::', '')
            .replace('crate::g17::pairs::', '')
            .replace('crate::g17::fw::kick::', '')
            .replace('crate::g17::queue::admission::', '')
            .replace('crate::g17::recovery::Memory::recovery_state', 'recovery_state_of')
            .replace('crate::mmu::Uat', 'Uat')
            .replace('super::pools::', '')
            .replace('super::dependencies::', '')
            .replace('super::super::', '')
            .replace('super::now_ns()', 'now_ns()')
            .replace('super::trace::schedule', 'trace_schedule')
            .replace('KBox<Pair>', 'Box<Pair>')
            .replace('GFP_KERNEL_ACCOUNT', '0')
            .replace('GFP_KERNEL', '0')
            .replace('GFP_NOWAIT', '0')
            .replace('core::ptr::null_mut()', 'std::ptr::null_mut()')
        )

    return f'''
#![allow(dead_code, unused_imports, unused_variables, unused_mut)]
use std::cell::{{Cell, RefCell}};
use std::collections::VecDeque;
use std::sync::atomic::{{AtomicBool, AtomicPtr, AtomicU32, AtomicU64, AtomicUsize, Ordering}};
use std::sync::{{Arc, Mutex, MutexGuard}};

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
struct Error(i32);
impl Error {{
    fn to_errno(self) -> i32 {{ self.0 }}
}}
const EIO: Error = Error(-5);
const EAGAIN: Error = Error(-11);
const ENOMEM: Error = Error(-12);
const EBUSY: Error = Error(-16);
const ENODEV: Error = Error(-19);
const EINVAL: Error = Error(-22);
const ENOSPC: Error = Error(-28);
const EOVERFLOW: Error = Error(-75);
const ECANCELED: Error = Error(-125);
type Result<T = ()> = std::result::Result<T, Error>;

const TIMEOUT_MS: u32 = 2000;
const MAX_LOAN_BATCH: usize = 4;
const COMPUTE_CHANNELS_MAX: usize = 3;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Engine {{
    Render,
    Compute,
}}
impl Engine {{
    fn index(self) -> usize {{
        match self {{
            Self::Render => 0,
            Self::Compute => 1,
        }}
    }}
}}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct KickDependency(u64);
impl KickDependency {{
    const ZERO: Self = Self(0);
}}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct SiblingRenderDependencies;
impl SiblingRenderDependencies {{
    const EMPTY: Self = Self;
    fn merge_into(&self, _deps: &mut RenderDependencies) -> Result {{ Ok(()) }}
}}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct PublicationLease {{
    free_list_generation: u64,
    buffer_token: u64,
    buffer_context: Option<u32>,
}}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct RenderAddresses {{
    stamps: [u64; 2],
}}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum FastRenderOutcome {{
    Fallback,
    Idle,
    Done,
    Rescan,
}}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Preparation {{
    generation: u64,
    id: u16,
}}

struct KMutex<T>(Mutex<T>);
impl<T> KMutex<T> {{
    fn new(v: T) -> Self {{ Self(Mutex::new(v)) }}
    fn lock(&self) -> MutexGuard<'_, T> {{ self.0.lock().unwrap() }}
    fn try_lock(&self) -> Option<MutexGuard<'_, T>> {{ self.0.try_lock().ok() }}
}}

struct KVVec<T> {{
    inner: Vec<T>,
}}
impl<T> KVVec<T> {{
    fn new() -> Self {{ Self {{ inner: Vec::new() }} }}
    fn reserve(&mut self, additional: usize, _flags: u32) -> Result {{
        self.inner.reserve(additional);
        Ok(())
    }}
    fn push(&mut self, val: T, _flags: u32) -> Result {{
        self.inner.push(val);
        Ok(())
    }}
    fn push_within_capacity(&mut self, val: T) -> std::result::Result<(), T> {{
        if self.inner.len() == self.inner.capacity() {{
            return Err(val);
        }}
        self.inner.push(val);
        Ok(())
    }}
    fn push_or_return(&mut self, val: T, flags: u32) -> std::result::Result<(), T> {{
        if self.reserve(1, flags).is_err() {{
            return Err(val);
        }}
        self.push_within_capacity(val)
    }}
    fn clear(&mut self) {{ self.inner.clear(); }}
    fn is_empty(&self) -> bool {{ self.inner.is_empty() }}
    fn len(&self) -> usize {{ self.inner.len() }}
    fn get(&self, idx: usize) -> Option<&T> {{ self.inner.get(idx) }}
    fn get_mut(&mut self, idx: usize) -> Option<&mut T> {{ self.inner.get_mut(idx) }}
    fn iter(&self) -> std::slice::Iter<'_, T> {{ self.inner.iter() }}
    fn iter_mut(&mut self) -> std::slice::IterMut<'_, T> {{ self.inner.iter_mut() }}
    fn drain(&mut self, range: std::ops::RangeTo<usize>) {{ self.inner.drain(range); }}
}}
impl<T> std::ops::Deref for KVVec<T> {{
    type Target = [T];
    fn deref(&self) -> &[T] {{ &self.inner }}
}}
impl<T> std::ops::DerefMut for KVVec<T> {{
    fn deref_mut(&mut self) -> &mut [T] {{ &mut self.inner }}
}}

#[derive(Clone)]
struct FenceState {{
    id: u32,
    signaled: Arc<AtomicBool>,
    err: Arc<Mutex<Option<Error>>>,
}}
#[derive(Clone)]
struct Fence(FenceState);
impl Fence {{
    fn new(id: u32, signaled: bool) -> Self {{
        Self(FenceState {{
            id,
            signaled: Arc::new(AtomicBool::new(signaled)),
            err: Arc::new(Mutex::new(None)),
        }})
    }}
    fn signal(&self) {{ self.0.signaled.store(true, Ordering::Release); }}
    fn set_error(&self, err: Error) {{ *self.0.err.lock().unwrap() = Some(err); }}
    fn error(&self) -> Option<Error> {{ *self.0.err.lock().unwrap() }}
    fn is_signaled(&self) -> bool {{ self.0.signaled.load(Ordering::Acquire) }}
    fn raw(&self) -> *mut core::ffi::c_void {{ self.0.id as usize as *mut core::ffi::c_void }}
}}

fn fence_status(f: &Fence) -> i32 {{ if f.is_signaled() {{ 1 }} else {{ 0 }} }}
fn completion_fence_status(f: &Fence) -> i32 {{ fence_status(f) }}
fn now_ns() -> u64 {{ 1_000_000_000 }}
fn trace_schedule(_pkt: &Arc<Packet>, _phase: i32, _arg: i32) {{}}

struct Policy {{ priority: u8 }}
impl Policy {{ fn priority(&self) -> u8 {{ self.priority }} }}

struct Context {{
    id: u32,
    m5: bool,
    priority: u8,
    published_marked: AtomicBool,
}}
impl Context {{
    fn new(id: u32, priority: u8) -> Arc<Self> {{
        Arc::new(Self {{
            id,
            m5: false,
            priority,
            published_marked: AtomicBool::new(false),
        }})
    }}
    fn id(&self) -> u32 {{ self.id }}
    fn is_m5(&self) -> bool {{ self.m5 }}
    fn policy(&self) -> Policy {{ Policy {{ priority: self.priority }} }}
    fn mark_published(&self) {{ self.published_marked.store(true, Ordering::Release); }}
}}

struct Status(AtomicU32);
impl Status {{ fn get(&self) -> u32 {{ self.0.load(Ordering::Acquire) }} }}

struct WorkState {{
    busy: AtomicBool,
}}
impl WorkState {{
    fn acquire(&self, _engine: Engine) -> Result<u32> {{
        if self.busy.load(Ordering::Acquire) {{ Err(EBUSY) }} else {{ Ok(1) }}
    }}
}}

struct RenderLease {{
    slot: u8,
    pool: Arc<Admission>,
}}
impl RenderLease {{
    fn slot(&self) -> u8 {{ self.slot }}
}}
impl Drop for RenderLease {{
    fn drop(&mut self) {{
        self.pool.release_slot(self.slot);
    }}
}}

struct Completion {{
    hw_fence: Fence,
    status: Status,
    work_state: WorkState,
    has_sources: bool,
    lease: Mutex<Option<RenderLease>>,
    failed_unpublished: Mutex<Option<Error>>,
}}
impl Completion {{
    fn status(&self) -> &Status {{ &self.status }}
    fn work_state(&self) -> Result<&WorkState> {{ Ok(&self.work_state) }}
    fn sources(&self) -> Option<()> {{ self.has_sources.then_some(()) }}
    fn check_source_inputs(&self) -> Result {{ Ok(()) }}
    fn scheduler_fence(&self) -> Fence {{ self.hw_fence.clone() }}
    fn attach_render_lease(&self, lease: RenderLease) -> Result {{
        let mut g = self.lease.lock().unwrap();
        assert!(g.is_none(), "double attach_render_lease");
        *g = Some(lease);
        Ok(())
    }}
    fn detach_render_lease(&self) -> Option<RenderLease> {{
        self.lease.lock().unwrap().take()
    }}
    fn has_lease(&self) -> bool {{
        self.lease.lock().unwrap().is_some()
    }}
    fn fail_unpublished(&self, err: Error) {{
        *self.failed_unpublished.lock().unwrap() = Some(err);
        let _ = self.lease.lock().unwrap().take();
    }}
}}

#[derive(Clone, Copy)]
struct Order {{
    sequence: u64,
    wait_through: [Option<u64>; 2],
    tiling_wait_through: [Option<u64>; 2],
}}

struct Packet {{
    id: u32,
    context: Arc<Context>,
    completion: Completion,
    order: Order,
    footprint: Option<u32>,
    published: AtomicBool,
    in_publication: AtomicBool,
    backlog_counted: AtomicBool,
    cancelled: AtomicBool,
    needs_growth: AtomicBool,
    fail_publish: Mutex<Option<Error>>,
    trigger_missed_after_publish: AtomicBool,
    trigger_recovery_after_publish: AtomicBool,
    admitted_slot_override: u8,
}}
impl Packet {{
    fn new(id: u32, ctx: Arc<Context>, slot: u8) -> Arc<Self> {{
        Arc::new(Self {{
            id,
            context: ctx,
            completion: Completion {{
                hw_fence: Fence::new(1000 + id, false),
                status: Status(AtomicU32::new(0)),
                work_state: WorkState {{ busy: AtomicBool::new(false) }},
                has_sources: false,
                lease: Mutex::new(None),
                failed_unpublished: Mutex::new(None),
            }},
            order: Order {{
                sequence: u64::from(id) + 1,
                wait_through: [None, None],
                tiling_wait_through: [None, None],
            }},
            footprint: Some(1),
            published: AtomicBool::new(false),
            in_publication: AtomicBool::new(false),
            backlog_counted: AtomicBool::new(false),
            cancelled: AtomicBool::new(false),
            needs_growth: AtomicBool::new(false),
            fail_publish: Mutex::new(None),
            trigger_missed_after_publish: AtomicBool::new(false),
            trigger_recovery_after_publish: AtomicBool::new(false),
            admitted_slot_override: slot,
        }})
    }}
    fn is_published(&self) -> bool {{ self.published.load(Ordering::Acquire) }}
    fn cancel_requested(&self) -> bool {{ self.cancelled.load(Ordering::Acquire) }}
    fn has_failed_input(&self) -> bool {{ false }}
    fn check_firmware_producers(&self) -> Result {{ Ok(()) }}
    fn begin_publication(&self) -> bool {{
        if self.cancelled.load(Ordering::Acquire) {{
            return false;
        }}
        self.in_publication
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
    }}
    fn abandon_publication(&self) {{
        assert!(self.in_publication.swap(false, Ordering::AcqRel), "abandon without begin");
    }}
    fn count_backlog(&self) {{
        self.backlog_counted.store(true, Ordering::Release);
    }}
    fn take_backlog(&self) -> bool {{
        self.backlog_counted.swap(false, Ordering::AcqRel)
    }}
}}

struct Request<'a>(&'a Packet);
impl<'a> Request<'a> {{
    fn of(pkt: &'a Packet) -> Option<Self> {{ Some(Self(pkt)) }}
}}

struct Admission {{
    slot_refs: Mutex<[usize; 64]>,
    acquire_calls: AtomicUsize,
    note_published_calls: AtomicUsize,
}}
impl Admission {{
    fn new() -> Arc<Self> {{
        Arc::new(Self {{
            slot_refs: Mutex::new([0; 64]),
            acquire_calls: AtomicUsize::new(0),
            note_published_calls: AtomicUsize::new(0),
        }})
    }}
    fn try_acquire_render(
        self: &Arc<Self>,
        _owner: u64,
        _pairs: usize,
        request: Option<Request<'_>>,
    ) -> Result<Option<RenderLease>> {{
        self.acquire_calls.fetch_add(1, Ordering::Relaxed);
        let slot = request.unwrap().0.admitted_slot_override;
        let mut refs = self.slot_refs.lock().unwrap();
        refs[usize::from(slot)] += 1;
        Ok(Some(RenderLease {{ slot, pool: self.clone() }}))
    }}
    fn release_slot(&self, slot: u8) {{
        let mut refs = self.slot_refs.lock().unwrap();
        assert!(refs[usize::from(slot)] > 0, "underflow on slot {{slot}}");
        refs[usize::from(slot)] -= 1;
    }}
    fn refs(&self, slot: u8) -> usize {{
        self.slot_refs.lock().unwrap()[usize::from(slot)]
    }}
    fn note_published(&self, _slot: u8) {{
        self.note_published_calls.fetch_add(1, Ordering::Relaxed);
    }}
    fn publication_barriers(
        &self,
        _owner: u64,
        _slot: u8,
        _seq: u64,
        _fp: &u32,
        _prefix: Option<u64>,
        _out: &mut [KickDependency; 4],
    ) -> Result<usize> {{
        Ok(0)
    }}
}}

struct RenderDependencies {{
    compute: [KickDependency; COMPUTE_CHANNELS_MAX],
    compute_count: usize,
    fragment_compute: [KickDependency; COMPUTE_CHANNELS_MAX],
    fragment_compute_count: usize,
    sibling_in_flight: bool,
    hazards: [KickDependency; 4],
    hazard_count: usize,
}}
impl RenderDependencies {{
    const EMPTY: Self = Self {{
        compute: [KickDependency::ZERO; COMPUTE_CHANNELS_MAX],
        compute_count: 0,
        fragment_compute: [KickDependency::ZERO; COMPUTE_CHANNELS_MAX],
        fragment_compute_count: 0,
        sibling_in_flight: false,
        hazards: [KickDependency::ZERO; 4],
        hazard_count: 0,
    }};
}}

struct DrmDev;
struct Uat;
struct Allocator<'a> {{
    dev: &'a DrmDev,
    uat: &'a Arc<Uat>,
    client: Option<()>,
}}

struct RenderPool {{
    id: u16,
    vacant: bool,
}}
impl RenderPool {{
    fn vacant(&self) -> bool {{ self.vacant }}
    fn id(&self) -> u16 {{ self.id }}
}}

struct Pair {{
    slot: u8,
    owner: u64,
    context: Arc<Context>,
    pool: Arc<RenderPool>,
    buffer_id: u8,
    room_limit: usize,
    published_ids: Arc<Mutex<Vec<u32>>>,
    active_packets: Vec<Arc<Packet>>,
    prepared: Option<Arc<Packet>>,
    discarded_ids: Arc<Mutex<Vec<u32>>>,
    graph_started: bool,
    render_lock_held: Arc<AtomicBool>,
    prepare_while_locked: Arc<AtomicUsize>,
    shared: Arc<Shared>,
    port: Arc<Port>,
    global_published: Arc<Mutex<Vec<(u8, u32)>>>,
    fail_discard: Arc<AtomicBool>,
}}
impl Pair {{
    fn matches(&self, owner: u64, ctx: &Arc<Context>) -> Result<bool> {{
        Ok(self.owner == owner && Arc::ptr_eq(&self.context, ctx))
    }}
    fn direct_ready(&self, ctx: &Arc<Context>, _priority: u8) -> bool {{
        Arc::ptr_eq(&self.context, ctx)
            && self.prepared.is_none()
            && self.published_ids.lock().unwrap().len() < self.room_limit
    }}
    fn pool(&self) -> &Arc<RenderPool> {{ &self.pool }}
    fn replay_front(&self) -> Option<()> {{ None }}
    fn room_count(&self) -> usize {{
        self.room_limit.saturating_sub(self.published_ids.lock().unwrap().len())
    }}
    fn qids(&self) -> [u8; 2] {{ [self.slot * 2, self.slot * 2 + 1] }}
    fn buffer_id(&self) -> u8 {{ self.buffer_id }}
    fn m5_pb_state_va(&self) -> Option<u64> {{ None }}
    fn host_growth_target(&mut self, pkt: &Packet) -> Result<Option<()>> {{
        if pkt.needs_growth.load(Ordering::Acquire) {{ Ok(Some(())) }} else {{ Ok(None) }}
    }}
    fn graph_started(&self) -> bool {{ self.graph_started }}
    fn release_owner(&mut self) {{}}
    fn discard_prepared(&mut self, pkt: &Arc<Packet>) -> Result {{
        if self.fail_discard.load(Ordering::Acquire) {{
            return Err(EIO);
        }}
        if let Some(p) = self.prepared.as_ref() {{
            if Arc::ptr_eq(p, pkt) {{
                self.discarded_ids.lock().unwrap().push(pkt.id);
                self.prepared = None;
            }}
        }}
        Ok(())
    }}
    fn prepare(
        &mut self,
        _alloc: &Allocator<'_>,
        pkt: &Arc<Packet>,
        _addr: RenderAddresses,
        _backlog: usize,
    ) -> Result {{
        if self.render_lock_held.load(Ordering::Acquire) {{
            self.prepare_while_locked.fetch_add(1, Ordering::Relaxed);
        }}
        assert!(self.prepared.is_none(), "double prepare without publish/discard");
        self.prepared = Some(pkt.clone());
        Ok(())
    }}
    fn own_dependencies(&self, _owner: u64, _pkt: &Arc<Packet>) -> Result<RenderDependencies> {{
        Ok(RenderDependencies::EMPTY)
    }}
    fn publish(
        &mut self,
        pkt: Arc<Packet>,
        _deps: &RenderDependencies,
        lease: PublicationLease,
        host: &mut DirectHost<'_>,
        _emit: &mut impl FnMut(u32) -> Result,
    ) -> Result {{
        if let Some(err) = pkt.fail_publish.lock().unwrap().take() {{
            return Err(err);
        }}
        self.prepared = None;
        self.graph_started = true;
        pkt.published.store(true, Ordering::Release);
        self.published_ids.lock().unwrap().push(pkt.id);
        self.global_published.lock().unwrap().push((self.slot, pkt.id));
        let priority = pkt.context.policy().priority();
        let trigger_missed = pkt.trigger_missed_after_publish.load(Ordering::Acquire);
        let trigger_recovery = pkt.trigger_recovery_after_publish.load(Ordering::Acquire);
        self.active_packets.push(pkt);
        host.activation = Some((self.pool.id(), lease.free_list_generation));
        // Release render lock before doorbell, matching DirectHost::notify_render().
        host.notify_render(priority)?;
        // Simulate asynchronous hardware events arriving immediately after publish.
        if trigger_missed {{
            // Set entry.missed_event via shared side channel (mirrors rt_ev under state lock).
            self.shared.inject_missed_slot(self.slot);
        }}
        if trigger_recovery {{
            self.port.recovery_state.store(1, Ordering::Release);
        }}
        Ok(())
    }}
}}

struct RenderEntry {{
    pair: Option<Box<Pair>>,
    published: bool,
    closed: bool,
    constructing: bool,
    preparing: Option<Arc<Packet>>,
    growing: bool,
    parked: Option<()>,
    pending_error: Option<()>,
    pending_timeout: bool,
    missed_event: bool,
}}

struct Buffers {{
    refs: [usize; 16],
    acquires: usize,
    releases: usize,
}}
impl Buffers {{
    fn new() -> Self {{ Self {{ refs: [0; 16], acquires: 0, releases: 0 }} }}
    fn acquire_owner(&mut self, id: u8) -> Result<(u8, u64)> {{
        self.refs[usize::from(id)] += 1;
        self.acquires += 1;
        Ok((id, 1))
    }}
    fn acquire_owner_bound(&mut self, id: u8, _ctx: u32, _va: u64) -> Result<(u8, u64)> {{
        self.acquire_owner(id)
    }}
    fn release(&mut self, id: u8) -> Result {{
        assert!(self.refs[usize::from(id)] > 0, "buffer release underflow");
        self.refs[usize::from(id)] -= 1;
        self.releases += 1;
        Ok(())
    }}
}}

struct Pools {{
    preparing: usize,
    active: usize,
    rollbacks: usize,
}}
impl Pools {{
    fn new() -> Self {{ Self {{ preparing: 0, active: 0, rollbacks: 0 }} }}
    fn prepare(&mut self, _init: &InitData, pool: &RenderPool) -> Result<Preparation> {{
        self.preparing += 1;
        Ok(Preparation {{ generation: 1, id: pool.id() }})
    }}
    fn activate(&mut self, _id: u16, _gen: u64) -> Result {{
        assert!(self.preparing > 0, "activate without preparing");
        self.preparing -= 1;
        self.active += 1;
        Ok(())
    }}
    fn rollback(&mut self, _prep: Preparation) -> Result<bool> {{
        assert!(self.preparing > 0, "rollback without preparing");
        self.preparing -= 1;
        self.rollbacks += 1;
        Ok(false)
    }}
}}

struct RenderState {{
    entries: Vec<Option<RenderEntry>>,
    populated_mask: u64,
    pools: Pools,
    lend_counts: [usize; 64],
    return_counts: [usize; 64],
}}
impl RenderState {{
    fn new() -> Self {{
        let mut entries = Vec::with_capacity(64);
        for _ in 0..64 {{ entries.push(None); }}
        Self {{
            entries,
            populated_mask: 0,
            pools: Pools::new(),
            lend_counts: [0; 64],
            return_counts: [0; 64],
        }}
    }}
    fn install(&mut self, slot: u8, pair: Box<Pair>) {{
        self.entries[usize::from(slot)] = Some(RenderEntry {{
            pair: Some(pair),
            published: true,
            closed: false,
            constructing: false,
            preparing: None,
            growing: false,
            parked: None,
            pending_error: None,
            pending_timeout: false,
            missed_event: false,
        }});
        self.populated_mask |= 1u64 << slot;
    }}
    fn entry(&self, slot: u8) -> Result<&RenderEntry> {{
        self.entries.get(usize::from(slot)).and_then(Option::as_ref).ok_or(EIO)
    }}
    fn entry_mut(&mut self, slot: u8) -> Result<&mut RenderEntry> {{
        self.entries.get_mut(usize::from(slot)).and_then(Option::as_mut).ok_or(EIO)
    }}
    fn owner_parked_other_through(&self, _owner: u64, _slot: usize, _w: Option<u64>, _tw: Option<u64>) -> bool {{
        false
    }}
    fn take_pair(&mut self, slot: u8, _owner: u64, pkt: &Arc<Packet>) -> Result<Box<Pair>> {{
        let pair = {{
            let e = self.entry_mut(slot)?;
            if e.preparing.is_some() {{ return Err(EBUSY); }}
            e.preparing = Some(pkt.clone());
            e.pair.take().ok_or(EIO)?
        }};
        self.lend_counts[usize::from(slot)] += 1;
        Ok(pair)
    }}
    fn return_pair(&mut self, slot: u8, pair: &mut Option<Box<Pair>>) -> Result {{
        let e = self.entry_mut(slot)?;
        e.pair = pair.take();
        e.preparing = None;
        self.return_counts[usize::from(slot)] += 1;
        Ok(())
    }}
    fn take_missed_event(&mut self, slot: u8) -> bool {{
        self.entry_mut(slot).is_ok_and(|e| core::mem::take(&mut e.missed_event))
    }}
}}

struct ComputeQueueEntry {{ queue: Option<Box<ComputeQueue>> }}
struct ComputeQueue;
impl ComputeQueue {{
    fn owner(&self) -> Option<u64> {{ None }}
    fn dependency(&self, _o: u64, _s: &Status, _w: Option<u64>, _rs: u32) -> Result<Option<KickDependency>> {{
        Ok(None)
    }}
}}

struct Registry {{
    render: RenderState,
    compute: Vec<Option<ComputeQueueEntry>>,
    buffers: Buffers,
    admission: Arc<Admission>,
}}
impl Registry {{
    fn sibling_render_dependencies(&self, _slot: u8, _owner: u64, _pkt: &Arc<Packet>) -> Result<SiblingRenderDependencies> {{
        Ok(SiblingRenderDependencies::EMPTY)
    }}
    fn sibling_render_in_flight(&self, _slot: u8, _owner: u64) -> bool {{ false }}
    fn hold_render_slot(&mut self, _slot: usize) {{}}
    fn render_in_flight(&self) -> bool {{ true }}
    {adapt(missed_mask_fn)}
}}

struct InitData;
impl InitData {{
    fn stamp_addresses(&self, qid: u8) -> Result<u64> {{ Ok(u64::from(qid) * 8) }}
}}
fn recovery_state_of(_init: &InitData) -> Result<u32> {{ Ok(0) }}

struct Recovery {{ pending: bool, generation: u64 }}
impl Recovery {{
    fn pending(&self) -> bool {{ self.pending }}
    fn generation(&self) -> u64 {{ self.generation }}
}}

struct PrimaryState {{ shared: Arc<Shared> }}
struct Primary {{ state: PrimaryState }}

struct Firmware {{
    recovery: Recovery,
    queues: Registry,
    init: InitData,
    uat: Arc<Uat>,
    primary: Primary,
    observe_returned_calls: usize,
    observe_outcome: FastRenderOutcome,
}}
impl Firmware {{
    fn rollback_render_pool(&mut self, prep: Preparation) -> Result {{
        let _ = self.queues.render.pools.rollback(prep)?;
        Ok(())
    }}
    fn observe_returned_render(&mut self, slot: u8, batch: &mut DeferredBatch) -> Result<FastRenderOutcome> {{
        self.observe_returned_calls += 1;
        batch.events.push(u32::from(slot));
        Ok(self.observe_outcome)
    }}
    fn render_grow_ready(&self) -> bool {{ false }}
    {adapt(lend_batch_fn)}
    {adapt(return_batch_fn)}
}}

struct DeferredBatch {{
    events: Vec<u32>,
    finished_count: usize,
}}
impl DeferredBatch {{
    fn new() -> Self {{ Self {{ events: Vec::new(), finished_count: 0 }} }}
    fn push(&mut self, ev: u32) -> Result {{ self.events.push(ev); Ok(()) }}
    fn finish(&mut self) {{
        self.events.clear();
        self.finished_count += 1;
    }}
}}

struct GateLease {{
    current: Arc<AtomicBool>,
    live_leases: Arc<AtomicUsize>,
    order_log: Arc<Mutex<Vec<&'static str>>>,
}}
impl GateLease {{
    fn is_current(&self) -> bool {{ self.current.load(Ordering::Acquire) }}
}}
impl Drop for GateLease {{
    fn drop(&mut self) {{
        self.live_leases.fetch_sub(1, Ordering::AcqRel);
        self.order_log.lock().unwrap().push("drop_lease");
    }}
}}

struct Gate {{
    current: Arc<AtomicBool>,
    live_leases: Arc<AtomicUsize>,
    order_log: Arc<Mutex<Vec<&'static str>>>,
}}
impl Gate {{
    fn new(order_log: Arc<Mutex<Vec<&'static str>>>) -> Self {{
        Self {{
            current: Arc::new(AtomicBool::new(true)),
            live_leases: Arc::new(AtomicUsize::new(0)),
            order_log,
        }}
    }}
    fn try_enter(&self) -> Result<GateLease> {{
        self.live_leases.fetch_add(1, Ordering::AcqRel);
        Ok(GateLease {{
            current: self.current.clone(),
            live_leases: self.live_leases.clone(),
            order_log: self.order_log.clone(),
        }})
    }}
}}

struct DirectSubmission {{ started_ns: u64 }}
impl DirectSubmission {{ fn started_ns(&self) -> u64 {{ self.started_ns }} }}

struct RenderRoom {{ priority: u8 }}
struct M5RenderRoom {{ priority: u8 }}
enum DirectTarget {{
    Legacy(RenderRoom),
    M5(M5RenderRoom),
}}

struct RenderLockGuard<'a> {{
    _g: MutexGuard<'a, ()>,
    held: Arc<AtomicBool>,
}}
impl Drop for RenderLockGuard<'_> {{
    fn drop(&mut self) {{
        self.held.store(false, Ordering::Release);
    }}
}}

struct Port {{
    generation: AtomicU64,
    recovery_state: AtomicU32,
    render_mutex: Mutex<()>,
    render_lock_held: Arc<AtomicBool>,
    m5_outer: Mutex<Option<(u32, u64, u64)>>,
    notify_count: AtomicUsize,
    notify_msgs: Mutex<Vec<u64>>,
}}
impl Port {{
    fn new() -> Arc<Self> {{
        Arc::new(Self {{
            generation: AtomicU64::new(1),
            recovery_state: AtomicU32::new(0),
            render_mutex: Mutex::new(()),
            render_lock_held: Arc::new(AtomicBool::new(false)),
            m5_outer: Mutex::new(None),
            notify_count: AtomicUsize::new(0),
            notify_msgs: Mutex::new(Vec::new()),
        }})
    }}
    fn generation(&self) -> u64 {{ self.generation.load(Ordering::Acquire) }}
    fn recovery_state(&self) -> Result<u32> {{ Ok(self.recovery_state.load(Ordering::Acquire)) }}
    fn begin_direct_submission(&self) -> Option<DirectSubmission> {{ Some(DirectSubmission {{ started_ns: 1 }}) }}
    fn render_lock(&self) -> RenderLockGuard<'_> {{
        let g = self.render_mutex.lock().unwrap();
        self.render_lock_held.store(true, Ordering::Release);
        RenderLockGuard {{ _g: g, held: self.render_lock_held.clone() }}
    }}
    fn m5_outer_lock(&self) -> MutexGuard<'_, Option<(u32, u64, u64)>> {{
        self.m5_outer.lock().unwrap()
    }}
    fn observe_render_room(&self, _g: &RenderLockGuard<'_>, priority: u8) -> Result<Option<RenderRoom>> {{
        Ok(Some(RenderRoom {{ priority }}))
    }}
    fn observe_m5_render_locked(&self, _g: &MutexGuard<'_, Option<(u32, u64, u64)>>, priority: u8) -> Result<M5RenderRoom> {{
        Ok(M5RenderRoom {{ priority }})
    }}
    fn notify(&self, message: u64) -> Result {{
        self.notify_count.fetch_add(1, Ordering::SeqCst);
        self.notify_msgs.lock().unwrap().push(message);
        Ok(())
    }}
}}

struct Shared {{
    preparations: Gate,
    crashed: AtomicBool,
    render_collector: KMutex<DeferredBatch>,
    render_missed_events: AtomicU64,
    state: KMutex<Option<Box<Firmware>>>,
    port: Arc<Port>,
    queue_events_calls: AtomicUsize,
    queue_event_records_calls: AtomicUsize,
    queue_poll_calls: AtomicUsize,
    queue_idle_calls: AtomicUsize,
    queue_grow_calls: AtomicUsize,
    lost_device: AtomicBool,
    order_log: Arc<Mutex<Vec<&'static str>>>,
}}
impl Shared {{
    fn new(port: Arc<Port>, order_log: Arc<Mutex<Vec<&'static str>>>) -> Arc<Self> {{
        Arc::new(Self {{
            preparations: Gate::new(order_log.clone()),
            crashed: AtomicBool::new(false),
            render_collector: KMutex::new(DeferredBatch::new()),
            render_missed_events: AtomicU64::new(0),
            state: KMutex::new(None),
            port,
            queue_events_calls: AtomicUsize::new(0),
            queue_event_records_calls: AtomicUsize::new(0),
            queue_poll_calls: AtomicUsize::new(0),
            queue_idle_calls: AtomicUsize::new(0),
            queue_grow_calls: AtomicUsize::new(0),
            lost_device: AtomicBool::new(false),
            order_log,
        }})
    }}
    fn port<'a>(&'a self, _lease: &'a GateLease) -> Option<&'a Port> {{ Some(&self.port) }}
    fn drm(&self) -> Result<DrmDev> {{ Ok(DrmDev) }}
    fn note_submitter(&self) {{}}
    fn note_gpu_activity_at(&self, _ns: u64) {{}}
    fn note_changed(&self) {{ self.order_log.lock().unwrap().push("note_changed"); }}
    fn queue_events(&self) {{
        self.queue_events_calls.fetch_add(1, Ordering::Relaxed);
        self.order_log.lock().unwrap().push("queue_events");
    }}
    fn queue_event_records(&self) {{ self.queue_event_records_calls.fetch_add(1, Ordering::Relaxed); }}
    fn queue_poll(&self) {{ self.queue_poll_calls.fetch_add(1, Ordering::Relaxed); }}
    fn queue_idle(&self, _ms: u32) {{ self.queue_idle_calls.fetch_add(1, Ordering::Relaxed); }}
    fn queue_grow(&self) {{ self.queue_grow_calls.fetch_add(1, Ordering::Relaxed); }}
    fn lose_device_quietly(&self) {{ self.lost_device.store(true, Ordering::Release); }}
    fn inject_missed_slot(&self, slot: u8) {{
        let mut st = self.state.lock();
        let fw = st.as_deref_mut().unwrap();
        let entry = fw.queues.render.entry_mut(slot).unwrap();
        entry.missed_event = true;
        let mask = fw.queues.render_missed_event_mask();
        self.note_render_missed_events(mask);
    }}
    {adapt(note_missed_fn)}
    {adapt(clear_missed_fn)}
    {adapt(check_missed_fn)}
}}

#[derive(Clone, Copy)]
struct DoorbellAction {{
    can_defer: bool,
    deferred: Option<u64>,
}}
impl DoorbellAction {{
    fn new(can_defer: bool) -> Self {{ Self {{ can_defer, deferred: None }} }}
    fn defer(&mut self, msg: u64) -> bool {{
        if self.can_defer {{
            self.deferred = Some(msg);
            true
        }} else {{
            false
        }}
    }}
}}

#[derive(Default)]
struct InlineDoorbell {{
    pending: Option<(Engine, u64, u64, GateLease)>,
}}
impl InlineDoorbell {{
    fn matches(&self, engine: Engine, msg: u64, gen: u64) -> bool {{
        self.pending.as_ref().is_some_and(|(e, m, g, _)| *e == engine && *m == msg && *g == gen)
    }}
    fn is_pending_for(&self, engine: Engine) -> bool {{
        self.pending.as_ref().is_some_and(|(e, _, _, _)| *e == engine)
    }}
}}

struct PublicationBatch<'a> {{
    events: DeferredBatch,
    doorbells: Option<&'a mut InlineDoorbell>,
    defer_doorbell: bool,
    direct_handled: bool,
}}
impl<'a> PublicationBatch<'a> {{
    fn new() -> Self {{
        Self {{
            events: DeferredBatch::new(),
            doorbells: None,
            defer_doorbell: false,
            direct_handled: false,
        }}
    }}
    fn set_doorbell(&mut self, doorbells: &'a mut InlineDoorbell, defer: bool) {{
        self.doorbells = Some(doorbells);
        self.defer_doorbell = defer;
    }}
    fn doorbells_mut(&mut self) -> Option<&mut InlineDoorbell> {{
        self.doorbells.as_deref_mut()
    }}
    fn has_pending_doorbell_for(&self, engine: Engine) -> bool {{
        self.doorbells.as_ref().is_some_and(|d| d.is_pending_for(engine))
    }}
    fn split_direct(&mut self) -> (&mut DeferredBatch, Option<&mut InlineDoorbell>) {{
        (&mut self.events, self.doorbells.as_deref_mut())
    }}
    fn mark_direct_handled(&mut self) {{ self.direct_handled = true; }}
    fn direct_handled(&self) -> bool {{ self.direct_handled }}
    fn finish_batch(&mut self) {{ self.events.finish(); }}
}}

struct DirectHost<'a> {{
    backend: &'a RealBackend,
    port: &'a Port,
    render: Option<RenderLockGuard<'a>>,
    m5_outer: Option<MutexGuard<'a, Option<(u32, u64, u64)>>>,
    target: DirectTarget,
    generation: u64,
    activation: Option<(u16, u64)>,
    doorbell: DoorbellAction,
    doorbells: Option<&'a mut InlineDoorbell>,
}}
impl DirectHost<'_> {{
    fn notify_render(&mut self, priority: u8) -> Result {{
        self.m5_outer = None;
        self.render = None;
        let message = 0x100u64 | u64::from(priority);
        if self.doorbell.defer(message) {{
            return Ok(());
        }}
        let ring = || self.port.notify(message);
        if let Some(doorbells) = self.doorbells.as_deref_mut() {{
            return self.backend.ring_inline_doorbell(
                doorbells,
                Engine::Render,
                message,
                self.generation,
                ring,
            );
        }}
        ring()
    }}
}}

{adapt(batch_item_struct)}
{adapt(batch_item_impl)}
{adapt(batch_loan_struct)}
{adapt(batch_outcome_struct)}

{adapt(guard_trait)}
{adapt(guard_struct)}
{adapt(guard_impl)}
{adapt(guard_drop)}

trait Backend: InlineDoorbellBackend {{
    fn try_publish_queued(
        &self,
        packet: &Arc<Packet>,
        doorbells: &mut Self::InlineDoorbell,
        defer_doorbell: bool,
    ) -> Option<Result>;
    fn try_publish_queued_batch(
        &self,
        packets: &[&Arc<Packet>],
        doorbells: &mut Self::InlineDoorbell,
        drain_started: bool,
        has_more_after_batch: bool,
    ) -> Option<QueuedBatchOutcome> {{
        None
    }}
    fn prepare(&self, packet: &Arc<Packet>) -> Option<Fence>;
    fn publish(&self, packet: Arc<Packet>) -> Result<Fence>;
    fn count_backlog(&self, packet: &Packet);
}}

struct RealBackend {{
    owner: u64,
    shared: Arc<Shared>,
    admission: Arc<Admission>,
    backlog: AtomicU32,
    direct_slot: AtomicU32,
    single_publish_calls: AtomicUsize,
    batch_calls: AtomicUsize,
    batch_outcomes: Mutex<Vec<usize>>,
    stop_after_first_batch: AtomicBool,
}}
impl RealBackend {{
    fn new(owner: u64, shared: Arc<Shared>, admission: Arc<Admission>) -> Arc<Self> {{
        Arc::new(Self {{
            owner,
            shared,
            admission,
            backlog: AtomicU32::new(0),
            direct_slot: AtomicU32::new(0),
            single_publish_calls: AtomicUsize::new(0),
            batch_calls: AtomicUsize::new(0),
            batch_outcomes: Mutex::new(Vec::new()),
            stop_after_first_batch: AtomicBool::new(false),
        }})
    }}
    fn traversal_inline(&self, _pkt: &Packet) -> bool {{ true }}
    fn admission_open(&self) -> Result {{ Ok(()) }}
    fn render_pairs(&self, _pkt: &Packet) -> u8 {{ 2 }}
    fn publication_batch(&self) -> PublicationBatch<'_> {{ PublicationBatch::new() }}
    fn release_outer(&self, _engine: Engine) {{}}
    fn release_backlog(&self, pkt: &Packet) {{
        if pkt.take_backlog() {{
            self.backlog.fetch_sub(1, Ordering::AcqRel);
        }}
    }}
    fn finish_publication_inline(
        &self,
        pkt: &Arc<Packet>,
        result: Result,
        deferred: &mut PublicationBatch<'_>,
    ) -> Result {{
        if let Err(err) = result {{
            deferred.finish_batch();
            if !pkt.is_published() {{
                pkt.completion.fail_unpublished(err);
            }}
            Err(err)
        }} else {{
            Ok(())
        }}
    }}
    fn record_deferred_doorbell(
        &self,
        doorbells: &mut InlineDoorbell,
        engine: Engine,
        message: u64,
        generation: u64,
        lease: GateLease,
    ) -> Result {{
        if let Some((_, prev_msg, prev_gen, prev_lease)) = doorbells.pending.take() {{
            if prev_msg != message || prev_gen != generation {{
                self.notify_deferred(prev_msg, prev_gen, prev_lease)?;
            }}
        }}
        doorbells.pending = Some((engine, message, generation, lease));
        Ok(())
    }}
    fn notify_deferred(&self, message: u64, generation: u64, lease: GateLease) -> Result {{
        let port = self.shared.port(&lease).unwrap();
        if !self.shared.crashed.load(Ordering::Acquire)
            && port.generation() == generation
            && port.recovery_state().ok() == Some(0)
        {{
            return port.notify(message);
        }}
        Ok(())
    }}
    fn ring_inline_doorbell(
        &self,
        doorbells: &mut InlineDoorbell,
        engine: Engine,
        message: u64,
        generation: u64,
        ring_new: impl FnOnce() -> Result,
    ) -> Result {{
        if let Some((_, prev_msg, prev_gen, prev_lease)) = doorbells.pending.take() {{
            if prev_msg != message || prev_gen != generation {{
                self.notify_deferred(prev_msg, prev_gen, prev_lease)?;
            }} else {{
                drop(prev_lease);
            }}
        }}
        ring_new()
    }}
    fn flush_inline_doorbell_inner(&self, doorbells: &mut InlineDoorbell) -> Result {{
        if let Some((_, msg, gen, lease)) = doorbells.pending.take() {{
            return self.notify_deferred(msg, gen, lease);
        }}
        Ok(())
    }}
    fn flush_inline_doorbell_now(&self, doorbells: &mut InlineDoorbell) {{
        let _ = self.flush_inline_doorbell_inner(doorbells);
    }}

    {adapt(render_batch_fn)}
    {adapt(try_batch_fn)}
}}

impl InlineDoorbellBackend for RealBackend {{
    type InlineDoorbell = InlineDoorbell;
    fn begin_inline_doorbells(&self) -> Self::InlineDoorbell {{ InlineDoorbell::default() }}
    fn flush_inline_doorbell(&self, doorbells: &mut Self::InlineDoorbell) -> Result {{
        self.flush_inline_doorbell_inner(doorbells)
    }}
}}

impl Backend for RealBackend {{
    fn try_publish_queued(
        &self,
        packet: &Arc<Packet>,
        doorbells: &mut Self::InlineDoorbell,
        defer_doorbell: bool,
    ) -> Option<Result> {{
        self.single_publish_calls.fetch_add(1, Ordering::Relaxed);
        let lease = self.admission.try_acquire_render(self.owner, 2, Request::of(packet)).ok().flatten()?;
        let slot = lease.slot();
        if !packet.begin_publication() {{
            return Some(Err(ECANCELED));
        }}
        packet.completion.attach_render_lease(lease).ok()?;
        let mut deferred = self.publication_batch();
        deferred.set_doorbell(doorbells, defer_doorbell);
        let packets = [packet];
        let outcome = self.render_direct_batch(&packets, slot, &mut deferred, defer_doorbell, defer_doorbell)?;
        self.release_backlog(packet);
        let res = self.finish_publication_inline(packet, outcome.results[0], &mut deferred);
        Some(res)
    }}

    fn try_publish_queued_batch(
        &self,
        packets: &[&Arc<Packet>],
        doorbells: &mut Self::InlineDoorbell,
        drain_started: bool,
        has_more_after_batch: bool,
    ) -> Option<QueuedBatchOutcome> {{
        self.batch_calls.fetch_add(1, Ordering::Relaxed);
        let out = self.try_render_queued_batch(packets, doorbells, drain_started, has_more_after_batch);
        if let Some(ref o) = out {{
            self.batch_outcomes.lock().unwrap().push(o.count);
        }}
        out
    }}

    fn prepare(&self, _packet: &Arc<Packet>) -> Option<Fence> {{ None }}
    fn publish(&self, packet: Arc<Packet>) -> Result<Fence> {{
        self.release_backlog(&packet);
        packet.published.store(true, Ordering::Release);
        Ok(packet.completion.scheduler_fence())
    }}
    fn count_backlog(&self, packet: &Packet) {{
        packet.count_backlog();
        self.backlog.fetch_add(1, Ordering::AcqRel);
    }}
}}

struct RtEntry {{
    packet: Arc<Packet>,
    dependencies: KVVec<Fence>,
    dep_index: usize,
    scheduled: Fence,
    allowance_ms: u32,
}}
struct Timeout<B> {{ _m: core::marker::PhantomData<B> }}
struct ActiveJob<B> {{
    fence: Fence,
    timeout: Timeout<B>,
    deadline_ns: u64,
}}
type ReapedJobs<B> = KVVec<ActiveJob<B>>;

{adapt(drain_next_enum)}

struct RtQueue<B: Backend> {{
    entries: KVVec<Option<RtEntry>>,
    head: usize,
    active: KVVec<Option<ActiveJob<B>>>,
    active_head: usize,
    active_live: usize,
    wdog_slot: Option<usize>,
    wdog_fence: Option<Fence>,
    credits: usize,
}}
impl<B: Backend> RtQueue<B> {{
    fn new(credits: usize) -> Self {{
        Self {{
            entries: KVVec::new(),
            head: 0,
            active: KVVec::new(),
            active_head: 0,
            active_live: 0,
            wdog_slot: None,
            wdog_fence: None,
            credits,
        }}
    }}
    {adapt(reap_fn)}
    {adapt(oldest_fn)}
    {adapt(peek_fn)}
}}

struct MockSub;
unsafe fn asahi_g17_rt_sub_arm_cb(_sub: *mut core::ffi::c_void, _f: *mut core::ffi::c_void) -> bool {{ false }}
unsafe fn asahi_g17_rt_sub_arm_wdog(_sub: *mut core::ffi::c_void, _ms: u32, _r: bool) {{}}
unsafe fn asahi_g17_rt_sub_cancel_wdog(_sub: *mut core::ffi::c_void) {{}}

struct RtInner<B: Backend> {{
    backend: Arc<B>,
    queue: KMutex<RtQueue<B>>,
    sub: AtomicPtr<core::ffi::c_void>,
}}
impl<B: Backend> RtInner<B> {{
    fn new(backend: Arc<B>, credits: usize, sub: *mut MockSub) -> Self {{
        Self {{
            backend,
            queue: KMutex::new(RtQueue::new(credits)),
            sub: AtomicPtr::new(sub.cast()),
        }}
    }}
    fn make_timeout(&self, _packet: &Arc<Packet>, _allowance_ms: u32) -> Timeout<B> {{
        Timeout {{ _m: core::marker::PhantomData }}
    }}
    fn update_wdog(&self, _sub: *mut core::ffi::c_void, _live: usize, _changed: bool) {{}}
    {adapt(pop_fn)}
    {adapt(drain_fn)}
}}

struct Harness {{
    shared: Arc<Shared>,
    port: Arc<Port>,
    admission: Arc<Admission>,
    backend: Arc<RealBackend>,
    ctx: Arc<Context>,
    slot1_published: Arc<Mutex<Vec<u32>>>,
    slot2_published: Arc<Mutex<Vec<u32>>>,
    slot1_discarded: Arc<Mutex<Vec<u32>>>,
    slot1_fail_discard: Arc<AtomicBool>,
    global_published: Arc<Mutex<Vec<(u8, u32)>>>,
    prepare_while_locked: Arc<AtomicUsize>,
    order_log: Arc<Mutex<Vec<&'static str>>>,
    sub: Box<MockSub>,
    rt: RtInner<RealBackend>,
}}

impl Harness {{
    fn new(room1: usize, room2: usize) -> Self {{
        let order_log = Arc::new(Mutex::new(Vec::new()));
        let port = Port::new();
        let shared = Shared::new(port.clone(), order_log.clone());
        let admission = Admission::new();
        let ctx = Context::new(7, 2);
        let slot1_published = Arc::new(Mutex::new(Vec::new()));
        let slot2_published = Arc::new(Mutex::new(Vec::new()));
        let slot1_discarded = Arc::new(Mutex::new(Vec::new()));
        let slot1_fail_discard = Arc::new(AtomicBool::new(false));
        let global_published = Arc::new(Mutex::new(Vec::new()));
        let prepare_while_locked = Arc::new(AtomicUsize::new(0));

        let mut render = RenderState::new();
        let pool1 = Arc::new(RenderPool {{ id: 129, vacant: false }});
        let pool2 = Arc::new(RenderPool {{ id: 129, vacant: false }});
        render.install(1, Box::new(Pair {{
            slot: 1,
            owner: 42,
            context: ctx.clone(),
            pool: pool1,
            buffer_id: 1,
            room_limit: room1,
            published_ids: slot1_published.clone(),
            active_packets: Vec::new(),
            prepared: None,
            discarded_ids: slot1_discarded.clone(),
            graph_started: true,
            render_lock_held: port.render_lock_held.clone(),
            prepare_while_locked: prepare_while_locked.clone(),
            shared: shared.clone(),
            port: port.clone(),
            global_published: global_published.clone(),
            fail_discard: slot1_fail_discard.clone(),
        }}));
        render.install(2, Box::new(Pair {{
            slot: 2,
            owner: 42,
            context: ctx.clone(),
            pool: pool2,
            buffer_id: 2,
            room_limit: room2,
            published_ids: slot2_published.clone(),
            active_packets: Vec::new(),
            prepared: None,
            discarded_ids: Arc::new(Mutex::new(Vec::new())),
            graph_started: true,
            render_lock_held: port.render_lock_held.clone(),
            prepare_while_locked: prepare_while_locked.clone(),
            shared: shared.clone(),
            port: port.clone(),
            global_published: global_published.clone(),
            fail_discard: Arc::new(AtomicBool::new(false)),
        }}));
        *shared.state.lock() = Some(Box::new(Firmware {{
            recovery: Recovery {{ pending: false, generation: 1 }},
            queues: Registry {{
                render,
                compute: Vec::new(),
                buffers: Buffers::new(),
                admission: admission.clone(),
            }},
            init: InitData,
            uat: Arc::new(Uat),
            primary: Primary {{ state: PrimaryState {{ shared: shared.clone() }} }},
            observe_returned_calls: 0,
            observe_outcome: FastRenderOutcome::Done,
        }}));
        let backend = RealBackend::new(42, shared.clone(), admission.clone());
        let mut sub = Box::new(MockSub);
        let rt = RtInner::new(backend.clone(), 32, sub.as_mut());
        Self {{
            shared,
            port,
            admission,
            backend,
            ctx,
            slot1_published,
            slot2_published,
            slot1_discarded,
            slot1_fail_discard,
            global_published,
            prepare_while_locked,
            order_log,
            sub,
            rt,
        }}
    }}

    fn enqueue(&self, pkt: Arc<Packet>) -> Fence {{
        let sched = Fence::new(2000 + pkt.id, false);
        self.backend.count_backlog(&pkt);
        let mut q = self.rt.queue.lock();
        let _ = q.entries.push(Some(RtEntry {{
            packet: pkt,
            dependencies: KVVec::new(),
            dep_index: 0,
            scheduled: sched.clone(),
            allowance_ms: TIMEOUT_MS,
        }}), 0);
        sched
    }}
}}

fn test_structural_wiring() {{
    assert!({str(events_mirror_ok).lower()}, "events.rs must mirror missed render events into Shared::render_missed_events");
    assert!({str(observe_mirror_ok).lower()}, "observe.rs must mirror missed render events into Shared::render_missed_events");
    assert!({str(fast_observe_clear_ok).lower()}, "fast_observe_renders must clear Shared::render_missed_events bit");
    assert!({str(cold_boot_clear_ok).lower()}, "sleep.rs must clear all Shared::render_missed_events bits after retire_for_cold_boot");
    assert!({str(return_single_clear_ok).lower()}, "return_render must clear Shared::render_missed_events bit");
    assert!({str(backend_wire_ok).lower()}, "backend.rs must route Engine::Render batches to try_render_queued_batch");
    assert!({str(render_lock_scope_ok).lower()}, "render_direct_batch must acquire port.render_lock() after pair.prepare() and drop host between packets");
}}

fn test_four_packet_same_slot_batch() {{
    let h = Harness::new(32, 32);
    let mut fences = Vec::new();
    for id in 0..4u32 {{
        fences.push(h.enqueue(Packet::new(id, h.ctx.clone(), 1)));
    }}
    assert!(!h.rt.drain(false));

    // Exact FIFO order on slot 1.
    assert_eq!(*h.slot1_published.lock().unwrap(), vec![0, 1, 2, 3]);
    assert!(fences.iter().all(Fence::is_signaled));
    assert_eq!(h.backend.backlog.load(Ordering::Acquire), 0);
    // Exactly ONE lend and ONE return for all 4 packets!
    let st = h.shared.state.lock();
    let fw = st.as_deref().unwrap();
    assert_eq!(fw.queues.render.lend_counts[1], 1, "4-packet same-slot batch must lend once");
    assert_eq!(fw.queues.render.return_counts[1], 1, "4-packet same-slot batch must return once");
    assert_eq!(fw.queues.render.pools.preparing, 0);
    assert_eq!(fw.queues.render.pools.active, 4);
    assert_eq!(fw.queues.render.pools.rollbacks, 0);
    assert_eq!(fw.queues.buffers.refs[1], 4);
    assert_eq!(h.admission.refs(1), 4);
    // port.render_lock() was NEVER held across pair.prepare().
    assert_eq!(h.prepare_while_locked.load(Ordering::Acquire), 0);
    // First packet rang immediately, middle 2 deferred, last rang -> 2 doorbells!
    assert_eq!(h.port.notify_count.load(Ordering::SeqCst), 2);
}}

fn test_nine_packet_postfx_tail() {{
    let h = Harness::new(32, 32);
    let mut fences = Vec::new();
    for id in 0..9u32 {{
        fences.push(h.enqueue(Packet::new(id, h.ctx.clone(), 1)));
    }}
    assert!(!h.rt.drain(false));

    assert_eq!(*h.slot1_published.lock().unwrap(), vec![0, 1, 2, 3, 4, 5, 6, 7, 8]);
    assert!(fences.iter().all(Fence::is_signaled));
    assert_eq!(h.backend.backlog.load(Ordering::Acquire), 0);
    // 9 tail renders = [4, 4, 1] -> 3 total lends (3x fewer than 9!) and 2 doorbells!
    let st = h.shared.state.lock();
    let fw = st.as_deref().unwrap();
    assert_eq!(fw.queues.render.lend_counts[1], 3, "9 renders must batch into [4, 4, 1] = 3 lends");
    assert_eq!(fw.queues.render.return_counts[1], 3);
    assert_eq!(h.port.notify_count.load(Ordering::SeqCst), 2, "9 renders must coalesce into 2 doorbells");
}}

fn test_mid_batch_missed_event_early_yield_and_rollback() {{
    let h = Harness::new(32, 32);
    let mut pkts = Vec::new();
    for id in 0..4u32 {{
        let p = Packet::new(id, h.ctx.clone(), 1);
        if id == 1 {{
            // Simulate rt_ev noting a completion on slot 1 during packet 1.
            p.trigger_missed_after_publish.store(true, Ordering::Release);
        }}
        pkts.push(p);
    }}
    let mut fences = Vec::new();
    for p in &pkts {{
        fences.push(h.enqueue(p.clone()));
    }}

    // First, test try_render_queued_batch directly on all 4 packets to inspect exact
    // mid-batch state BEFORE packets 2..3 are drained on the next turn!
    let mut doorbells = h.backend.begin_inline_doorbells();
    let refs: [&Arc<Packet>; 4] = [&pkts[0], &pkts[1], &pkts[2], &pkts[3]];
    let outcome = h
        .backend
        .try_render_queued_batch(&refs, &mut doorbells, false, false)
        .expect("batch must run");

    // Must yield IMMEDIATELY before packet 2!
    assert_eq!(outcome.count, 2, "must break before packet 2 when missed_events bit is set");
    assert!(outcome.results[0].is_ok() && outcome.results[1].is_ok());
    assert_eq!(*h.slot1_published.lock().unwrap(), vec![0, 1]);
    assert!(pkts[0].is_published() && pkts[1].is_published());
    assert!(!pkts[2].is_published() && !pkts[3].is_published());
    // Packet 1's deferred doorbell MUST have been flushed on early yield!
    assert_eq!(h.port.notify_count.load(Ordering::SeqCst), 2, "early yield must flush deferred doorbell");
    assert!(!doorbells.is_pending_for(Engine::Render));

    // Unused packets 2..3 MUST have been rolled back cleanly!
    assert!(!pkts[2].completion.has_lease(), "unused packet 2 must detach RenderLease");
    assert!(!pkts[3].completion.has_lease(), "unused packet 3 must detach RenderLease");
    assert!(!pkts[2].in_publication.load(Ordering::Acquire), "unused packet 2 must abandon_publication");
    assert!(!pkts[3].in_publication.load(Ordering::Acquire), "unused packet 3 must abandon_publication");
    assert_eq!(h.admission.refs(1), 2, "only published packets 0..1 may keep admission refs");
    assert_eq!(h.backend.backlog.load(Ordering::Acquire), 2, "unused packets 2..3 must keep backlog");
    // Atomic mirror bit MUST be cleared on return, and observe_returned_render MUST have run!
    assert!(!h.shared.render_missed_event(1), "return_render_batch must clear atomic missed bit");
    {{
        let st = h.shared.state.lock();
        let fw = st.as_deref().unwrap();
        assert_eq!(fw.queues.render.lend_counts[1], 1);
        assert_eq!(fw.queues.render.return_counts[1], 1);
        assert_eq!(fw.observe_returned_calls, 1, "missed completion must trigger observe_returned_render");
        assert_eq!(fw.queues.render.pools.preparing, 0, "no leaked pool preparations");
        assert_eq!(fw.queues.render.pools.active, 2);
        assert_eq!(fw.queues.render.pools.rollbacks, 2, "unused packets 2..3 must roll back pool preps");
        assert_eq!(fw.queues.buffers.refs[1], 2, "unused packets 2..3 must release buffer refs");
        assert_eq!(fw.queues.buffers.releases, 2);
    }}

    // Now simulate the next turn draining packets 2..3 cleanly with zero loss!
    let refs2: [&Arc<Packet>; 2] = [&pkts[2], &pkts[3]];
    let outcome2 = h
        .backend
        .try_render_queued_batch(&refs2, &mut doorbells, true, false)
        .expect("second batch must run");
    assert_eq!(outcome2.count, 2);
    assert_eq!(*h.slot1_published.lock().unwrap(), vec![0, 1, 2, 3]);
    assert_eq!(h.backend.backlog.load(Ordering::Acquire), 0);
    let st = h.shared.state.lock();
    let fw = st.as_deref().unwrap();
    assert_eq!(fw.queues.render.pools.preparing, 0);
    assert_eq!(fw.queues.render.pools.active, 4);
    assert_eq!(fw.queues.buffers.refs[1], 4);
}}

fn test_sibling_slot_split() {{
    let h = Harness::new(32, 32);
    // Packets 0, 1 -> slot 1; packets 2, 3 -> sibling slot 2!
    let mut fences = Vec::new();
    for (id, slot) in [(0u32, 1u8), (1, 1), (2, 2), (3, 2)] {{
        fences.push(h.enqueue(Packet::new(id, h.ctx.clone(), slot)));
    }}
    assert!(!h.rt.drain(false));

    assert_eq!(*h.slot1_published.lock().unwrap(), vec![0, 1], "slot 1 must only publish [0, 1]");
    assert_eq!(*h.slot2_published.lock().unwrap(), vec![2, 3], "slot 2 must only publish [2, 3]");
    assert_eq!(
        *h.global_published.lock().unwrap(),
        vec![(1, 0), (1, 1), (2, 2), (2, 3)],
        "strict FIFO order across sibling split"
    );
    assert!(fences.iter().all(Fence::is_signaled));
    assert_eq!(h.admission.refs(1), 2);
    assert_eq!(h.admission.refs(2), 2);
    let st = h.shared.state.lock();
    let fw = st.as_deref().unwrap();
    assert_eq!(fw.queues.render.lend_counts[1], 1);
    assert_eq!(fw.queues.render.lend_counts[2], 1);
    assert_eq!(fw.queues.render.pools.preparing, 0);
    assert_eq!(fw.queues.render.pools.active, 4);
    assert_eq!(fw.queues.buffers.refs[1], 2);
    assert_eq!(fw.queues.buffers.refs[2], 2);
}}

fn test_mid_batch_error_and_recovery_rollback() {{
    // Case A: Hard error on packet 1 before publish -> packet 0 stays published,
    // packet 1 discarded + rolled back + errored, packets 2..3 rolled back unused.
    {{
        let h = Harness::new(32, 32);
        let pkts: Vec<_> = (0..4u32).map(|id| Packet::new(id, h.ctx.clone(), 1)).collect();
        *pkts[1].fail_publish.lock().unwrap() = Some(EIO);
        for p in &pkts {{
            h.backend.count_backlog(p);
        }}
        let mut doorbells = h.backend.begin_inline_doorbells();
        let refs: [&Arc<Packet>; 4] = [&pkts[0], &pkts[1], &pkts[2], &pkts[3]];
        let outcome = h
            .backend
            .try_render_queued_batch(&refs, &mut doorbells, false, false)
            .expect("batch must run");

        assert_eq!(outcome.count, 2, "handled = packet 0 (ok) + packet 1 (err)");
        assert!(outcome.results[0].is_ok());
        assert_eq!(outcome.results[1], Err(EIO));
        assert!(pkts[0].is_published());
        assert!(!pkts[1].is_published());
        assert!(!pkts[2].is_published() && !pkts[3].is_published());
        assert_eq!(*h.slot1_discarded.lock().unwrap(), vec![1], "failed prepared packet 1 must be discarded");
        assert!(!pkts[2].completion.has_lease() && !pkts[3].completion.has_lease());
        assert!(!pkts[2].in_publication.load(Ordering::Acquire));
        assert!(!pkts[3].in_publication.load(Ordering::Acquire));
        assert_eq!(h.admission.refs(1), 1, "only published packet 0 keeps its admission lease");
        assert_eq!(h.backend.backlog.load(Ordering::Acquire), 2, "packets 2..3 remain queued");
        let st = h.shared.state.lock();
        let fw = st.as_deref().unwrap();
        assert_eq!(fw.queues.render.pools.preparing, 0);
        assert_eq!(fw.queues.render.pools.active, 1);
        assert_eq!(fw.queues.render.pools.rollbacks, 3, "packets 1..3 must all roll back pools");
        assert_eq!(fw.queues.buffers.refs[1], 1);
        assert_eq!(fw.queues.buffers.releases, 3, "packets 1..3 must all release buffers");
    }}

    // Case B: Recovery opens during packet 1 -> packets 0..1 stay published,
    // packets 2..3 cleanly rolled back, pair returned BEFORE lease drops and queue_events().
    {{
        let h = Harness::new(32, 32);
        let pkts: Vec<_> = (0..4u32).map(|id| Packet::new(id, h.ctx.clone(), 1)).collect();
        pkts[1].trigger_recovery_after_publish.store(true, Ordering::Release);
        for p in &pkts {{
            h.backend.count_backlog(p);
        }}
        let mut doorbells = h.backend.begin_inline_doorbells();
        let refs: [&Arc<Packet>; 4] = [&pkts[0], &pkts[1], &pkts[2], &pkts[3]];
        let outcome = h
            .backend
            .try_render_queued_batch(&refs, &mut doorbells, false, false)
            .expect("batch must run");

        assert_eq!(outcome.count, 2);
        assert!(outcome.results[0].is_ok() && outcome.results[1].is_ok());
        assert!(pkts[0].is_published() && pkts[1].is_published());
        assert!(!pkts[2].is_published() && !pkts[3].is_published());
        assert!(!pkts[2].completion.has_lease() && !pkts[3].completion.has_lease());
        assert_eq!(h.shared.queue_events_calls.load(Ordering::Relaxed), 1);
        assert_eq!(h.shared.preparations.live_leases.load(Ordering::Acquire), 0);
        // Verify return (note_changed) -> drop_lease -> queue_events ordering!
        let log = h.order_log.lock().unwrap();
        let nc = log.iter().position(|&s| s == "note_changed").unwrap();
        let dl = log.iter().rposition(|&s| s == "drop_lease").unwrap();
        let qe = log.iter().position(|&s| s == "queue_events").unwrap();
        assert!(nc < dl && dl < qe, "must return pair before dropping lease and queueing events: {{:?}}", *log);
        let st = h.shared.state.lock();
        let fw = st.as_deref().unwrap();
        assert_eq!(fw.queues.render.pools.preparing, 0);
        assert_eq!(fw.queues.render.pools.active, 2);
        assert_eq!(fw.queues.render.pools.rollbacks, 2);
        assert_eq!(fw.queues.buffers.refs[1], 2);
    }}
}}

fn test_sources_room_and_growth_caps() {{
    // Case A: Packet 2 has external sources() -> batch stops at [0, 1].
    {{
        let h = Harness::new(32, 32);
        let mut pkts = Vec::new();
        for id in 0..4u32 {{
            let mut p = Packet {{
                id,
                context: h.ctx.clone(),
                completion: Completion {{
                    hw_fence: Fence::new(1000 + id, false),
                    status: Status(AtomicU32::new(0)),
                    work_state: WorkState {{ busy: AtomicBool::new(false) }},
                    has_sources: id == 2,
                    lease: Mutex::new(None),
                    failed_unpublished: Mutex::new(None),
                }},
                order: Order {{
                    sequence: u64::from(id) + 1,
                    wait_through: [None, None],
                    tiling_wait_through: [None, None],
                }},
                footprint: Some(1),
                published: AtomicBool::new(false),
                in_publication: AtomicBool::new(false),
                backlog_counted: AtomicBool::new(false),
                cancelled: AtomicBool::new(false),
                needs_growth: AtomicBool::new(false),
                fail_publish: Mutex::new(None),
                trigger_missed_after_publish: AtomicBool::new(false),
                trigger_recovery_after_publish: AtomicBool::new(false),
                admitted_slot_override: 1,
            }};
            let pkt = Arc::new(p);
            h.backend.count_backlog(&pkt);
            pkts.push(pkt);
        }}
        let mut doorbells = h.backend.begin_inline_doorbells();
        let refs: [&Arc<Packet>; 4] = [&pkts[0], &pkts[1], &pkts[2], &pkts[3]];
        let outcome = h
            .backend
            .try_render_queued_batch(&refs, &mut doorbells, false, false)
            .expect("batch must run for [0, 1]");
        assert_eq!(outcome.count, 2, "must stop extending when sources() is present on packet 2");
        assert_eq!(
            h.admission.acquire_calls.load(Ordering::Acquire),
            2,
            "must not acquire admission lease for packet with sources()"
        );
        assert!(!pkts[2].is_published() && !pkts[3].is_published());
        assert!(!pkts[2].completion.has_lease());
    }}

    // Case B: Pair room_count() == 2 -> batch stops at [0, 1].
    {{
        let h = Harness::new(2, 32);
        let pkts: Vec<_> = (0..4u32).map(|id| Packet::new(id, h.ctx.clone(), 1)).collect();
        for p in &pkts {{ h.backend.count_backlog(p); }}
        let mut doorbells = h.backend.begin_inline_doorbells();
        let refs: [&Arc<Packet>; 4] = [&pkts[0], &pkts[1], &pkts[2], &pkts[3]];
        let outcome = h
            .backend
            .try_render_queued_batch(&refs, &mut doorbells, false, false)
            .expect("batch must run for available room");
        assert_eq!(outcome.count, 2, "must cap batch at pair.room_count()");
        assert!(!pkts[2].completion.has_lease() && !pkts[3].completion.has_lease());
        let st = h.shared.state.lock();
        let fw = st.as_deref().unwrap();
        assert_eq!(fw.queues.render.pools.preparing, 0);
        assert_eq!(fw.queues.render.pools.active, 2);
        assert_eq!(fw.queues.buffers.refs[1], 2);
    }}

    // Case C: Packet 2 needs host growth -> batch stops at [0, 1].
    {{
        let h = Harness::new(32, 32);
        let pkts: Vec<_> = (0..4u32).map(|id| Packet::new(id, h.ctx.clone(), 1)).collect();
        pkts[2].needs_growth.store(true, Ordering::Release);
        for p in &pkts {{ h.backend.count_backlog(p); }}
        let mut doorbells = h.backend.begin_inline_doorbells();
        let refs: [&Arc<Packet>; 4] = [&pkts[0], &pkts[1], &pkts[2], &pkts[3]];
        let outcome = h
            .backend
            .try_render_queued_batch(&refs, &mut doorbells, false, false)
            .expect("batch must run for [0, 1]");
        assert_eq!(outcome.count, 2, "must stop extending when packet 2 needs host growth");
        assert!(!pkts[2].is_published() && !pkts[2].completion.has_lease());
    }}
}}

fn test_return_first_err_cleanup_and_published_wdog() {{
    // Packet 0 publishes, packet 1 fails publish, AND discard_prepared() fails with EIO.
    // return_render_batch MUST still activate packet 0's pool, roll back packets 1..3's
    // pools and buffers without leaking, AND RtInner::drain() MUST keep packet 0's
    // ActiveJob watchdog armed even if a post-publish return error lands on packet 0!
    {{
        let h = Harness::new(32, 32);
        h.slot1_fail_discard.store(true, Ordering::Release);
        let pkts: Vec<_> = (0..4u32).map(|id| Packet::new(id, h.ctx.clone(), 1)).collect();
        *pkts[1].fail_publish.lock().unwrap() = Some(EIO);
        for p in &pkts {{
            h.backend.count_backlog(p);
        }}
        let mut doorbells = h.backend.begin_inline_doorbells();
        let refs: [&Arc<Packet>; 4] = [&pkts[0], &pkts[1], &pkts[2], &pkts[3]];
        let outcome = h
            .backend
            .try_render_queued_batch(&refs, &mut doorbells, false, false)
            .expect("batch must run");
        assert_eq!(outcome.count, 2);
        assert!(outcome.results[0].is_ok());
        assert_eq!(outcome.results[1], Err(EIO));
        let st = h.shared.state.lock();
        let fw = st.as_deref().unwrap();
        assert_eq!(fw.queues.render.pools.preparing, 0, "discard_prepared error must not leak pool preparations");
        assert_eq!(fw.queues.render.pools.active, 1, "published packet 0 must still activate pool");
        assert_eq!(fw.queues.render.pools.rollbacks, 3, "unpublished packets 1..3 must still roll back pools");
        assert_eq!(fw.queues.buffers.refs[1], 1, "unpublished packets 1..3 must still release buffers");
        assert_eq!(fw.queues.buffers.releases, 3);
    }}

    // Post-publish return error on a 2-packet burst where packet 0 published and packet 1
    // yielded (trigger_missed_after_publish), while discard_prepared(pkt1) returns EIO:
    // handled == 1, results[0] becomes Err(EIO), yet pkts[0].is_published() is true, so
    // RtInner::drain() MUST still track pkts[0] in `q.active` for watchdog enforcement!
    {{
        let h = Harness::new(32, 32);
        h.slot1_fail_discard.store(true, Ordering::Release);
        let p0 = Packet::new(0, h.ctx.clone(), 1);
        p0.trigger_missed_after_publish.store(true, Ordering::Release);
        let p1 = Packet::new(1, h.ctx.clone(), 1);
        let _f0 = h.enqueue(p0.clone());
        let _f1 = h.enqueue(p1.clone());
        assert!(!h.rt.drain(false));
        assert!(p0.is_published(), "packet 0 was published before return error");
        let q = h.rt.queue.lock();
        assert!(
            q.active
                .iter()
                .flatten()
                .any(|j| j.fence.0.id == p0.completion.hw_fence.0.id),
            "published packet 0 with post-publish return error must keep ActiveJob watchdog armed"
        );
        assert_eq!(q.active.len(), 2, "both published packets 0 and 1 must be tracked in q.active");
    }}
}}

fn main() {{
    test_structural_wiring();
    test_four_packet_same_slot_batch();
    test_nine_packet_postfx_tail();
    test_mid_batch_missed_event_early_yield_and_rollback();
    test_sibling_slot_split();
    test_mid_batch_error_and_recovery_rollback();
    test_sources_room_and_growth_caps();
    test_return_first_err_cleanup_and_published_wdog();
    println!("PASS g17-direct-render-batch-tests");
}}
'''


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutation', choices=sorted(MUTATIONS))
    args = ap.parse_args()

    src = {
        'mod': (G17 / 'mod.rs').read_text(),
        'render': (G17 / 'runtime/render.rs').read_text(),
        'events': (G17 / 'runtime/events.rs').read_text(),
        'observe': (G17 / 'runtime/render/observe.rs').read_text(),
        'direct': (G17 / 'runtime/render/direct.rs').read_text(),
        'submit': (G17 / 'runtime/render/submit.rs').read_text(),
        'backend': (G17 / 'runtime/backend.rs').read_text(),
        'job': (G17 / 'job.rs').read_text(),
        'sleep': (G17 / 'sleep.rs').read_text(),
    }
    if args.mutation:
        key, old, new = MUTATIONS[args.mutation]
        src[key] = replace_once(src[key], old, new)

    code = build_harness(src)
    with tempfile.TemporaryDirectory(prefix='g17-direct-render-batch-') as td:
        rs = os.path.join(td, 'test.rs')
        exe = os.path.join(td, 'test')
        Path(rs).write_text(code)
        comp = subprocess.run(
            ['rustc', '--edition=2021', '-O', rs, '-o', exe],
            capture_output=True,
            text=True,
        )
        if comp.returncode != 0:
            sys.stderr.write(comp.stderr)
            return 2
        run = subprocess.run([exe], capture_output=True, text=True)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        return run.returncode


if __name__ == '__main__':
    sys.exit(main())
