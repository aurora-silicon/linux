// SPDX-License-Identifier: GPL-2.0-only

//! GPU residency lease, advised-page purging, and idle VM reclaim.

use super::*;

/// Minimum idle time since last submit before a VM is eligible for preserved-BO eviction.
pub(crate) const IDLE_RECLAIM_MS: u64 = 250;
/// Post-restore quiet window suppressing immediate re-eviction after a VM restores displaced BOs.
pub(crate) const RESTORE_BACKOFF_MS: u64 = 2000;

/// Whether both the idle window since `last_submit` and any post-restore backoff since
/// `last_restore` (0 means never restored) have elapsed.
pub(crate) fn idle_timers_elapsed(
    now: u64,
    freq: u64,
    last_submit: u64,
    last_restore: u64,
) -> bool {
    let idle_ticks = freq.saturating_mul(IDLE_RECLAIM_MS) / 1000;
    if now.saturating_sub(last_submit) < idle_ticks {
        return false;
    }
    if last_restore != 0 {
        let backoff_ticks = freq.saturating_mul(RESTORE_BACKOFF_MS) / 1000;
        if now.saturating_sub(last_restore) < backoff_ticks {
            return false;
        }
    }
    true
}

/// Pick the next preserved-BO victim for a remaining scan target of `rem` bytes.
/// Prefers fresh (non-evicted) mappings over stale ones. Within the preferred tier, picks
/// the smallest BO whose resident size satisfies `rem`, falling back to the largest
/// available BO only when no single BO covers `rem`.
pub(crate) fn pick_victim_by_target<T>(
    candidates: impl IntoIterator<Item = (bool, u64, T)>,
    rem: u64,
) -> Option<T> {
    let mut best: Option<(bool, u64, T)> = None;
    for cand in candidates {
        let take = match &best {
            None => true,
            Some((b_fresh, b_bytes, _)) => {
                let (c_fresh, c_bytes, _) = &cand;
                if *c_fresh != *b_fresh {
                    *c_fresh
                } else {
                    let c_covers = *c_bytes >= rem;
                    let b_covers = *b_bytes >= rem;
                    if c_covers != b_covers {
                        c_covers
                    } else if c_covers {
                        *c_bytes < *b_bytes
                    } else {
                        *c_bytes > *b_bytes
                    }
                }
            }
        };
        if take {
            best = Some(cand);
        }
    }
    best.map(|(_, _, item)| item)
}

/// Submitters take a counted lease before examining a queue. The high bit
/// closes entry until the VM lock holder has restored every displaced alias.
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
    /// Enter GPU residency for this VM.
    /// The steady state (`!self.residency.closed()`) is a single lockless atomic increment with
    /// zero VM counter sampling and zero locks. Only on the cold restore path (when idle reclaim
    /// previously displaced mappings) do we check physical headroom, run shortfall reclaim outside
    /// `self.inner` if needed, and repopulate displaced BOs. If repopulation fails, a retry starts
    /// at the first unfinished mapping.
    pub(crate) fn enter_gpu(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
    ) -> Result<Option<GpuLease<'_>>> {
        if self.ledger.capacity == 0 {
            return Ok(None);
        }
        let lease = self.residency.enter(|| self.restore_evicted(ddev))?;
        self.last_submit.store(shim::timer_counter(), Ordering::Relaxed);
        Ok(Some(lease))
    }

    #[inline(never)]
    fn restore_evicted(&self, ddev: &AuroraDrmDevice<kernel::drm::Registered>) -> Result {
        // Compute net displaced unpopulated bytes under a brief VM lock, then drop `self.inner`
        // before running shortfall reclaim so lock order (`candidates -> vm.inner`) is preserved
        // and DONTNEED purges on this VM can make progress.
        let displaced_bytes = {
            let inner = self.inner.lock();
            if !self.residency.closed() {
                return Ok(());
            }
            let mut seen = [0usize; 64];
            let mut seen_n = 0usize;
            let mut bytes = 0u64;
            for (_, m) in inner.mappings.tree.iter() {
                if !m.evicted {
                    continue;
                }
                let Some(bo) = m._bo.as_ref() else { continue };
                let missing = bo.net_unpopulated_bytes();
                if missing == 0 {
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
                bytes = bytes.saturating_add(missing);
            }
            bytes
        };

        if displaced_bytes > 0 {
            ddev.registration_data_with(|reg| {
                let reserve = reg.ledger.client_headroom_reserve(&self.file_mem, displaced_bytes);
                let adm = reg.ledger.headroom_admission(
                    displaced_bytes,
                    reserve,
                    shim::mem_headroom,
                );
                if adm.shortfall > 0 && reg.ledger.has_reclaimable_activity() {
                    reg.idle.reclaim_shortfall(reg, Some(self.uid), adm);
                }
            });
        }

        let dev: &Device<Bound> = ddev.as_ref().as_ref();
        let mut inner = self.inner.lock();
        if !self.residency.closed() {
            return Ok(());
        }
        let VmInner { pt, mappings, binding, .. } = &mut *inner;
        let asid = binding.asid();
        let mut restored_any = false;
        let note_progress = |restored| {
            if restored {
                self.last_restore
                    .store(shim::timer_counter().max(1), Ordering::Relaxed);
            }
        };
        for (&va, m) in mappings.tree.iter_mut() {
            if !m.evicted { continue; }
            let Some(bo) = m._bo.as_ref() else {
                note_progress(restored_any);
                return Err(EIO);
            };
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
                Err(e) => {
                    let (bounded, gfp) = shim::gem_reclaim_state(bo.as_raw());
                    self.ledger.record_restore_failure(
                        bo.size() as u64,
                        self.id,
                        bounded,
                        gfp,
                        e,
                    );
                    // Preserve partial progress across a failed restore attempt.
                    note_progress(restored_any);
                    return Err(e);
                }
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
            restored_any = true;
        }
        note_progress(restored_any);
        self.residency.reopen();
        Ok(())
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
        idle_timers_elapsed(
            shim::timer_counter(),
            shim::timer_freq(),
            self.last_submit.load(Ordering::Relaxed),
            self.last_restore.load(Ordering::Relaxed),
        )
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

    /// Count reclaimable pages on this VM for the OS shrinker without allocating, blocking,
    /// or mutating state: DONTNEED objects and spare PT pages on any healthy VM, plus idle
    /// preserved private objects on idle VMs when `include_preserved` is true (swap available).
    pub(crate) fn reclaim_idle_count(
        &self,
        min_bytes: usize,
        include_preserved: bool,
        drained: impl FnOnce(u32) -> bool,
    ) -> u64 {
        if self.is_faulted()
            || self.user_released.load(Ordering::Acquire)
            || self.quarantined.load(Ordering::Acquire)
        {
            return 0;
        }
        let Some(inner) = self.inner.try_lock() else { return 0 };
        let idle = include_preserved && self.idle_reclaim_eligible(drained);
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
            let rem = target.saturating_sub(bo_freed.saturating_add(spare_freed));
            if rem == 0 {
                break;
            }
            // Prefer fresh mappings over already-evicted aliases; within a tier, pick the
            // smallest BO covering `rem` (falling back to the largest BO only if none covers
            // `rem`) so a small scan does not unnecessarily evict a multi-GiB BO.
            let Some(bo) = pick_victim_by_target(
                mappings.tree.iter().filter_map(|(_, m)| {
                    let bo = m._bo.as_ref()?;
                    let ptr = core::ptr::from_ref(&**bo) as usize;
                    (bo.size() >= min_bytes
                        && bo.reclaimable(self.uid)
                        && !skipped[..skipped_n].contains(&ptr))
                        .then_some((!m.evicted, bo.resident_bytes(), bo))
                }),
                rem,
            ) else {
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
