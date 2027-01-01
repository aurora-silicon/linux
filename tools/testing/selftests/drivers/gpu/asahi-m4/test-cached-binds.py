#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""GPU-cached user mappings: the driver's Rust bodies for unmap, remap, VM close and object close
against a mock GPU whose cache keeps lines dirty across a TLB invalidation.

The GPU writes through whatever its TLB or the page table gives it. A write through a cached leaf
stays dirty until the job that made it retires. A page must never be freed while a line of it is
dirty, and a cached leaf must be made uncached and invalidated before it goes. No hardware claim.
"""
from common import kernel_root, output_dir, rustc

import re
import subprocess

ASAHI = kernel_root() / 'drivers/gpu/drm/asahi'
OUT = output_dir()


def item(source, marker):
    start = source.index(marker)
    start = source.rindex('\n', 0, start) + 1
    level = 0
    for pos in range(source.index('{', start), len(source)):
        level += (source[pos] == '{') - (source[pos] == '}')
        if not level:
            return source[start:pos + 1]
    raise ValueError(marker)


def fns(source, *names):
    return '\n'.join(item(source, re.search(r'\bfn ' + name + r'[<(]', source)[0]) for name in names)


mmu = (ASAHI / 'mmu.rs').read_text()
life = (ASAHI / 'mmu/lifetime.rs').read_text()
submit = fns((ASAHI / 'file.rs').read_text(), 'submit')
RETIRED = ('has_retired', 'release_retired') if 'release_retired()' in submit else ()

fixture = (ASAHI.parents[3] / 'tools/testing/selftests/drivers/gpu/asahi-m4/cached-binds.rs').read_text()
# Exercise the driver's GL2 drain wrapper with a host stand-in for the monitor.
fixture = fixture.replace('mod mem {', 'mod mem {\n    /* @drain */', 1)
fixture += r'''
mod pgtable {
    pub fn gl2_active() -> bool { true }
}
static GL2_DIRTY: AtomicBool = AtomicBool::new(false);
#[no_mangle]
extern "C" fn asahi_gl2_uat_drain_if_dirty() {
    GL2_DIRTY.store(false, Ordering::Relaxed);
}

#[test]
fn contextless_unmaps_drain_gl2_even_without_a_tlb_invalidation() {
    for (firmware, m4_adopted) in [(UatFirmware::Handoff, true),
                                 (UatFirmware::Handoff, false),
                                 (UatFirmware::PublishedRoots {}, false)] {
        let roots = std::array::from_fn(|_| SlotTTBS { ttb0: AtomicU64::new(0) });
        let mut inner = VmInner {
            is_kernel: false, page_table: PageTable, slot: None, deferred_tlbi: None,
            uat_inner: Arc::new(UatInner {
                firmware, m4_adopted, shared: Mutex(StdMutex::new(UatShared(roots))),
            }),
        };
        GL2_DIRTY.store(true, Ordering::Relaxed);
        inner.invalidate_or_defer(PG, PG);
        assert!(!GL2_DIRTY.load(Ordering::Relaxed), "immediate unmap left pages pinned");

        inner.deferred_tlbi = Some(KVec::new());
        GL2_DIRTY.store(true, Ordering::Relaxed);
        inner.invalidate_or_defer(PG, PG);
        assert!(GL2_DIRTY.load(Ordering::Relaxed), "batch drained before flush");
        inner.flush_deferred_tlbi();
        assert!(!GL2_DIRTY.load(Ordering::Relaxed), "flushed batch left pages pinned");
    }
}
'''
parts = {
    'drain': fns((ASAHI / 'mem.rs').read_text(), 'tlbi_drain_gl2'),
    'state': item(life, 'struct State {'),
    'state_impl': item(life, 'impl State {'),
    'new_state': item(life, 'new_mutex!(State {').split('new_mutex!(')[1],
    'closed_object': item(life, 'struct ClosedObject {'),
    'lifetime': fns(life, 'vm_status_clean', 'vm_status_healthy', 'can_fast_release_last_job',
                    'drop_mappings_already_drained', 'wait_and_claim_close_drain',
                    'finish_unmap_user_ranges', 'hold', 'release_idle_holds'),
    'job_guard': item(life, 'pub(crate) struct VmJobGuard {'),
    'job_drop': item(life, 'impl Drop for VmJobGuard {'),
    'commit_drop': item(life, 'impl Drop for MappingCommit {'),
    'vm': '\n'.join([
        fns(life, 'try_retain_active_jobs', 'retain_job', 'retain_jobs', 'mapping_commit',
            'drop_mappings', 'unmap_user_ranges', 'unmap_user_ranges_now', 'drain_unmaps',
            'drain_mappings', *RETIRED),
        fns(life[life.index('/// See [`VmLifetime::release_idle_holds`].'):], 'release_idle_holds'),
        fns(mmu, 'cached_user_binds', 'unmap_range_commit', 'drop_mappings_before',
            'drop_mappings_filtered')]),
    'submitted': 'if self.has_retired() { self.release_retired(); }' if RETIRED else '',
    'context': fns(mmu, 'hold_if_cached'),
    'inner': fns(mmu, 'downgrade_gpu_cached', 'unmap_gpuva', 'invalidate_or_defer',
                 'flush_deferred_tlbi', 'tlbi_range', 'tlbi_contexts_naming_root',
                 'tlbi_published_contexts', 'tlbi_context_mask').replace('pub(super) fn ', 'fn '),
    'roots': fns(mmu, 'contexts_naming_root'),
    'tagged_root': fns(mmu, 'tagged_root'),
    'steps': fns(mmu, 'sm_step_unmap', 'sm_step_remap'),
    'merge': next(line for line in mmu.splitlines()
                  if line.startswith('const DEFERRED_TLBI_MAX_RANGES')) + '\n' +
        fns(mmu, 'merge_tlbi_ranges'),
    'batch': item(mmu, 'trait UnmapBatch {'),
    'is_no_peer': fns(mmu, 'is_no_peer'),
}
source = re.sub(r'/\* @(\w+) \*/', lambda match: parts[match[1]], fixture)
path = OUT / 'check-cached-binds.rs'
path.write_text(source)
subprocess.run(rustc() + ['--edition=2021', '--test', str(path), '-o', str(path.with_suffix(''))], check=True)
raise SystemExit(subprocess.run([str(path.with_suffix('')), '--test-threads=1']).returncode)
