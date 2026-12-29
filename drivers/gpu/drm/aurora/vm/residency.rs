// SPDX-License-Identifier: GPL-2.0-only

//! GPU residency lease, advised-page purging, and idle VM reclaim.

use super::*;

/// Submitters take a counted lease before examining a queue. The high bit
/// closes entry until the VM lock holder has restored every displaced alias
/// and the VM has an ASID.
/// One atomic modification order covers entry, idle selection and reopening.
pub(crate) struct Residency(pub(super) AtomicU32);

const RESTORE: u32 = 1 << 31;

pub(crate) struct GpuLease<'a>(&'a Residency);

impl Drop for GpuLease<'_> {
    fn drop(&mut self) { self.0.0.fetch_sub(1, Ordering::Release); }
}

impl Residency {
    pub(crate) const fn new() -> Self { Self(AtomicU32::new(0)) }

    /// Serialized by the VM lock. A previous scan can leave the gate shut
    /// with no submitters. Only the scan that closed it may undo that close.
    pub(crate) fn close_idle(&self) -> Option<bool> {
        match self.0.compare_exchange(0, RESTORE, Ordering::AcqRel, Ordering::Acquire) {
            Ok(_) => Some(true),
            Err(RESTORE) => Some(false),
            Err(_) => None,
        }
    }

    pub(crate) fn closed(&self) -> bool { self.0.load(Ordering::Acquire) & RESTORE != 0 }

    pub(crate) fn note_evicted(&self) { self.0.fetch_or(RESTORE, Ordering::Release); }

    pub(crate) fn reopen(&self) { self.0.fetch_and(!RESTORE, Ordering::Release); }

    /// End an idle scan. The gate stays shut when any PTE was displaced, even if
    /// no page was freed: only the next submitter's restore repairs those PTEs.
    pub(crate) fn finish_idle(&self, newly_closed: bool, displaced: bool) {
        if newly_closed && !displaced { self.reopen(); }
    }

    pub(crate) fn enter(&self, slow: impl FnOnce() -> Result) -> Result<GpuLease<'_>> {
        // There can be at most one holder per running task, below PID_MAX_LIMIT.
        let old = self.0.fetch_add(1, Ordering::Acquire);
        let lease = GpuLease(self);
        if old & RESTORE != 0 { slow()?; }
        Ok(lease)
    }
}

impl Vm {
    /// The steady state needs no VM or device lock. If repopulation fails
    /// (e.g. memory pressure), a retry starts at the first unfinished mapping.
    /// A VM without an ASID takes one from `asids`, or fails with `ENOLINK` if there are none.
    pub(crate) fn enter_gpu(
        &self, dev: &Device<Bound>, asids: Option<&dyn AsidSource>,
    ) -> Result<Option<GpuLease<'_>>> {
        if self.ledger.capacity == 0 { return Ok(None); }
        let lease = self.residency.enter(|| {
            let mut inner = self.inner.lock();
            if self.residency.closed() && inner.binding.asid() == 0 {
                drop(inner);
                self.wait_asid(asids.ok_or(ENOLINK)?)?;
                /* The lease held here keeps the VM from lending it (`Residency::close_idle`). */
                inner = self.inner.lock();
            }
            if !self.residency.closed() { return Ok(()); }
            let VmInner { pt, mappings, binding, .. } = &mut *inner;
            let asid = binding.asid();
            for (&va, m) in mappings.tree.iter_mut() {
                if !m.evicted { continue; }
                let bo = m._bo.as_ref().ok_or(EIO)?;
                /* Purged DONTNEED objects have no contents to restore; keep them
                 * displaced on scratch until userspace unbinds them. A concurrent
                 * out-of-lock purge holding `dma_resv` may finish while we wait in
                 * `bo_pages`, which then returns `EINVAL` with `is_purged()` set. */
                if bo.is_purged() { continue; }
                let pages = match bo.restore(|| {
                    gem::bo_pages(bo, dev, m.bo_offset, m.size, m.single_page)
                }) {
                    Ok(pages) => pages,
                    Err(e) if e == EINVAL && bo.is_purged() => continue,
                    Err(e) => return Err(e),
                };
                let mut stream = pages.stream();
                pt.clear_range(va, m.size);
                if pt.take_need_full_tlbi() {
                    self.tlbi_bound(asid);
                } else {
                    self.tlbi_range_or_dsb(asid, va, m.size);
                }
                if m.single_page {
                    let page = stream.page(0);
                    pt.write_user_with_cont(va, m.size, m.prot, false, |_| page);
                } else {
                    pt.write_user_with_cont(va, m.size, m.prot, m.allow_cont, |i| stream.page(i));
                }
                if pt.take_need_full_tlbi() {
                    self.tlbi_bound(asid);
                } else {
                    self.tlbi_range_or_dsb(asid, va, m.size);
                }
                self.ledger.restored.fetch_add(m.size, Ordering::Relaxed);
                m.evicted = false;
            }
            self.residency.reopen();
            Ok(())
        })?;
        self.last_submit.store(shim::timer_counter(), Ordering::Relaxed);
        Ok(Some(lease))
    }

    /// Binds this VM to a free ASID, or to that of an idle VM. While no VM can lend one, waits as
    /// long as `asids` allows, then fails with `ENOSPC`.
    #[inline(never)]
    fn wait_asid(&self, asids: &dyn AsidSource) -> Result {
        let process = asids.process();
        let wait_ns = u64::from(asids.wait_ms()) * 1_000_000;
        let deadline = crate::fence::now_ns().saturating_add(wait_ns);
        /* The claim of an ASID that another VM of the process gave back for this one. */
        let mut claim = None;
        let mut waiter = None;
        loop {
            let own_only = match self.bind_asid(&process, &mut claim, asids.pick_state()) {
                Err(e) if e == ENOSPC => false,
                Err(e) if e == EDQUOT => true,
                bound => return bound,
            };
            /* VMs of other processes cannot help one that is at its share. */
            if own_only {
                waiter = None;
            } else if waiter.is_none() {
                waiter = Some(AsidWaiter::new(&self.uat.asid_waiters));
            }
            let high = self.high_queues.load(Ordering::Acquire) != 0;
            if let Some(lent) = asids.lend(&AsidAsk { process: &process, high, own_only }) {
                if lent.is_of(&process) { claim = Some(lent); }
                continue;
            }
            asids.check()?;
            if self.is_faulted() { return Err(EIO); }
            if crate::fence::now_ns() >= deadline { return Err(ENOSPC); }
            if kernel::current!().signal_pending() { return Err(ERESTARTSYS); }
            fsleep(Delta::from_micros(500));
        }
    }

    /// Whether the next submit should let this VM drain first (`yield_asid`).
    #[inline]
    pub(crate) fn asid_turn_over(&self) -> bool {
        self.uat.asid_waiters.load(Ordering::Relaxed) != 0
            && self.asid() != 0
            && self.high_queues.load(Ordering::Acquire) == 0
            && crate::fence::now_ns().saturating_sub(self.asid_since.load(Ordering::Relaxed))
                >= ASID_TURN_NS
    }

    /// Holds a submit back while others wait for an ASID. A VM that keeps work queued is never
    /// idle, so it could not lend its own. Ends once it has, or nobody waits. The caller holds no
    /// lock or lease that would keep the VM from lending.
    #[inline(never)]
    pub(crate) fn yield_asid(&self, asids: &dyn AsidSource) -> Result {
        let wait_ns = u64::from(asids.wait_ms()) * 1_000_000;
        let deadline = crate::fence::now_ns().saturating_add(wait_ns);
        while self.uat.asid_waiters.load(Ordering::Relaxed) != 0
            && self.asid() != 0
            && !self.is_faulted()
            && crate::fence::now_ns() < deadline
            /* Let KICK attach failed fences to out_syncs if the GPU stopped. */
            && asids.check().is_ok()
        {
            if kernel::current!().signal_pending() { return Err(ERESTARTSYS); }
            fsleep(Delta::from_micros(500));
        }
        self.asid_since.store(crate::fence::now_ns(), Ordering::Relaxed);
        Ok(())
    }

    fn bind_asid(
        &self, process: &Process, claim: &mut Option<QuotaClaim>, pick: (u64, u64),
    ) -> Result {
        let mut inner = self.inner.lock();
        let VmInner { pt, binding, binding_claim, .. } = &mut *inner;
        binding.bind(|| self.take_asid(pt, binding_claim, process, claim, pick))?;
        Ok(())
    }

    /// The order in which idle VMs lend their ASID: those without a HIGH queue first, then the one
    /// that submitted longest ago. `None` if this VM has none. No two VMs have the same `uid`.
    pub(crate) fn lend_order(&self) -> Option<(bool, u64, u64)> {
        let high = self.high_queues.load(Ordering::Acquire) != 0;
        (self.asid() != 0).then(|| (high, self.last_submit.load(Ordering::Relaxed), self.uid))
    }

    /// Gives this VM's ASID back for `ask`, if it may take it and the VM is idle, and returns the
    /// claim on it. `drained` tells whether the given number of queues is attached and none has
    /// work, `pick` is `Firmware::asid_pick_state`. The VM is left closed, so that its next submit
    /// takes an ASID again (`enter_gpu`).
    pub(crate) fn lend_asid(
        &self, ask: &AsidAsk<'_>, pick: impl FnOnce() -> (u64, u64),
        drained: impl FnOnce(u32) -> bool,
    ) -> Option<QuotaClaim> {
        let mut inner = self.inner.try_lock()?;
        let own = inner.binding_claim.as_ref().is_some_and(|claim| claim.is_of(ask.process));
        let high = self.high_queues.load(Ordering::Acquire) != 0;
        if inner.binding.asid() == 0 || !ask.may_take(own, high) { return None; }
        let newly_closed = self.residency.close_idle()?;
        /* A queue that goes notes the fence, then a quarantine, and leaves the count last
         * (`Queue::drop`). In the opposite order, what this reads is never older than the count,
         * and a queue still in the count has to be in `drained`'s list too. */
        let attached = self.active_queues.load(Ordering::Acquire);
        let idle = drained(attached)
            && !self.is_faulted()
            && !self.user_released.load(Ordering::Acquire)
            && !self.quarantined.load(Ordering::Acquire);
        let fence = self.asid_fence.load(Ordering::Acquire);
        let (witnessed, names) = pick();
        let lent = idle && inner.binding.unbind(|asid| {
            fence <= witnessed && names & (1u64 << asid) == 0 && self.uat.free_asid(asid, fence)
        }).is_some();
        if !lent {
            if newly_closed { self.residency.reopen(); }
            return None;
        }
        inner.pt.live_asid = 0;
        self.asid.store(0, Ordering::Release);
        inner.binding_claim.take()
    }

    /// Discard the backing of private BOs userspace advised DONTNEED in this VM,
    /// even while the VM is active. Userspace guarantees no pending or future GPU
    /// references to a DONTNEED object until WILLNEED reports it retained.
    ///
    /// Releases `self.inner` before running `drm_gem_shmem_purge_locked` (which unmaps
    /// CPU VMAs, unmaps scatterlists, and truncates shmem pages) and re-acquires with
    /// `try_lock` per victim so active submits and binds never stall behind shrinker I/O.
    /// When `reaper` is provided (direct reclaim), temporary `ARef<AuroraBo>` drops after
    /// releasing `self.inner` are deferred to the reaper work item without allocating.
    pub(crate) fn purge_advised_pages(&self, target: u64, reaper: Option<&TsReaper>) -> u64 {
        if target == 0 {
            return 0;
        }
        let mut spare_freed = 0u64;
        let mut bo_freed = 0u64;
        let mut skipped: [*const AuroraBo; 8] = [core::ptr::null(); 8];
        let mut skipped_len = 0usize;
        let mut drained_spares = false;

        for _ in 0..64 {
            if bo_freed.saturating_add(spare_freed) >= target
                || self.is_faulted()
                || self.user_released.load(Ordering::Acquire)
                || self.quarantined.load(Ordering::Acquire)
            {
                break;
            }
            let bo_slot = match reaper {
                Some(r) => match r.try_reserve_bo() {
                    Some(slot) => Some(slot),
                    None => break,
                },
                None => None,
            };

            let mut spare_batch = [(core::ptr::null_mut(), 0u64); 8];
            let mut spare_n = 0usize;
            let mut victim_hold: Option<gem::PurgeHold> = None;
            let mut stop_after_spares = false;

            {
                let Some(mut inner) = self.inner.try_lock() else {
                    break;
                };
                if !drained_spares {
                    while spare_n < spare_batch.len() {
                        let Some(pair) = inner.pt.pop_spare() else {
                            drained_spares = true;
                            break;
                        };
                        spare_batch[spare_n] = pair;
                        spare_n += 1;
                    }
                }
                let projected = bo_freed
                    .saturating_add(spare_freed)
                    .saturating_add((spare_n as u64).saturating_mul(PAGE_SIZE as u64));
                if projected < target {
                    let VmInner { pt, mappings, binding, .. } = &mut *inner;
                    let asid = binding.asid();
                    loop {
                        let Some(bo) = mappings
                            .tree
                            .iter()
                            .filter_map(|(_, m)| {
                                let bo = m._bo.as_ref()?;
                                let ptr: *const AuroraBo = &**bo;
                                if skipped[..skipped_len].contains(&ptr) {
                                    return None;
                                }
                                (!m.evicted && bo.purge_candidate(self.uid)).then_some(bo)
                            })
                            .max_by_key(|bo| bo.size())
                            .cloned()
                        else {
                            stop_after_spares = true;
                            break;
                        };
                        match gem::PurgeHold::try_begin(bo) {
                            Ok(hold) => {
                                let target_bo = hold.bo();
                                mappings.displace(
                                    pt,
                                    self.scratch_page_dma,
                                    |m| {
                                        m._bo
                                            .as_ref()
                                            .is_some_and(|b| core::ptr::eq(&**b, target_bo))
                                    },
                                    || {
                                        if asid != 0 {
                                            self.tlbi_bound(asid);
                                        } else {
                                            shim::dsb_sy();
                                        }
                                    },
                                );
                                self.ts_vmaps_gen.fetch_add(1, Ordering::AcqRel);
                                victim_hold = Some(hold);
                                break;
                            }
                            Err((bo, _)) => {
                                let ptr: *const AuroraBo = &*bo;
                                /* `inner` is still held, so `mappings` keeps refcount >= 1. */
                                drop(bo);
                                if skipped_len < skipped.len() {
                                    skipped[skipped_len] = ptr;
                                    skipped_len += 1;
                                } else {
                                    stop_after_spares = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }

            for &(cpu, dma) in &spare_batch[..spare_n] {
                if !cpu.is_null() {
                    shim::dma_free(self.raw_dev, PAGE_SIZE, cpu, dma);
                    spare_freed = spare_freed.saturating_add(PAGE_SIZE as u64);
                }
            }

            if let Some(hold) = victim_hold {
                let bo_ptr: *const AuroraBo = hold.bo();
                // SAFETY: All GPU aliases of `hold.bo()` were displaced to scratch and
                // TLB-invalidated under `self.inner` above, and `hold` owns `dma_resv`.
                let (bo, res) = unsafe { hold.finish(|| self.residency.note_evicted()) };
                match bo_slot {
                    Some(slot) => slot.defer(bo),
                    None => drop(bo),
                }
                match res {
                    Ok(n) => {
                        bo_freed = bo_freed.saturating_add(n);
                        self.ledger.reclaimed.fetch_add(n, Ordering::Relaxed);
                    }
                    Err(gem::PurgeOutcome::Busy | gem::PurgeOutcome::DisplacedNotPurged) => {
                        if skipped_len < skipped.len() {
                            skipped[skipped_len] = bo_ptr;
                            skipped_len += 1;
                        } else {
                            break;
                        }
                    }
                }
            } else if stop_after_spares && drained_spares {
                break;
            }
        }
        bo_freed.saturating_add(spare_freed)
    }

    pub(super) fn idle_reclaim_eligible(&self, drained: impl FnOnce(u32) -> bool) -> bool {
        let attached = self.active_queues.load(Ordering::Acquire);
        // Ignore gaps between adjacent frames or inference submissions.
        const IDLE_MS: u64 = 250;
        let elapsed = shim::timer_counter()
            .saturating_sub(self.last_submit.load(Ordering::Relaxed));
        elapsed >= shim::timer_freq() * IDLE_MS / 1000
            && drained(attached)
            && (!self.spec.is_classic() || classic_render_drained(
                &self.classic_render_prep, &self.classic_render_pipe, |st| {
                    st.stamp_slot.in_flight() == 0 && st.fw.is_healthy() && !st.fw.stopped()
                        && Self::classic_render_idle(st)
                },
            ))
            && !self.is_faulted()
            && !self.user_released.load(Ordering::Acquire)
            && !self.quarantined.load(Ordering::Acquire)
    }

    /// Count reclaimable pages on this VM for the OS shrinker without allocating or blocking:
    /// DONTNEED objects on any healthy VM plus idle private objects on idle VMs.
    pub(crate) fn reclaim_idle_count(
        &self,
        min_bytes: usize,
        drained: impl FnOnce(u32) -> bool,
    ) -> u64 {
        if self.is_faulted()
            || self.user_released.load(Ordering::Acquire)
            || self.quarantined.load(Ordering::Acquire)
        {
            return 0;
        }
        let Some(inner) = self.inner.try_lock() else { return 0 };
        let idle = self.idle_reclaim_eligible(drained);
        let mut seen = [0usize; 64];
        let mut seen_n = 0usize;
        let mut bytes = (inner.pt.spare_pages() as u64).saturating_mul(PAGE_SIZE as u64);
        for (_, m) in inner.mappings.tree.iter() {
            let Some(bo) = m._bo.as_ref() else { continue };
            let eligible = (!m.evicted && bo.purge_candidate(self.uid))
                || (idle && bo.size() >= min_bytes && bo.reclaimable(self.uid));
            if !eligible {
                continue;
            }
            let ptr = core::ptr::from_ref(&**bo) as usize;
            if seen[..seen_n].contains(&ptr) {
                continue;
            }
            if seen_n < seen.len() {
                seen[seen_n] = ptr;
                seen_n += 1;
            }
            bytes = bytes.saturating_add(bo.resident_bytes());
        }
        bytes / PAGE_SIZE as u64
    }

    /// Revoke reclaimable objects on this idle VM until `target` bytes are freed (or bounded
    /// per-VM cap reached). Leave scratch PTEs so overlapping unmaps cannot free a page table
    /// needed on the next kick, and pre-check `idle_releasable` so pinned objects (e.g. cached
    /// `TsVmap` BOs) are never pointlessly displaced.
    pub(crate) fn reclaim_idle(
        &self,
        target: u64,
        min_bytes: usize,
        drained: impl FnOnce(u32) -> bool,
    ) -> u64 {
        if target == 0 {
            return 0;
        }
        let Some(mut inner) = self.inner.try_lock() else { return 0 };
        let Some(newly_closed) = self.residency.close_idle() else { return 0 };
        let abort = || {
            if newly_closed { self.residency.reopen(); }
            0
        };
        if !self.idle_reclaim_eligible(drained) {
            return abort();
        }

        let VmInner { pt, mappings, binding, .. } = &mut *inner;
        let asid = binding.asid();
        let spare_freed = (pt.drain_spare() as u64).saturating_mul(PAGE_SIZE as u64);
        const MAX_VICTIMS_PER_VM: usize = 64;
        let mut skipped = [0usize; 8];
        let mut skipped_n = 0usize;
        let mut bo_freed = 0u64;
        let mut displaced = false;

        for _ in 0..MAX_VICTIMS_PER_VM {
            if bo_freed.saturating_add(spare_freed) >= target {
                break;
            }
            // Prefer a fresh victim over retrying one whose SG lease was busy.
            // Aliases can be partially restored or rebound between scans.
            let Some((_, bo)) = mappings.tree.iter().filter_map(|(_, m)| {
                let bo = m._bo.as_ref()?;
                let ptr = core::ptr::from_ref(&**bo) as usize;
                (bo.size() >= min_bytes
                    && bo.reclaimable(self.uid)
                    && !skipped[..skipped_n].contains(&ptr))
                    .then_some((!m.evicted, bo))
            }).max_by_key(|(fresh, bo)| (*fresh, bo.size())) else {
                break;
            };
            let bo = bo.clone();
            let ptr = core::ptr::from_ref(&*bo) as usize;
            if !gem::idle_releasable(&bo) {
                if skipped_n < skipped.len() {
                    skipped[skipped_n] = ptr;
                    skipped_n += 1;
                    continue;
                }
                break;
            }
            displaced = true;
            mappings.displace(pt, self.scratch_page_dma,
                |m| m._bo.as_ref().is_some_and(|b| core::ptr::eq(&**b, &*bo)),
                || if asid != 0 { self.tlbi_bound(asid); } else { shim::dsb_sy(); },
            );
            self.ts_vmaps_gen.fetch_add(1, Ordering::AcqRel);
            // SAFETY: No other VM can bind this private object. All aliases have
            // been invalidated, and the VM lock excludes bind and restoration.
            let freed = unsafe { gem::release_idle(&bo) };
            self.ledger.reclaimed.fetch_add(freed, Ordering::Relaxed);
            bo_freed = bo_freed.saturating_add(freed);
            if freed == 0 {
                if skipped_n < skipped.len() {
                    skipped[skipped_n] = ptr;
                    skipped_n += 1;
                } else {
                    break;
                }
            }
        }
        self.residency.finish_idle(newly_closed, displaced);
        bo_freed.saturating_add(spare_freed)
    }
}
