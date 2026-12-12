#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host test for sync-input chain deduplication and lock-free M5 cross-QID compute publication.

Tests both the real C `collect_leaf()` extracted from
`drivers/gpu/drm/asahi/g17/sync_input.c` and the real Rust `Hold`,
`ReaderHint`, and `resolve_direct_sources()` logic extracted from
`sync_input.rs` and `runtime.rs`:
1. Timeline chain deduplication (C): 8 unsignaled same-context leaves
   collapse to the single latest seqno with zero refcount leaks; distinct
   contexts stay distinct; failed earlier leaves (`status < 0`) are never
   coalesced or dropped.
2. Lock-free `compute_direct()` cross-QID resolution (Rust):
   - Resolves `PublishedSource` into a `Frontier` `KickDependency`, takes
     `Hold::new(&readers)` which is immediately observed by
     `ReaderHint::has_readers()` and blocks `reset_for_owner()` without
     locking the producer queue, and marks `note_firmware_consumer()`.
   - Safely falls back (`None`, zero leaked `Hold`s) on unpublished source,
     epoch/generation mismatch, active recovery, cancelled/quarantined
     source, and failed source fence; skips already-retired sources.
3. Retry and replay with the production storage lease, including retirement
   racing publication and a multi-QID producer requiring more than one hold.
4. The production compute publisher on a replay that fails before or after
   queue ownership, including a retry with the original published flag set.
5. Structural verification of `runtime/backend.rs`, `runtime.rs`,
   `queue/compute.rs`, `fence.rs`, `completion.rs`, and `job.rs`.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
G17 = ROOT / 'drivers/gpu/drm/asahi/g17'


def item(source, signature):
    assert source.count(signature) == 1, signature
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def ordered_ok(source, *parts):
    at = -1
    for part in parts:
        idx = source.find(part, at + 1)
        if idx < 0:
            return False
        at = idx
    return True


def build_c_harness(mutation=None):
    c_src = (G17 / 'sync_input.c').read_text()
    collect_leaf = item(c_src, 'static int collect_leaf(')
    collect_fences = item(c_src, 'static int collect_fences(')
    if mutation == 'always-walk-fence':
        condition = 'dma_fence_is_container(head) || asahi_g17_is_scope(head)'
        collect_fences = collect_fences.replace(condition, condition + ' || true', 1)
    if mutation == 'no-chain-dedup':
        collect_leaf = collect_leaf.replace(
            'if (coalesce_contexts && status == 0 && leaf->context != 0 &&',
            'if (coalesce_contexts && 0 &&',
            1,
        )
    elif mutation == 'coalesce-failed-leaf':
        collect_leaf = collect_leaf.replace(
            'status == 0 && leaf->context != 0 &&\n\t\t    out[i].status == 0 && ',
            'leaf->context != 0 &&\n\t\t    ',
            1,
        )

    return f'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t u64;

struct dma_fence {{
	uint64_t context;
	uint64_t seqno;
	int status;
	int refs;
	bool container;
	bool scope;
}};

struct asahi_g17_fence_leaf {{
	struct dma_fence *fence;
	int status;
}};

static struct dma_fence *dma_fence_get(struct dma_fence *f)
{{
	f->refs++;
	return f;
}}

static void dma_fence_put(struct dma_fence *f)
{{
	assert(f->refs > 0);
	f->refs--;
}}

static int asahi_g17_fence_status(struct dma_fence *f)
{{
	return f->status;
}}

static bool dma_fence_is_later(struct dma_fence *f1, struct dma_fence *f2)
{{
	assert(f1->context == f2->context);
	return (int64_t)(f1->seqno - f2->seqno) > 0;
}}

{collect_leaf}

static bool dma_fence_is_container(struct dma_fence *f)
{{
	return f->container;
}}

static bool asahi_g17_is_scope(struct dma_fence *f)
{{
	return f->scope;
}}

static int collect_container_fences(struct dma_fence *head,
				    struct asahi_g17_fence_leaf *out, size_t capacity,
				    bool coalesce_contexts)
{{
	assert(head->container || head->scope);
	assert(out && capacity == 1 && coalesce_contexts);
	return -EOPNOTSUPP;
}}

{collect_fences}

static void test_plain_fence(void)
{{
	struct dma_fence fence = {{ .context = 1, .refs = 1 }};
	struct asahi_g17_fence_leaf out;

	assert(collect_fences(&fence, &out, 1, true) == 1);
	assert(out.fence == &fence && out.status == 0 && fence.refs == 2);
	dma_fence_put(out.fence);

	fence.status = -EIO;
	assert(collect_fences(&fence, &out, 1, false) == 1);
	assert(out.fence == &fence && out.status == -EIO && fence.refs == 2);
	dma_fence_put(out.fence);
	assert(collect_fences(&fence, &out, 0, true) == -ENOSPC);

	fence.status = 1;
	assert(collect_fences(&fence, &out, 0, true) == 0);
	assert(fence.refs == 1);

	fence.container = true;
	assert(collect_fences(&fence, &out, 1, true) == -EOPNOTSUPP);
	fence.container = false;
	fence.scope = true;
	assert(collect_fences(&fence, &out, 1, true) == -EOPNOTSUPP);
}}

static void release_all(struct asahi_g17_fence_leaf *out, size_t count)
{{
	for (size_t i = 0; i < count; ++i)
		dma_fence_put(out[i].fence);
}}

int main(void)
{{
	test_plain_fence();

	/* 1. 8 unsignaled same-context timeline leaves (out of order) -> 1 newest leaf. */
	struct dma_fence chain[8];
	uint64_t order[8] = {{3, 7, 1, 8, 5, 2, 6, 4}};
	for (int i = 0; i < 8; ++i) {{
		chain[i].context = 10;
		chain[i].seqno = order[i];
		chain[i].status = 0;
		chain[i].refs = 1;
	}}
	struct asahi_g17_fence_leaf out[16];
	size_t count = 0;
	for (int i = 0; i < 8; ++i) {{
		assert(collect_leaf(&chain[i], out, 16, &count, true) == 0);
	}}
	assert(count == 1);
	assert(out[0].fence->context == 10);
	assert(out[0].fence->seqno == 8);
	assert(out[0].status == 0);
	release_all(out, count);
	for (int i = 0; i < 8; ++i)
		assert(chain[i].refs == 1);

	/* 2. Failed earlier leaf + healthy later unsignaled leaf on same context -> BOTH kept. */
	struct dma_fence failed = {{ .context = 10, .seqno = 2, .status = -EIO, .refs = 1 }};
	struct dma_fence healthy = {{ .context = 10, .seqno = 9, .status = 0, .refs = 1 }};
	count = 0;
	assert(collect_leaf(&failed, out, 16, &count, true) == 0);
	assert(collect_leaf(&healthy, out, 16, &count, true) == 0);
	assert(count == 2);
	assert(out[0].status == -EIO && out[0].fence->seqno == 2);
	assert(out[1].status == 0 && out[1].fence->seqno == 9);
	release_all(out, count);
	assert(failed.refs == 1 && healthy.refs == 1);

	/* 3. Two distinct contexts coalesce independently to 1 newest leaf each. */
	struct dma_fence q0[3] = {{
		{{ .context = 11, .seqno = 1, .status = 0, .refs = 1 }},
		{{ .context = 11, .seqno = 4, .status = 0, .refs = 1 }},
		{{ .context = 11, .seqno = 2, .status = 0, .refs = 1 }},
	}};
	struct dma_fence q1[2] = {{
		{{ .context = 22, .seqno = 10, .status = 0, .refs = 1 }},
		{{ .context = 22, .seqno = 12, .status = 0, .refs = 1 }},
	}};
	count = 0;
	for (int i = 0; i < 3; ++i)
		assert(collect_leaf(&q0[i], out, 16, &count, true) == 0);
	for (int i = 0; i < 2; ++i)
		assert(collect_leaf(&q1[i], out, 16, &count, true) == 0);
	assert(count == 2);
	assert(out[0].fence->context == 11 && out[0].fence->seqno == 4);
	assert(out[1].fence->context == 22 && out[1].fence->seqno == 12);
	release_all(out, count);

	/* 4. Context 0 leaves are never coalesced. */
	struct dma_fence z0 = {{ .context = 0, .seqno = 1, .status = 0, .refs = 1 }};
	struct dma_fence z1 = {{ .context = 0, .seqno = 2, .status = 0, .refs = 1 }};
	count = 0;
	assert(collect_leaf(&z0, out, 16, &count, true) == 0);
	assert(collect_leaf(&z1, out, 16, &count, true) == 0);
	assert(count == 2);
	release_all(out, count);

	/* 5. Distinct-context ExportFences are all preserved so Backend::input_sources() retains
	 *    earlier error dependencies separately from firmware wait barriers. */
	struct dma_fence exp[4] = {{
		{{ .context = 101, .seqno = 0, .status = 0, .refs = 1 }},
		{{ .context = 102, .seqno = 0, .status = 0, .refs = 1 }},
		{{ .context = 103, .seqno = 0, .status = 0, .refs = 1 }},
		{{ .context = 104, .seqno = 0, .status = 0, .refs = 1 }},
	}};
	count = 0;
	for (int i = 0; i < 4; ++i)
		assert(collect_leaf(&exp[i], out, 16, &count, true) == 0);
	assert(count == 4);
	release_all(out, count);
	for (int i = 0; i < 4; ++i)
		assert(exp[i].refs == 1);
	return 0;
}}
'''


def build_rust_harness(mutation=None):
    sync_c = (G17 / 'sync_input.c').read_text()
    sync_rs = (G17 / 'sync_input.rs').read_text()
    backend_rs = (G17 / 'runtime/backend.rs').read_text()
    runtime_rs = (G17 / 'runtime.rs').read_text()
    compute_rs = (G17 / 'queue/compute.rs').read_text()
    completion_rs = (G17 / 'completion.rs').read_text()
    fence_rs = (G17 / 'fence.rs').read_text()
    job_rs = (G17 / 'job.rs').read_text()

    hold_struct = 'pub struct Hold(Arc<AtomicU32>);'
    hold_impl = item(sync_rs, 'impl Hold').replace('pub(super) ', 'pub ')
    hold_drop = item(sync_rs, 'impl Drop for Hold')
    hint_struct = item(sync_rs, 'pub(super) struct ReaderHint').replace('pub(super) ', 'pub ')
    hint_impl = item(sync_rs, 'impl ReaderHint').replace('pub(super) ', 'pub ')
    coalesce_enum = item(sync_rs, 'pub(super) enum Coalesce').replace('pub(super) ', 'pub ')
    coalesce_fn = item(sync_rs, 'pub(super) fn coalesce_source(').replace('pub(super) ', 'pub ')
    sources_impl = item(sync_rs, 'impl Sources')
    sources_check_fn = item(sources_impl, 'pub(super) fn check(').replace('pub(super) ', 'pub ')
    resolve_fn = item(runtime_rs, 'fn resolve_direct_sources(')
    input_sources_fn = item(backend_rs, 'fn input_sources(')
    compute_direct_fn = item(runtime_rs, 'fn compute_direct(')
    sources_pub_fn = item(runtime_rs, 'fn sources_published(')
    compute_host_impl = item(runtime_rs, 'impl compute::Host for ComputeHost<')
    begin_replay_fn = item(completion_rs, 'pub(crate) fn begin_replay(')
    complete_fn = item(completion_rs, 'fn complete_with_compute(')
    deferred_finish_fn = item(runtime_rs, 'pub(super) fn finish(&mut self)')
    submission_impl = item(fence_rs, 'impl Submission')
    note_error_fn = item(submission_impl, 'fn note_error(')
    same_vm_fn = item(submission_impl, 'pub(super) fn same_vm(')
    has_pub_epoch_fn = item(submission_impl, 'pub(super) fn has_published_epoch(')
    clear_pub_fn = item(submission_impl, 'pub(super) fn clear_published(')
    cancel_fn = item(job_rs, 'pub(crate) fn request_cancel(')

    if mutation == 'hint-blind-spot':
        hint_impl = hint_impl.replace(
            'count.load(Ordering::Acquire) != 0',
            'self.possible && count.load(Ordering::Acquire) != 0',
            1,
        )
    elif mutation == 'skip-epoch-check':
        resolve_fn = resolve_fn.replace(
            'source.submission.published_source(generation)?',
            'source.submission.published_source_unchecked()?',
            1,
        )
        resolve_fn = resolve_fn.replace(
            'if !source.submission.has_published_epoch(generation) {\n                    return None;\n                }',
            '',
            2,
        )
    elif mutation == 'skip-recovery-recheck':
        resolve_fn = resolve_fn.replace(
            'if port.recovery_state().ok()? != 0 || port.generation() != generation {\n                    return None;\n                }',
            '',
            2,
        )
    elif mutation == 'lock-per-leaf':
        input_sources_fn = input_sources_fn.replace(
            'let published_fast =',
            'let _ = self.shared.state.lock(); let published_fast =',
            1,
        )
    elif mutation == 'hold-m5-outer-compute-host':
        compute_host_impl = compute_host_impl.replace(
            'self.m5_outer = None;',
            '',
            1,
        )
    elif mutation == 'same-qid-emits-barrier':
        resolve_fn = resolve_fn.replace(
            'if published.dependency.qid() == target_qid {',
            'if false && published.dependency.qid() == target_qid {',
            1,
        )
    elif mutation == 'lock-has-published-epoch':
        has_pub_epoch_fn = has_pub_epoch_fn.replace(
            'self.published_epoch.load(Ordering::Acquire) == tag',
            'self.state.lock().published.as_ref().is_some_and(|s| s.epoch == epoch)',
            1,
        )
    elif mutation == 'lock-same-vm':
        same_vm_fn = same_vm_fn.replace(
            'self.vm_status',
            'self.state.lock().work',
            1,
        )
    elif mutation == 'drop-coalesced-error':
        coalesce_fn = coalesce_fn.replace(
            'coalesced_errors.push(earlier, GFP_KERNEL)?;',
            'let _ = earlier;',
            1,
        )
    elif mutation == 'skip-coalesced-error-check':
        sources_check_fn = sources_check_fn.replace(
            'for submission in &self.coalesced_errors { submission.source_status()?; }',
            '',
            1,
        )

    # Structural checks on production sources.
    collect_cap_ok = 'const INLINE_LEAVES: usize = 8;' in sync_rs
    leaf_loop_start = input_sources_fn.index('for leaf in &*leaves {')
    unchecked_block_start = input_sources_fn.index('if !unchecked.is_empty() {')
    leaf_loop = input_sources_fn[leaf_loop_start:unchecked_block_start]
    input_sources_ok = (
        'self.shared.state.lock()' not in leaf_loop
        and 'asahi_g17_export_coalesce_key' not in sync_c
        and ordered_ok(
            input_sources_fn,
            'submission.has_published_epoch(epoch)',
            'sync_input::coalesce_source(',
            'if !unchecked.is_empty() {',
            'let state = self.shared.state.lock();',
            'for idx in unchecked {',
            'sync_input::Sources::new(heads, sources, coalesced_errors, publication_waits, chain)',
        )
        and 'self.check_source_inputs()' in complete_fn
        and 'completion.check_source_inputs()' in deferred_finish_fn
    )
    direct_sources_ok = (
        '(has_sources && !m5)' not in compute_direct_fn
        and ordered_ok(
            compute_direct_fn,
            'let target_qid = cells[0].as_ref()?.qid()?;',
            'sources.borrow_storage().ok()?', 'self.resolve_direct_sources(',
            'target_qid, m5, sources, &mut inputs.storage,',
            'queue.qid() != target_qid',
            'queue.publish(',
            'direct_frontier.as_slice(),',
            'queue.publish_with_native_waits(',
            'direct_native,',
            'source.submission.note_firmware_consumer();',
            'inputs.commit();',
        )
    )
    lockfree_submission_ok = (
        'published_epoch: AtomicU64,' in fence_rs
        and 'vm_status: Option<Arc<super::status::VmStatus>>,' in fence_rs
        and 'self.state.lock()' not in has_pub_epoch_fn
        and 'self.published_epoch.load(Ordering::Acquire)' in has_pub_epoch_fn
        and 'self.state.lock()' not in same_vm_fn
        and 'self.vm_status' in same_vm_fn
        and 'if self.published_epoch.swap(0, Ordering::AcqRel) == 0 {' in clear_pub_fn
    )
    sources_published_ok = ordered_ok(
        sources_pub_fn,
        'source.submission.has_published_epoch(generation)',
        'let state = self.shared.state.lock();',
    )
    compute_host_ok = ordered_ok(
        compute_host_impl,
        'note_m5_submission_history_locked(guard, 1)',
        'self.m5_outer = None;',
        'self.port.notify(message)',
    )
    publish_invalidation_ok = (
        ordered_ok(
            compute_rs,
            'host.notify((0x83 << 48) | 0x02 | u64::from(policy.priority()) << 2)?;',
            'packet.completion.note_source_published(',
            'if packet.cancel_requested() {',
            'packet.completion.clear_source_published();',
        )
        and 'self.clear_published();' in note_error_fn
        and 'self.clear_source_published();' in begin_replay_fn
        and 'self.completion.clear_source_published();' in cancel_fn
    )

    # Adapt coalesce_source() and resolve_direct_sources() for host compilation.
    host_coalesce = coalesce_fn
    host_coalesce = host_coalesce.replace('KVec<', 'Vec<')
    host_coalesce = host_coalesce.replace('super::fw::kick::KICK_BARRIERS_MAX', 'KICK_BARRIERS_MAX')
    host_coalesce = host_coalesce.replace('coalesced_errors.push(earlier, GFP_KERNEL)?;', 'coalesced_errors.push(earlier);')
    host_coalesce = host_coalesce.replace('sources.push(Source { submission }, GFP_KERNEL)?;', 'sources.push(Source { submission });')
    host_coalesce = host_coalesce.replace('source_keys.push(pub_key, GFP_KERNEL)?;', 'source_keys.push(pub_key);')

    # Adapt the production storage and resolver. Only preparation can grow
    # the host Vec. Pushes during resolution are explicitly capacity checked.
    storage = '\n'.join([
        '#[derive(Default)]',
        item(sync_rs, 'pub(super) struct SourceStorage {'),
        item(sync_rs, 'impl SourceStorage {'),
        item(sync_rs, 'struct SourceReserve {'),
        item(sync_rs, "pub(super) struct SourceLease<'a> {"),
        item(sync_rs, "impl SourceLease<'_> {"),
        item(sync_rs, "impl Drop for SourceLease<'_> {"),
        'struct Loans { reserve: Mutex<SourceReserve> }',
        'impl Loans {',
        item(sources_impl, 'pub(super) fn borrow_storage('),
        item(sources_impl, 'pub(super) fn release('),
        '}',
    ])
    storage = (storage.replace('pub(super) ', '')
               .replace('super::queue::compute::SourceDependency', 'SourceDependency')
               .replace('super::fence::PublishedSource', 'PublishedSource')
               .replace('super::kick::COMPUTE_CHANNELS', '128')
               .replace('KVec', 'Vec').replace(', GFP_KERNEL_ACCOUNT)?', ')')
               .replace('self.reserve.lock()', 'self.reserve.lock().unwrap()'))
    host_resolve = (resolve_fn.replace('fn resolve_direct_sources(', 'fn resolve_into(')
                    .replace('super::port::', '').replace('super::sync_input::', '')
                    .replace('super::dependency::', '').replace('push_within_capacity', 'push_reserved'))
    host_publish = (item(runtime_rs, 'fn publish_compute_inputs(')
                    .replace('super::job::', '').replace('super::recovery::', '')
                    .replace('super::fw::kick::', '').replace('super::sync_input::', '')
                    .replace('super::dependency::', '').replace('push_within_capacity', 'push_reserved'))
    # Cover both render collectors and producer snapshot writes as well.
    for path, signature in [
        ('runtime.rs', 'fn publish_compute_inputs('), ('runtime.rs', 'fn resolve_direct_sources('),
        ('runtime.rs', 'fn resolve_direct_render_sources('),
        ('runtime/render.rs', 'fn render_source_dependencies('),
        ('runtime/render/submit.rs', 'fn resolve_render_inputs('),
        ('runtime/render/direct.rs', 'fn render_direct('),
        ('fence.rs', 'fn set_published_multi('), ('fence.rs', 'fn published_sources('),
    ]:
        body = item((G17 / path).read_text(), signature)
        assert 'GFP_KERNEL' not in body, f'{signature} cannot enter reclaim at publication'

    return f'''
use std::sync::{{Arc, Mutex, atomic::{{AtomicBool, AtomicI32, AtomicU32, AtomicU64, Ordering}}}};

const EBUSY: i32 = -16;
const EINVAL: i32 = -22;
const EAGAIN: i32 = -11;
const EIO: i32 = -5;
const ENOSPC: i32 = -28;
const EOVERFLOW: i32 = -75;
const PRODUCER_FAILED: i32 = -5;
const KICK_BARRIERS_MAX: usize = 31;
type Result<T = ()> = std::result::Result<T, i32>;

{hold_struct}
{hold_impl}
{hold_drop}

trait ReservedPush<T> {{
    fn push_reserved(&mut self, value: T) -> Result;
}}
impl<T> ReservedPush<T> for Vec<T> {{
    fn push_reserved(&mut self, value: T) -> Result {{
        if self.len() == self.capacity() {{ return Err(EIO); }}
        self.push(value);
        Ok(())
    }}
}}
{storage}
{hint_struct}
{hint_impl}

#[derive(Debug, PartialEq, Eq)]
{coalesce_enum}
{host_coalesce}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct KickDependency {{
    qid: u8,
    kick: u64,
}}
impl KickDependency {{
    fn qid(self) -> u8 {{ self.qid }}
}}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct NativeWait {{
    sequence: u64,
    dependency: KickDependency,
    stamp_va: u64,
    event_slot: u32,
}}

#[derive(Clone)]
struct PublishedSource {{
    epoch: u64,
    published: u64,
    dependency: KickDependency,
    stamp_va: u64,
    execution_share: u64,
    readers: Arc<AtomicU32>,
    render: bool,
}}

struct Context {{
    share_id: u64,
}}
impl Context {{
    fn execution_share_id(&self) -> u64 {{ self.share_id }}
}}

struct Frontier {{
    items: Vec<(u64, KickDependency)>,
}}
impl Frontier {{
    fn new() -> Self {{ Self {{ items: Vec::new() }} }}
    fn insert(&mut self, seq: u64, dep: KickDependency) -> Result {{
        if let Some(old) = self.items.iter_mut().find(|(_, d)| d.qid == dep.qid) {{
            if seq > old.0 {{ *old = (seq, dep); }}
        }} else {{
            self.items.push((seq, dep));
        }}
        Ok(())
    }}
}}

struct Submission {{
    multi: bool,
    retired: AtomicBool,
    error: AtomicI32,
    published_epoch: AtomicU64,
    firmware_consumer: AtomicBool,
    state_locks: AtomicU32,
    published: Mutex<Option<PublishedSource>>,
    published_multi: Mutex<Vec<PublishedSource>>,
}}

impl Submission {{
    fn encode_epoch(epoch: u64) -> u64 {{ epoch.wrapping_add(1) }}
    fn new() -> Arc<Self> {{ Self::new_kind(false) }}
    fn new_multi() -> Arc<Self> {{ Self::new_kind(true) }}
    fn new_kind(multi: bool) -> Arc<Self> {{
        Arc::new(Self {{
            multi,
            retired: AtomicBool::new(false),
            error: AtomicI32::new(0),
            published_epoch: AtomicU64::new(0),
            firmware_consumer: AtomicBool::new(false),
            state_locks: AtomicU32::new(0),
            published: Mutex::new(None),
            published_multi: Mutex::new(Vec::new()),
        }})
    }}
    fn source_members(&self) -> u8 {{ if self.multi {{ 2 }} else {{ 1 }} }}
    fn unretired_members(&self) -> u8 {{ self.source_members() }}
    fn is_multi_member(&self) -> bool {{ self.multi }}
    fn set_published_multi(&self, epoch: u64, items: Vec<PublishedSource>) {{
        let tag = Self::encode_epoch(epoch);
        self.state_locks.fetch_add(1, Ordering::Relaxed);
        *self.published_multi.lock().unwrap() = items;
        self.published_epoch.store(tag, Ordering::Release);
    }}
    fn published_sources(&self, epoch: u64, out: &mut Vec<PublishedSource>) -> bool {{
        out.clear();
        if !self.has_published_epoch(epoch) {{
            return false;
        }}
        self.state_locks.fetch_add(1, Ordering::Relaxed);
        let g = self.published_multi.lock().unwrap();
        if g.is_empty() || g.iter().any(|s| s.epoch != epoch) {{
            return false;
        }}
        if g.len() > out.capacity() {{ return false; }}
        out.extend(g.iter().cloned());
        true
    }}
    fn has_pending_publication(&self) -> bool {{ false }}
    fn set_published(&self, src: PublishedSource) {{
        let tag = Self::encode_epoch(src.epoch);
        self.state_locks.fetch_add(1, Ordering::Relaxed);
        *self.published.lock().unwrap() = Some(src);
        self.published_epoch.store(tag, Ordering::Release);
    }}
    fn clear_published(&self) {{
        if self.published_epoch.swap(0, Ordering::AcqRel) == 0 {{
            return;
        }}
        self.state_locks.fetch_add(1, Ordering::Relaxed);
        *self.published.lock().unwrap() = None;
    }}
    fn source_status(&self) -> Result<bool> {{
        if self.error.load(Ordering::Acquire) != 0 {{
            return Err(PRODUCER_FAILED);
        }}
        Ok(self.retired.load(Ordering::Acquire))
    }}
    fn published_source(&self, epoch: u64) -> Option<PublishedSource> {{
        if !self.has_published_epoch(epoch) {{
            return None;
        }}
        self.state_locks.fetch_add(1, Ordering::Relaxed);
        self.published.lock().unwrap().as_ref().filter(|s| s.epoch == epoch).cloned()
    }}
    #[allow(dead_code)]
    fn published_source_unchecked(&self) -> Option<PublishedSource> {{
        if self.published_epoch.load(Ordering::Acquire) == 0 {{
            return None;
        }}
        self.state_locks.fetch_add(1, Ordering::Relaxed);
        self.published.lock().unwrap().clone()
    }}
    fn has_published_epoch(&self, epoch: u64) -> bool {{
        let tag = Self::encode_epoch(epoch);
        tag != 0 && self.published_epoch.load(Ordering::Acquire) == tag
    }}
    fn note_firmware_consumer(&self) {{
        self.firmware_consumer.store(true, Ordering::Release);
    }}
}}

struct Source {{ submission: Arc<Submission> }}
struct Sources {{
    sources: Vec<Source>,
    coalesced_errors: Vec<Arc<Submission>>,
}}
impl Sources {{
    {sources_check_fn}
    // No source of this harness is converted behind a pending publication (Hop C Stage C2).
    fn is_chained(&self, _submission: &Arc<Submission>) -> bool {{ false }}
}}

fn complete_consumer(sources: &Sources, mut result: Result) -> Result {{
    if result.is_ok() {{
        if let Err(error) = sources.check() {{
            result = Err(error);
        }}
    }}
    result
}}

struct Port {{
    gen: AtomicU64,
    rec: AtomicU32,
    flip_rec_on_query: AtomicBool,
}}
impl Port {{
    fn generation(&self) -> u64 {{ self.gen.load(Ordering::Acquire) }}
    fn recovery_state(&self) -> Result<u32> {{
        if self.flip_rec_on_query.swap(false, Ordering::AcqRel) {{
            self.rec.store(1, Ordering::Release);
        }}
        Ok(self.rec.load(Ordering::Acquire))
    }}
}}

struct Backend {{
    context: Context,
}}
impl Backend {{
    {host_resolve}
    fn resolve_direct_sources(&self, port: &Port, generation: u64, target_qid: u8,
        m5: bool, sources: &Sources) -> Option<(Frontier, Vec<NativeWait>, Vec<(u8, Hold)>, u64)> {{
        let mut storage = SourceStorage::new(&sources.sources).ok()?;
        let (frontier, mask) =
            self.resolve_into(port, generation, target_qid, m5, sources, &mut storage)?;
        Some((frontier, storage.native, storage.holds, mask))
    }}
}}

// Model two active producer queues and one consumer replay. Device publication
// can fail either before or after the queue takes ownership of the new kick.
type SourceDependency = (u64, KickDependency, u64, u32, Hold, bool);
struct Inputs {{ inner: Sources, loans: Loans }}
impl std::ops::Deref for Inputs {{
    type Target = Sources;
    fn deref(&self) -> &Sources {{ &self.inner }}
}}
impl Inputs {{
    fn borrow_storage(&self) -> Result<SourceLease<'_>> {{ self.loans.borrow_storage() }}
}}
struct Completion(Arc<Inputs>);
impl Completion {{
    fn sources(&self) -> Option<&Arc<Inputs>> {{ Some(&self.0) }}
    fn status(&self) {{}}
}}
struct Packet {{ completion: Completion, context: Context }}
impl Packet {{
    // A compute replay retains the first kick's publication flag.
    fn is_published(&self) -> bool {{ true }}
}}
struct Entry {{ queue: Option<Box<Queue>> }}
struct Queue {{ id: u8, readers: Arc<AtomicU32> }}
impl Queue {{
    fn qid(&self) -> u8 {{ self.id }}
    fn note_input_consumer(&self, _: &Source) {{}}
    fn source_dependency_counted(&mut self, _: &Source, _: (), _: u64, _: &Context)
        -> Result<Option<(usize, SourceDependency)>> {{
        let dep = KickDependency {{ qid: self.id, kick: 11 }};
        Ok(Some((1, (11, dep, 0x4000, u32::from(self.id), Hold::new(&self.readers)?, false))))
    }}
}}
struct Render;
impl Render {{
    fn render_source_dependencies(&self, _: &Source, _: (), _: u64, _: &Context,
        _: &mut Vec<SourceDependency>) -> Result<usize> {{ Ok(0) }}
}}
fn render_snapshot_dependency(_: &Source, _: u64, _: &Context)
    -> Result<Option<SourceDependency>> {{ unreachable!() }}
struct Queues {{ compute: Vec<Option<Entry>>, render: Render, owns: bool }}
impl Queues {{
    fn compute_for_packet(&self, _: u64, _: &Arc<Packet>) -> Option<()> {{ self.owns.then_some(()) }}
}}
struct Memory;
impl Memory {{
    fn is_m5(&self) -> bool {{ false }}
    fn recovery_state(&self) -> Result<u64> {{ Ok(0) }}
    fn pending(&self) -> bool {{ false }}
    fn generation(&self) -> u64 {{ 7 }}
}}
impl Frontier {{
    fn insert_kick_order(&mut self, dep: KickDependency) -> Result {{ self.insert(0, dep) }}
    fn as_slice(&self) -> &[(u64, KickDependency)] {{ &self.items }}
}}
fn note_multi_source() {{}}
fn note_render_source() {{}}
fn note_native(n: usize) {{ assert_eq!(n, 2); }}
fn note_published() {{}}
struct DeferredBatch;
struct Firmware {{ queues: Queues, init: Memory, recovery: Memory, result: Result }}
impl Firmware {{
    fn publish_compute_raw(&self, _: u64, _: u8, _: Arc<Packet>, deps: &[(u64, KickDependency)],
        native: &[NativeWait], _: &mut DeferredBatch) -> Result {{
        assert!(deps.is_empty());
        assert_eq!(native.len(), 2);
        self.result
    }}
    {host_publish}
}}

fn main() {{
    assert!({str(collect_cap_ok).lower()}, "sync_input::collect must start with inline capacity 8");
    assert!({str(input_sources_ok).lower()}, "input_sources must check PublishedSource lock-free and hoist state.lock outside leaf loop");
    assert!({str(direct_sources_ok).lower()}, "compute_direct must resolve M5 and G17P cross-QID sources lock-free and set holds + firmware_consumer");
    assert!({str(lockfree_submission_ok).lower()}, "Submission::has_published_epoch, same_vm, and empty clear_published must be lock-free");
    assert!({str(sources_published_ok).lower()}, "sources_published must check PublishedSource lock-free before state.lock");
    assert!({str(compute_host_ok).lower()}, "ComputeHost::notify must drop m5_outer before port.notify");
    assert!({str(publish_invalidation_ok).lower()}, "compute::Queue must publish after notify and invalidate on quarantine/replay/cancel");

    let backend = Backend {{ context: Context {{ share_id: 42 }} }};
    let port = Port {{
        gen: AtomicU64::new(7),
        rec: AtomicU32::new(0),
        flip_rec_on_query: AtomicBool::new(false),
    }};
    let readers = Arc::new(AtomicU32::new(0));
    let mut hint = ReaderHint::new();

    // 1. Happy path (M5): published cross-QID source (qid 5 -> target_qid 9) resolves lock-free,
    //    Hold blocks ReaderHint::reset_for_owner even though ReaderHint::hold(&mut self) was never called.
    let sub = Submission::new();
    // clear_published() on unpublished submission must take 0 state locks.
    sub.clear_published();
    assert_eq!(sub.state_locks.load(Ordering::Relaxed), 0);
    sub.set_published(PublishedSource {{
        epoch: 7,
        published: 42,
        dependency: KickDependency {{ qid: 5, kick: 100 }},
        stamp_va: 0xfeed_0000,
        execution_share: 42,
        readers: readers.clone(),
        render: false,
    }});
    let locks_before = sub.state_locks.load(Ordering::Relaxed);
    assert!(sub.has_published_epoch(7));
    assert!(!sub.has_published_epoch(8));
    assert_eq!(sub.state_locks.load(Ordering::Relaxed), locks_before, "has_published_epoch must be lock-free");
    let sources = Sources {{ sources: vec![Source {{ submission: sub.clone() }}], coalesced_errors: Vec::new() }};
    let (frontier, native, holds, mask) = backend.resolve_direct_sources(&port, 7, 9, true, &sources).unwrap();
    assert_eq!(frontier.items, vec![(42, KickDependency {{ qid: 5, kick: 100 }})]);
    assert!(native.is_empty());
    assert_eq!(holds.len(), 1);
    assert_eq!(mask, 1);
    assert_eq!(readers.load(Ordering::Acquire), 1);
    assert!(hint.has_readers(&readers), "lock-free Hold::new must be visible to ReaderHint::has_readers");
    assert_eq!(hint.reset_for_owner(&readers), Err(EBUSY), "lock-free Hold must block owner reset");
    sub.note_firmware_consumer();
    assert!(sub.firmware_consumer.load(Ordering::Acquire));
    drop(holds);
    assert_eq!(readers.load(Ordering::Acquire), 0);
    assert!(!hint.has_readers(&readers));
    assert_eq!(hint.reset_for_owner(&readers), Ok(()));

    // 1a. G17P shared execution context (same share_id 42): resolves to Frontier kick barrier, no NativeWait!
    let (f_g17p_same, n_g17p_same, h_g17p_same, m_g17p_same) =
        backend.resolve_direct_sources(&port, 7, 9, false, &sources).unwrap();
    assert_eq!(f_g17p_same.items, vec![(42, KickDependency {{ qid: 5, kick: 100 }})]);
    assert!(n_g17p_same.is_empty());
    assert_eq!(h_g17p_same.len(), 1);
    assert_eq!(m_g17p_same, 1);
    drop(h_g17p_same);
    assert_eq!(readers.load(Ordering::Acquire), 0);

    // 1a2. G17P cross-execution-context (different share_id): resolves to NativeWait (deduped by QID), empty Frontier!
    let other_ctx_backend = Backend {{ context: Context {{ share_id: 99 }} }};
    let sub_later = Submission::new();
    sub_later.set_published(PublishedSource {{
        epoch: 7,
        published: 45,
        dependency: KickDependency {{ qid: 5, kick: 103 }},
        stamp_va: 0xfeed_0000,
        execution_share: 42,
        readers: readers.clone(),
        render: false,
    }});
    let two_same_qid = Sources {{
        sources: vec![Source {{ submission: sub.clone() }}, Source {{ submission: sub_later.clone() }}],
        coalesced_errors: Vec::new(),
    }};
    let (f_g17p_xctx, n_g17p_xctx, h_g17p_xctx, m_g17p_xctx) =
        other_ctx_backend.resolve_direct_sources(&port, 7, 9, false, &two_same_qid).unwrap();
    assert!(f_g17p_xctx.items.is_empty());
    assert_eq!(n_g17p_xctx.len(), 1);
    assert_eq!(n_g17p_xctx[0].sequence, 45);
    assert_eq!(n_g17p_xctx[0].stamp_va, 0xfeed_0000);
    assert_eq!(n_g17p_xctx[0].event_slot, 5);
    assert_eq!(h_g17p_xctx.len(), 2);
    assert_eq!(m_g17p_xctx, 0b11);
    drop(h_g17p_xctx);
    assert_eq!(readers.load(Ordering::Acquire), 0);

    // 1a3. M5 render source (Hop A): same execution_share resolves lock-free to Frontier, while
    //      different or unshared execution_share returns None with zero leaked Hold.
    let render_sub = Submission::new();
    render_sub.set_published(PublishedSource {{
        epoch: 7,
        published: 46,
        dependency: KickDependency {{ qid: 13, kick: 201 }},
        stamp_va: 0,
        execution_share: 42,
        readers: readers.clone(),
        render: true,
    }});
    let render_sources = Sources {{
        sources: vec![Source {{ submission: render_sub.clone() }}],
        coalesced_errors: Vec::new(),
    }};
    let (f_ren, n_ren, h_ren, m_ren) =
        backend.resolve_direct_sources(&port, 7, 9, true, &render_sources).unwrap();
    assert_eq!(f_ren.items, vec![(46, KickDependency {{ qid: 13, kick: 201 }})]);
    assert!(n_ren.is_empty());
    assert_eq!(h_ren.len(), 1);
    assert_eq!(m_ren, 1);
    drop(h_ren);
    assert_eq!(readers.load(Ordering::Acquire), 0);
    assert!(other_ctx_backend.resolve_direct_sources(&port, 7, 9, true, &render_sources).is_none());
    assert_eq!(readers.load(Ordering::Acquire), 0);
    let unshared_backend = Backend {{ context: Context {{ share_id: 0 }} }};
    assert!(unshared_backend.resolve_direct_sources(&port, 7, 9, true, &render_sources).is_none());
    assert_eq!(readers.load(Ordering::Acquire), 0);

    // 1b. Same-QID source (qid 5 -> target_qid 5): skipped cleanly on both M5 and G17P.
    let same_sub = Submission::new();
    same_sub.set_published(PublishedSource {{
        epoch: 7,
        published: 43,
        dependency: KickDependency {{ qid: 5, kick: 101 }},
        stamp_va: 0xfeed_0000,
        execution_share: 42,
        readers: readers.clone(),
        render: false,
    }});
    let same_sources = Sources {{ sources: vec![Source {{ submission: same_sub.clone() }}], coalesced_errors: Vec::new() }};
    for m5 in [true, false] {{
        let (f_same, n_same, h_same, m_same) =
            backend.resolve_direct_sources(&port, 7, 5, m5, &same_sources).unwrap();
        assert!(f_same.items.is_empty(), "same-QID source must not emit a duplicate explicit barrier");
        assert!(n_same.is_empty(), "same-QID source must not emit a NativeWait");
        assert!(h_same.is_empty(), "same-QID source must not take a self-reader Hold");
        assert_eq!(m_same, 0, "same-QID source must not set cross_qid_mask");
        assert_eq!(readers.load(Ordering::Acquire), 0);
        assert!(!same_sub.firmware_consumer.load(Ordering::Acquire));
    }}

    // 1c. Same-QID failed producer MUST still return None so error propagates!
    same_sub.error.store(EIO, Ordering::Release);
    assert!(backend.resolve_direct_sources(&port, 7, 5, true, &same_sources).is_none());
    assert!(backend.resolve_direct_sources(&port, 7, 5, false, &same_sources).is_none());
    assert_eq!(readers.load(Ordering::Acquire), 0);

    // 2. Unpublished source -> clean None fallback.
    let unpub = Submission::new();
    let s_unpub = Sources {{ sources: vec![Source {{ submission: unpub }}], coalesced_errors: Vec::new() }};
    assert!(backend.resolve_direct_sources(&port, 7, 9, true, &s_unpub).is_none());
    assert!(backend.resolve_direct_sources(&port, 7, 9, false, &s_unpub).is_none());

    // 3. Epoch/generation mismatch (port advanced to epoch 8 while source stays at epoch 7)
    //    -> clean None fallback, zero leaked Hold.
    port.gen.store(8, Ordering::Release);
    assert!(backend.resolve_direct_sources(&port, 8, 9, true, &sources).is_none());
    assert!(backend.resolve_direct_sources(&port, 8, 9, false, &sources).is_none());
    assert_eq!(readers.load(Ordering::Acquire), 0);
    port.gen.store(7, Ordering::Release);

    // 4. Recovery starts concurrently right after Hold -> clean None fallback, zero leaked Hold.
    port.flip_rec_on_query.store(true, Ordering::Release);
    assert!(backend.resolve_direct_sources(&port, 7, 9, true, &sources).is_none());
    assert_eq!(readers.load(Ordering::Acquire), 0);
    port.rec.store(0, Ordering::Release);
    port.flip_rec_on_query.store(true, Ordering::Release);
    assert!(backend.resolve_direct_sources(&port, 7, 9, false, &sources).is_none());
    assert_eq!(readers.load(Ordering::Acquire), 0);
    port.rec.store(0, Ordering::Release);

    // 5. Cancelled/quarantined source (clear_published) -> clean None fallback.
    let cancelled = Submission::new();
    cancelled.set_published(PublishedSource {{
        epoch: 7,
        published: 44,
        dependency: KickDependency {{ qid: 5, kick: 102 }},
        stamp_va: 0xfeed_0000,
        execution_share: 42,
        readers: readers.clone(),
        render: false,
    }});
    cancelled.clear_published();
    let s_can = Sources {{ sources: vec![Source {{ submission: cancelled }}], coalesced_errors: Vec::new() }};
    assert!(backend.resolve_direct_sources(&port, 7, 9, true, &s_can).is_none());
    assert!(backend.resolve_direct_sources(&port, 7, 9, false, &s_can).is_none());

    // 6. Failed producer -> clean None fallback (so slow path propagates PRODUCER_FAILED).
    let failed = Submission::new();
    failed.set_published(PublishedSource {{
        epoch: 7,
        published: 45,
        dependency: KickDependency {{ qid: 5, kick: 103 }},
        stamp_va: 0xfeed_0000,
        execution_share: 42,
        readers: readers.clone(),
        render: false,
    }});
    failed.error.store(EIO, Ordering::Release);
    let s_fail = Sources {{ sources: vec![Source {{ submission: failed }}], coalesced_errors: Vec::new() }};
    assert!(backend.resolve_direct_sources(&port, 7, 9, true, &s_fail).is_none());
    assert!(backend.resolve_direct_sources(&port, 7, 9, false, &s_fail).is_none());
    assert_eq!(readers.load(Ordering::Acquire), 0);

    // 7. Already-retired source -> skipped cleanly with empty frontier and 0 holds.
    let retired = Submission::new();
    retired.retired.store(true, Ordering::Release);
    let s_ret = Sources {{ sources: vec![Source {{ submission: retired }}], coalesced_errors: Vec::new() }};
    let (f_ret, n_ret, h_ret, m_ret) = backend.resolve_direct_sources(&port, 7, 9, false, &s_ret).unwrap();
    assert!(f_ret.items.is_empty());
    assert!(n_ret.is_empty());
    assert!(h_ret.is_empty());
    assert_eq!(m_ret, 0);

    // 8. Coalesced same-(epoch, QID) exports retain earlier error dependencies:
    //    when an earlier initially healthy export fails AFTER collection while the retained
    //    later export completes cleanly, the consumer outcome MUST fail with PRODUCER_FAILED.
    for reverse_order in [false, true] {{
        let early = Submission::new();
        let late = Submission::new();
        let other = Submission::new();
        early.set_published(PublishedSource {{
            epoch: 7,
            published: 100,
            dependency: KickDependency {{ qid: 5, kick: 200 }},
            stamp_va: 0xfeed_0000,
            execution_share: 42,
            readers: readers.clone(),
            render: false,
        }});
        late.set_published(PublishedSource {{
            epoch: 7,
            published: 105,
            dependency: KickDependency {{ qid: 5, kick: 205 }},
            stamp_va: 0xfeed_0000,
            execution_share: 42,
            readers: readers.clone(),
            render: false,
        }});
        other.set_published(PublishedSource {{
            epoch: 7,
            published: 102,
            dependency: KickDependency {{ qid: 6, kick: 202 }},
            stamp_va: 0xfeed_1000,
            execution_share: 42,
            readers: readers.clone(),
            render: false,
        }});
        let key_q5 = (8u64 << 8) | 5;
        let key_q6 = (8u64 << 8) | 6;
        let mut wait_sources = Vec::new();
        let mut keys = Vec::new();
        let mut coalesced_errors = Vec::new();
        let items: Vec<(Arc<Submission>, Option<(u64, u64)>)> = if reverse_order {{
            vec![
                (late.clone(), Some((key_q5, 105))),
                (early.clone(), Some((key_q5, 100))),
                (other.clone(), Some((key_q6, 102))),
            ]
        }} else {{
            vec![
                (early.clone(), Some((key_q5, 100))),
                (late.clone(), Some((key_q5, 105))),
                (other.clone(), Some((key_q6, 102))),
            ]
        }};
        for (s, k) in items {{
            coalesce_source(&mut wait_sources, &mut keys, &mut coalesced_errors, s, k).unwrap();
        }}
        // Duplicate of already-coalesced early submission is suppressed without growing error list.
        assert_eq!(
            coalesce_source(&mut wait_sources, &mut keys, &mut coalesced_errors, early.clone(), Some((key_q5, 100))),
            Ok(Coalesce::Duplicate)
        );
        // Firmware wait list collapsed to 2 (latest on QID 5 + QID 6); earlier QID 5 kept for error checks.
        assert_eq!(wait_sources.len(), 2);
        assert!(Arc::ptr_eq(&wait_sources[0].submission, &late));
        assert!(Arc::ptr_eq(&wait_sources[1].submission, &other));
        assert_eq!(coalesced_errors.len(), 1);
        assert!(Arc::ptr_eq(&coalesced_errors[0], &early));

        let coalesced = Sources {{ sources: wait_sources, coalesced_errors }};
        // Initially healthy: direct resolution emits only 2 barriers/holds (not 3).
        let (f_c, n_c, h_c, m_c) = backend.resolve_direct_sources(&port, 7, 9, true, &coalesced).unwrap();
        assert_eq!(f_c.items.len(), 2);
        assert!(n_c.is_empty());
        assert_eq!(h_c.len(), 2);
        assert_eq!(m_c, 0b11);
        drop(h_c);
        assert_eq!(readers.load(Ordering::Acquire), 0);

        // Late error after collection: retained later export and other QID succeed cleanly,
        // while earlier coalesced export fails independently.
        late.retired.store(true, Ordering::Release);
        other.retired.store(true, Ordering::Release);
        assert_eq!(complete_consumer(&coalesced, Ok(())), Ok(()));

        early.error.store(EIO, Ordering::Release);
        assert_eq!(late.source_status(), Ok(true));
        assert_eq!(coalesced.check(), Err(PRODUCER_FAILED));
        assert_eq!(complete_consumer(&coalesced, Ok(())), Err(PRODUCER_FAILED));
        assert!(backend.resolve_direct_sources(&port, 7, 9, true, &coalesced).is_none());
        assert!(backend.resolve_direct_sources(&port, 7, 9, false, &coalesced).is_none());
        assert_eq!(readers.load(Ordering::Acquire), 0);
    }}

    // Multi-command published_sources resolves lock-free across distinct compute + render QIDs.
    {{
        let rc = Arc::new(AtomicU32::new(0));
        let rr = Arc::new(AtomicU32::new(0));
        let multi = Submission::new_multi();
        let multi_src = Sources {{ sources: vec![Source {{ submission: multi.clone() }}], coalesced_errors: Vec::new() }};
        assert!(backend.resolve_direct_sources(&port, 7, 9, true, &multi_src).is_none());
        multi.set_published_multi(7, vec![
            PublishedSource {{
                epoch: 7, published: 301, dependency: KickDependency {{ qid: 5, kick: 301 }},
                stamp_va: 0x3000, execution_share: 42, readers: rc.clone(), render: false,
            }},
            PublishedSource {{
                epoch: 7, published: 302, dependency: KickDependency {{ qid: 12, kick: 302 }},
                stamp_va: 0, execution_share: 42, readers: rr.clone(), render: true,
            }},
        ]);
        let (fm, nm, hm, mm) = backend.resolve_direct_sources(&port, 7, 9, true, &multi_src).unwrap();
        assert_eq!(fm.items.len(), 2);
        assert!(nm.is_empty());
        assert_eq!(hm.len(), 2);
        assert_eq!(mm, 1);
        assert_eq!((rc.load(Ordering::Acquire), rr.load(Ordering::Acquire)), (1, 1));
        drop(hm);
        let readers = || (rc.load(Ordering::Acquire), rr.load(Ordering::Acquire));
        assert_eq!(readers(), (0, 0));

        let storage = SourceStorage::new(&multi_src.sources).unwrap();
        let backing = storage.holds.as_ptr();
        let loans = Loans {{ reserve: Mutex::new(SourceReserve {{
            available: Some(storage), released: false,
        }}) }};
        // Failure after acquiring a subset of the producer holds. Drop must
        // also drain any partially collected queue dependencies.
        let mut aborted = loans.borrow_storage().unwrap();
        assert!(loans.borrow_storage().is_err());
        let dep = KickDependency {{ qid: 5, kick: 11 }};
        aborted.storage.deps.push_reserved((11, dep, 0, 5, Hold::new(&rc).unwrap(), false)).unwrap();
        aborted.storage.holds.push_reserved((12, Hold::new(&rr).unwrap())).unwrap();
        assert_eq!(readers(), (1, 1));
        drop(aborted);
        assert_eq!(readers(), (0, 0));
        for early_retire in [false, true, false] {{
            let mut attempt = loans.borrow_storage().unwrap();
            assert_eq!(attempt.storage.holds.as_ptr(), backing);
            assert!(attempt.storage.deps.is_empty());
            backend.resolve_into(&port, 7, 9, true, &multi_src, &mut attempt.storage).unwrap();
            assert_eq!(readers(), (1, 1));
            if early_retire {{ loans.release(); }}
            attempt.commit();
            if !early_retire {{
                assert_eq!(readers(), (1, 1));
                assert!(loans.borrow_storage().is_err());
                loans.release();
            }}
            assert_eq!(readers(), (0, 0));
        }}

        let entries = IntoIterator::into_iter([(5, rc.clone()), (12, rr.clone())]).map(|(id, readers)| {{
            Some(Entry {{ queue: Some(Box::new(Queue {{ id, readers }})) }})
        }}).collect();
        let mut fw = Firmware {{
            queues: Queues {{ compute: entries, render: Render, owns: false }},
            recovery: Memory, init: Memory, result: Err(EAGAIN),
        }};
        let sources = Arc::new(Inputs {{ inner: multi_src, loans }});
        let packet = Arc::new(Packet {{
            completion: Completion(sources.clone()), context: Context {{ share_id: 99 }},
        }});
        for (result, owns) in [(Err(EAGAIN), false), (Err(EIO), true), (Ok(()), true)] {{
            fw.queues.owns = owns;
            fw.result = result;
            assert_eq!(fw.publish_compute_inputs(1, 9, packet.clone(), &[], &mut DeferredBatch), result);
            assert_eq!(readers(), if owns {{ (1, 1) }} else {{ (0, 0) }});
            assert_eq!(multi.firmware_consumer.load(Ordering::Acquire), owns);
            if owns {{ sources.loans.release(); }}
            assert_eq!(readers(), (0, 0));
        }}
    }}
    println!("PASS g17-m5-cross-qid-direct-tests");
}}
'''


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--mutation', choices=['always-walk-fence', 'no-chain-dedup',
                                               'coalesce-failed-leaf',
                                               'hint-blind-spot',
                                               'skip-epoch-check',
                                               'skip-recovery-recheck',
                                               'lock-per-leaf',
                                               'hold-m5-outer-compute-host',
                                               'same-qid-emits-barrier',
                                               'lock-has-published-epoch',
                                               'lock-same-vm',
                                               'drop-coalesced-error',
                                               'skip-coalesced-error-check'])
    args = parser.parse_args()
    cc = os.environ.get('HOSTCC', 'cc')
    rustc = os.environ.get('HOSTRUSTC', 'rustc')
    with tempfile.TemporaryDirectory(prefix='g17-xqid-') as td:
        c_file = Path(td) / 'c_test.c'
        c_exe = Path(td) / 'c_test'
        c_file.write_text(build_c_harness(args.mutation))
        subprocess.run([cc, '-O2', '-Wall', '-Wextra', '-Werror', '-o', str(c_exe), str(c_file)], check=True)
        res_c = subprocess.run([str(c_exe)])
        if res_c.returncode != 0:
            sys.exit(res_c.returncode)

        rs_file = Path(td) / 'rs_test.rs'
        rs_exe = Path(td) / 'rs_test'
        rs_file.write_text(build_rust_harness(args.mutation))
        subprocess.run([rustc, '-O', '-o', str(rs_exe), str(rs_file)], check=True)
        res_rs = subprocess.run([str(rs_exe)])
        sys.exit(res_rs.returncode)


if __name__ == '__main__':
    main()
