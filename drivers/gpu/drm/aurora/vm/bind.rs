// SPDX-License-Identifier: GPL-2.0-only

//! VM_BIND validation, batched mapping/unmapping, 2 MiB PTE_CONT paths, and eviction.

use super::*;

impl Vm {
    #[inline]
    fn check_user_reachable(&self) -> Result {
        if self.user_released.load(Ordering::Acquire) {
            return Err(ENOENT);
        }
        Ok(())
    }

    pub(crate) fn evict_user_mappings_to_scratch(&self) {
        let rw = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let cached = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let mut evicted_ts: [Option<Arc<TsVmap>>; MAX_TS_VMAPS] = [const { None }; MAX_TS_VMAPS];
        let (evicted, evicted_bo_counts, asid) = {
            let mut g = self.inner.lock();
            let (old, old_bo_counts) = g.mappings.take_all();
            self.alias_epoch.fetch_add(1, Ordering::AcqRel);
            self.alias_active.store(false, Ordering::Release);
            {
                let mut cache = self.ts_vmaps.lock();
                self.ts_vmaps_gen.fetch_add(1, Ordering::AcqRel);
                cache.clear_into(&mut evicted_ts);
            }
            let asid = g.binding.asid();
            let mut downgraded = false;
            for (&va, m) in old.iter() {
                if m.prot & cached != 0 {
                    g.pt.reprot_user(va, m.size, m.prot & !cached);
                    downgraded = true;
                }
            }
            if downgraded {
                self.tlbi_bound(asid);
                if asid == 0 {
                    shim::dsb_sy();
                }
                let _ = g.pt.take_need_full_tlbi();
            }
            let scratch = self.scratch_page_dma;
            for (&va, m) in old.iter() {
                g.pt.write_user_with_cont(va, m.size, rw, false, |_| scratch);
            }
            if !old.is_empty() {
                let _ = g.pt.take_need_full_tlbi();
            }
            (old, old_bo_counts, asid)
        };
        drop(evicted_ts);
        drop(evicted_bo_counts);
        if !evicted.is_empty() {
            self.tlbi_bound(asid);
            drop(evicted);
        }
    }

    #[inline]
    pub(crate) fn va_overlaps_reserved(
        spec: &ChipSpec, kstart: u64, kend: u64, va: u64, end: u64,
    ) -> bool {
        if va < kend && end > kstart {
            return true;
        }
        if !spec.is_m5_family() && va < DEFAULT_KERNEL_HOLE_END && end > DEFAULT_KERNEL_HOLE_START {
            return true;
        }
        if !spec.is_classic_or_tier3()
            && va < target_arena_end(spec.is_m5_family(), spec.is_g17p_silicon())
            && end > SKSM_COMPACT_RESV_START
        {
            return true;
        }
        if spec.is_m5_family()
            && ((va < M5_COMP_RESV_END && end > M5_COMP_RESV_START)
                || (va < M5_REND_RESV_END && end > M5_REND_RESV_START)
                || (va < M5_CANONICAL_RESV_END && end > M5_CANONICAL_RESV_START))
        {
            return true;
        }
        false
    }

    #[inline]
    pub(crate) fn validate_user_prot(prot: u32, require_access: bool) -> Result {
        if (prot & !VALID_VM_PROT) != 0 {
            return Err(EINVAL);
        }
        if require_access
            && (prot
                & (uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
                    | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE))
                == 0
        {
            return Err(EINVAL);
        }
        Ok(())
    }

    #[inline]
    fn validate_va(&self, va: u64, size: u64) -> Result {
        let mask = (PAGE_SIZE as u64) - 1;
        if size == 0 || (va & mask) != 0 || (size & mask) != 0 {
            return Err(EINVAL);
        }
        let end = va.checked_add(size).ok_or(EINVAL)?;
        if va < self.spec.vm_start || end > self.spec.vm_end {
            return Err(EINVAL);
        }
        if Self::va_overlaps_reserved(self.spec, self.kernel_start, self.kernel_end, va, end) {
            return Err(EINVAL);
        }
        Ok(())
    }

    #[inline]
    pub(super) fn free_reclaimed_l3(&self, freed: &mut KVec<(*mut u8, u64)>) {
        for &(cpu, dma) in freed.iter() {
            shim::dma_free(self.raw_dev, PAGE_SIZE, cpu, dma);
        }
        freed.clear();
    }

    #[inline]
    fn validate_bo_prot(bo: &AuroraBo, prot: u32) -> Result {
        if (bo.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_USERPTR_RO) != 0
            && (prot & uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE) != 0
        {
            return Err(EACCES);
        }
        Ok(())
    }

    #[inline]
    fn effective_bo_prot(bo: &AuroraBo, prot: u32) -> u32 {
        if (bo.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE) == 0
            || bo.userptr.is_some()
        {
            prot & !uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED
        } else {
            prot
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn bind_bo(
        &self, bound_dev: &Device<Bound>, bo: &ARef<AuroraBo>, va: u64, bo_offset: u64, size: u64,
        prot: u32, single_page: bool,
    ) -> Result {
        let op = uapi::drm_aurora_vm_bind_op {
            op: if single_page {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE
            } else {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP
            },
            prot,
            bo_offset,
            va,
            size,
            ..Default::default()
        };
        /* Whole-BO BIND_ON_CREATE mappings own their VA until whole-BO unbind, so 2 MiB
         * PTE_CONT groups are never split by sparse partial-tile rebinds. */
        self.bind_batch_inner(bound_dev, &[(op, Some(bo.clone()))], !single_page)
    }

    pub(crate) fn bind_batch(
        &self,
        bound_dev: &Device<Bound>,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    ) -> Result {
        /* Explicit VM_BIND ioctls back sparse buffers and images whose sub-ranges may be
         * rebound independently while sibling tiles are active on the GPU. Emit 16 KiB PTEs
         * so partial tile rebinds never trigger a live PTE_CONT BBM split. */
        self.bind_batch_inner(bound_dev, ops, false)
    }

    #[inline(never)]
    fn bind_batch_inner(
        &self,
        bound_dev: &Device<Bound>,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
        allow_cont: bool,
    ) -> Result {
        if ops.is_empty() {
            return Ok(());
        }
        let trace = shim::trace_vm_bind_enabled();
        const STACK_OPS: usize = 8;
        let mut stack: [Option<gem::BoPages<'_>>; STACK_OPS] = core::array::from_fn(|_| None);
        let mut heap: KVVec<Option<gem::BoPages<'_>>> = KVVec::new();
        let pages = if ops.len() <= STACK_OPS {
            stack.get_mut(..ops.len()).ok_or(EINVAL)?
        } else {
            heap.reserve(ops.len(), GFP_KERNEL)?;
            for _ in 0..ops.len() {
                heap.push(None, GFP_KERNEL)?;
            }
            &mut heap[..]
        };
        for ((op, bo_opt), slot) in ops.iter().zip(pages.iter_mut()) {
            self.validate_va(op.va, op.size)?;
            *slot = match op.op {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP
                | uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE => {
                    let single_page = op.op
                        == uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE;
                    Self::validate_user_prot(op.prot, true)?;
                    let bo = bo_opt.as_ref().ok_or(EINVAL)?;
                    Self::validate_bo_prot(bo, op.prot)?;
                    Some(gem::bo_pages(bo, bound_dev, op.bo_offset, op.size, single_page)?)
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO
                | uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SCRATCH
                | uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP => {
                    Self::validate_user_prot(op.prot, false)?;
                    None
                }
                _ => return Err(EINVAL),
            };
        }

        let total_pages = ops.iter().fold(0u64, |n, (op, _)| {
            n.saturating_add(op.size / PAGE_SIZE as u64)
        });
        let stage = |phase: u8, value: u64, res: Option<&Result>| {
            if trace {
                let err = res.and_then(|r| r.as_ref().err()).map_or(0, |e| e.to_errno());
                shim::trace_vm_bind(phase, ops.len() as u32, total_pages, value, err);
            }
        };
        stage(2, total_pages.saturating_mul(PAGE_SIZE as u64), None);

        let zero_pte = encode_user_pte(
            self.uat.zero_page_dma,
            uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ,
        );
        let scratch_pte = encode_user_pte(
            self.scratch_page_dma,
            uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
                | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE,
        );
        let batch = ops.len() > 1;
        let has_unmap = ops.iter().any(|(op, _)| {
            op.op == uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP
        });
        let map_ops = ops.iter().fold(0usize, |n, (op, _)| {
            n + usize::from(matches!(
                op.op,
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP
                    | uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE
            ))
        });

        let mut dropped: KVVec<ARef<AuroraBo>> = KVVec::new();
        if batch {
            dropped.reserve(ops.len().saturating_add(map_ops), GFP_KERNEL)?;
        }
        let mut prep_nodes: KVec<MapNode> = KVec::new();
        let mut prep_bo_nodes: KVec<BoCountNode> = KVec::new();
        let mut pt_prealloc = PtPrealloc::new(self.raw_dev, true, true);
        let mut evicted_ts: [Option<Arc<TsVmap>>; MAX_TS_VMAPS] = [const { None }; MAX_TS_VMAPS];
        let mut attempt = 0u32;

        let (res, mut freed_l3, deferred_tlbi) = loop {
            let mut need_dropped = 0usize;
            let mut need_inserts = 0usize;
            let mut need_nodes = 0usize;
            let mut need_bo_nodes = 0usize;
            let mut need_pt = PtAllocNeed::default();
            let mut need_alloc = false;

            let outcome = {
                let mut g = self.inner.lock();
                if attempt == 0 {
                    stage(3, 0, None);
                }
                if let Err(e) = self.check_user_reachable() {
                    Some((Err(e), KVec::new(), None))
                } else {
                    let mut removable = 0usize;
                    let mut any_cached = false;
                    let mut seen_l1 = 0u64;
                    let mut seen_const = [false; 2];
                    let mut inspect_res = Ok(());

                    for (op, _) in ops {
                        let (ov, ov_cached) = g.mappings.count_overlapping_cached(op.va, op.size);
                        removable = removable.saturating_add(ov);
                        any_cached |= ov_cached;
                        inspect_res = match op.op {
                            uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP => {
                                g.pt.inspect_reclaim(op.va, op.size, &mut need_pt);
                                g.pt.inspect_prepare_clear(
                                    op.va,
                                    op.size,
                                    batch,
                                    &mut seen_l1,
                                    &mut need_pt,
                                )
                            }
                            uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO => {
                                g.pt.inspect_prepare_const(
                                    op.va,
                                    op.size,
                                    CONST_ZERO,
                                    zero_pte,
                                    &mut seen_l1,
                                    &mut seen_const,
                                    &mut need_pt,
                                )
                            }
                            uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SCRATCH => {
                                g.pt.inspect_prepare_const(
                                    op.va,
                                    op.size,
                                    CONST_SCRATCH,
                                    scratch_pte,
                                    &mut seen_l1,
                                    &mut seen_const,
                                    &mut need_pt,
                                )
                            }
                            _ => g.pt.inspect_prepare(
                                op.va,
                                op.size,
                                true,
                                &mut seen_l1,
                                &mut need_pt,
                            ),
                        };
                        if inspect_res.is_err() {
                            break;
                        }
                    }

                    if let Err(e) = inspect_res {
                        Some((Err(e), KVec::new(), None))
                    } else {
                        /* Prepared tables can also be reclaimed on UNMAP or error rollback. */
                        need_pt.freed_pt = need_pt.freed_pt.saturating_add(need_pt.pages);
                        let inserts = ops.len().saturating_add(map_ops);
                        need_inserts = inserts;
                        let later = if batch { inserts } else { 0 };
                        need_dropped = removable.saturating_add(later);

                        /* Reuse cached spares on attempt 0; on retry ignore shared spares so
                         * concurrent spare drains cannot cause livelock. */
                        let shared_nodes = if attempt == 0 {
                            g.mappings.spare_len()
                        } else {
                            0
                        };
                        let shared_bo_nodes = if attempt == 0 {
                            g.mappings.bo_spare_len()
                        } else {
                            0
                        };
                        let shared_pages = if attempt == 0 {
                            g.pt.spare_pages()
                        } else {
                            0
                        };
                        need_nodes = inserts.saturating_sub(shared_nodes);
                        need_bo_nodes = map_ops.saturating_sub(shared_bo_nodes);
                        let need_pre_pages = need_pt.pages.saturating_sub(shared_pages);

                        let have_freed_cap = g
                            .pt
                            .freed_pt_capacity()
                            .max(pt_prealloc.freed_pt_capacity());
                        if dropped.capacity() < need_dropped
                            || prep_nodes.len() < need_nodes
                            || prep_bo_nodes.len() < need_bo_nodes
                            || pt_prealloc.pages_len() < need_pre_pages
                            || pt_prealloc.l2_indices_len() < need_pt.l2_indices
                            || have_freed_cap < need_pt.freed_pt
                        {
                            need_pt.pages = need_pre_pages;
                            need_alloc = true;
                            None
                        } else {
                            g.pt.attach_freed_pt_buf(&mut pt_prealloc.freed_pt);
                            g.pt.trace_clean = trace;
                            let (res, has_pending_unmap_tlbi) = self.apply_batch(
                                &mut g,
                                ops,
                                pages,
                                any_cached,
                                allow_cont,
                                zero_pte,
                                scratch_pte,
                                &mut dropped,
                                &mut prep_nodes,
                                &mut prep_bo_nodes,
                                &mut pt_prealloc,
                                &stage,
                            );
                            g.pt.trace_clean = false;
                            g.mappings.absorb_spare(&mut prep_nodes, &mut prep_bo_nodes);
                            g.mappings.trim();
                            if res.is_ok() {
                                self.evict_ts_vmaps_locked(ops, &dropped, &mut evicted_ts);
                            }
                            let reclaimed_l2 =
                                reclaim_bind_batch_pt_noalloc(&mut g.pt, ops, res.is_err());
                            stage(6, 0, None);
                            let asid = g.binding.asid();
                            let need_full = reclaimed_l2 || g.pt.take_need_full_tlbi();
                            let freed = g.pt.take_freed_pt();
                            /* Pure-MAP / overwrite-only batches already ran coalesced
                             * break-before-make TLBIs inside `apply_disjoint_run` and unlinked no
                             * page tables. Publish PTEs with `dsb_sy`, drop `Vm::inner`, and run
                             * the final post-MAP TLBI outside `Vm::inner` so concurrent binds and
                             * kicks never wait behind TLBI. */
                            let defer_tlbi = res.is_ok()
                                && !has_unmap
                                && !has_pending_unmap_tlbi
                                && !need_full
                                && freed.is_empty();
                            if defer_tlbi {
                                shim::dsb_sy();
                                if !g.mappings.has_aliases() {
                                    self.alias_active.store(false, Ordering::Release);
                                }
                                g.pt.absorb_prealloc_spare(&mut pt_prealloc);
                                Some((res, freed, Some((asid, need_full))))
                            } else {
                                tlbi_bind_batch(&self.uat, asid, ops, total_pages, need_full);
                                if !g.mappings.has_aliases() {
                                    self.alias_active.store(false, Ordering::Release);
                                }
                                stage(7, u64::from(asid), None);
                                let excess = g.pt.keep_spare(freed);
                                g.pt.absorb_prealloc_spare(&mut pt_prealloc);
                                Some((res, excess, None))
                            }
                        }
                    }
                }
            };

            if let Some(done) = outcome {
                break done;
            }
            if !need_alloc {
                break (Err(ENOMEM), KVec::new(), None);
            }
            if shim::cond_resched_or_fatal() {
                break (Err(EINTR), KVec::new(), None);
            }
            if dropped.capacity() < need_dropped {
                dropped.reserve(need_dropped - dropped.len(), GFP_KERNEL)?;
            }
            let refill_spares = need_nodes > 0 || need_bo_nodes > 0;
            let target_map_nodes = if refill_spares {
                need_inserts.saturating_add(SPARE_MAP_NODES)
            } else {
                need_inserts
            };
            let target_bo_nodes = if refill_spares {
                map_ops.saturating_add(SPARE_MAP_NODES)
            } else {
                map_ops
            };
            reserve_map_nodes(&mut prep_nodes, target_map_nodes)?;
            reserve_bo_count_nodes(&mut prep_bo_nodes, target_bo_nodes)?;
            pt_prealloc.reserve(need_pt)?;
            attempt = attempt.saturating_add(1);
        };

        if let Some((asid, need_full)) = deferred_tlbi {
            tlbi_bind_batch(&self.uat, asid, ops, total_pages, need_full);
            stage(7, u64::from(asid), None);
        }
        self.free_reclaimed_l3(&mut freed_l3);
        drop(pt_prealloc);
        drop(prep_bo_nodes);
        drop(prep_nodes);
        drop(evicted_ts);
        drop(dropped);
        stage(8, 0, Some(&res));
        res
    }

    #[inline(never)]
    fn tlbi_spans_or_dsb(&self, asid: u32, spans: &TlbiSpans) {
        if spans.is_empty() {
            return;
        }
        if asid == 0 {
            shim::dsb_sy();
            return;
        }
        if spans.overflowed() {
            self.uat.tlbi_asid(asid);
        } else {
            self.uat.tlbi_ranges(asid, spans.as_slice());
        }
    }

    #[inline(never)]
    fn downgrade_cached_ops(
        &self,
        g: &mut VmInner,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
        asid: u32,
        filter: Option<(u64, u64)>,
    ) -> bool {
        let mut dg_spans = TlbiSpans::new();
        for (op, _) in ops {
            if let Some((f_lo, f_hi)) = filter {
                let op_end = op.va.saturating_add(op.size);
                if op.va >= f_hi || op_end <= f_lo {
                    continue;
                }
            }
            downgrade_cached_range_spans(
                &mut g.pt,
                &mut g.mappings,
                op.va,
                op.size,
                &mut dg_spans,
            );
        }
        if !dg_spans.is_empty() {
            if g.pt.take_need_full_tlbi() || dg_spans.overflowed() {
                if asid != 0 {
                    self.uat.tlbi_asid(asid);
                } else {
                    shim::dsb_sy();
                }
                return true;
            }
            self.tlbi_spans_or_dsb(asid, &dg_spans);
        }
        false
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn apply_disjoint_run(
        &self,
        g: &mut VmInner,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
        pages: &[Option<gem::BoPages<'_>>],
        asid: u32,
        cached_bit: u32,
        allow_cont: bool,
        batch_cached: &mut Option<(u64, u64)>,
        breaks: &mut BindBreaks,
        dropped: &mut KVVec<ARef<AuroraBo>>,
        prep_nodes: &mut KVec<MapNode>,
        prep_bo_nodes: &mut KVec<BoCountNode>,
    ) {
        if let Some(bc) = *batch_cached {
            if self.downgrade_cached_ops(g, ops, asid, Some(bc)) {
                breaks.clear_pending();
            }
        }

        /* Pass 1 (Break): clear existing PTEs across all pairwise-disjoint ops in this run and
         * issue one coalesced TLBI pass before writing any replacement PTEs. */
        let mut make_breaks = TlbiSpans::new();
        let mut flush_pending_unmaps = false;
        for (op, _) in ops {
            let unmap = op.op == uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP;
            breaks.break_op(
                &mut g.pt,
                op.va,
                op.size,
                unmap,
                &mut make_breaks,
                &mut flush_pending_unmaps,
            );
        }
        breaks.finish_break_run(&mut make_breaks, flush_pending_unmaps);
        if !make_breaks.is_empty() {
            if g.pt.take_need_full_tlbi() || make_breaks.overflowed() {
                if asid != 0 {
                    self.uat.tlbi_asid(asid);
                } else {
                    shim::dsb_sy();
                }
                breaks.clear_pending();
            } else {
                self.tlbi_spans_or_dsb(asid, &make_breaks);
            }
        }

        /* Pass 2 (Make): update mapping state and publish alias_active/alias_epoch BEFORE
         * installing replacement PTEs so concurrent lock-free footprint checks never observe a
         * live aliased/remapped translation under the old epoch. */
        for ((op, bo_opt), pages) in ops.iter().zip(pages) {
            let mapped_bo = match op.op {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP => {
                    let prot = bo_opt
                        .as_ref()
                        .map_or(op.prot, |b| Self::effective_bo_prot(b, op.prot));
                    Some((prot, false, allow_cont))
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE => {
                    let prot = bo_opt
                        .as_ref()
                        .map_or(op.prot, |b| Self::effective_bo_prot(b, op.prot));
                    Some((prot, true, false))
                }
                _ => None,
            };
            let (_, mut alias_upd) =
                g.mappings.clear_with(op.va, op.size, dropped, prep_nodes, prep_bo_nodes);
            if let Some((prot, single_page, map_allow_cont)) = mapped_bo {
                if prot & cached_bit != 0 {
                    let op_end = op.va.saturating_add(op.size);
                    *batch_cached = Some(match *batch_cached {
                        Some((lo, hi)) => (lo.min(op.va), hi.max(op_end)),
                        None => (op.va, op_end),
                    });
                }
                alias_upd.merge(g.mappings.insert_from(
                    op.va,
                    VmMapping {
                        size: op.size,
                        bo_offset: op.bo_offset,
                        prot,
                        single_page,
                        allow_cont: map_allow_cont,
                        evicted: false,
                        #[cfg(CONFIG_KUNIT = "y")]
                        kunit_bo_key: 0,
                        _bo: bo_opt.clone(),
                    },
                    prep_nodes,
                    prep_bo_nodes,
                ));
            }
            if alias_upd.live_alias {
                self.alias_active.store(true, Ordering::SeqCst);
            }
            if alias_upd.live_alias || alias_upd.epoch_bump {
                self.alias_epoch.fetch_add(1, Ordering::SeqCst);
            }

            match op.op {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP => {
                    if let (Some((prot, _, map_allow_cont)), Some(pages)) = (mapped_bo, pages) {
                        let mut stream = pages.stream();
                        g.pt.write_user_with_cont(op.va, op.size, prot, map_allow_cont, |i| {
                            stream.page(i)
                        });
                    }
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE => {
                    if let (Some((prot, _, _)), Some(pages)) = (mapped_bo, pages) {
                        let page = pages.stream().page(0);
                        g.pt.write_user_with_cont(op.va, op.size, prot, false, |_| page);
                    }
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO => {
                    g.pt.write_const(op.va, op.size, CONST_ZERO);
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SCRATCH => {
                    g.pt.write_const(op.va, op.size, CONST_SCRATCH);
                }
                _ => {}
            }
        }
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn apply_batch(
        &self,
        g: &mut VmInner,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
        pages: &[Option<gem::BoPages<'_>>],
        any_cached: bool,
        allow_cont: bool,
        zero_pte: u64,
        scratch_pte: u64,
        dropped: &mut KVVec<ARef<AuroraBo>>,
        prep_nodes: &mut KVec<MapNode>,
        prep_bo_nodes: &mut KVec<BoCountNode>,
        pt_prealloc: &mut PtPrealloc,
        stage: &dyn Fn(u8, u64, Option<&Result>),
    ) -> (Result, bool) {
        let batch = ops.len() > 1;
        let prep_res = ops.iter().try_for_each(|(op, _)| {
            if shim::cond_resched_or_fatal() {
                return Err(EINTR);
            }
            match op.op {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP => {
                    g.pt.prepare_clear_from(op.va, op.size, batch, pt_prealloc)
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO => {
                    g.pt.prepare_const_from(op.va, op.size, CONST_ZERO, zero_pte, pt_prealloc)
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SCRATCH => {
                    g.pt.prepare_const_from(op.va, op.size, CONST_SCRATCH, scratch_pte, pt_prealloc)
                }
                _ => g.pt.prepare_from(op.va, op.size, pt_prealloc),
            }
        });
        if let Err(e) = prep_res {
            return (Err(e), false);
        }
        stage(4, 0, None);
        g.pt.clean_ticks = 0;

        let cached_bit = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let asid = g.binding.asid();
        if any_cached {
            let _ = self.downgrade_cached_ops(g, ops, asid, None);
        }

        let mut batch_cached: Option<(u64, u64)> = None;
        let mut breaks = BindBreaks::default();
        let mut run_start = 0usize;
        while run_start < ops.len() {
            let run_end = next_disjoint_run(ops, run_start);
            self.apply_disjoint_run(
                g,
                &ops[run_start..run_end],
                &pages[run_start..run_end],
                asid,
                cached_bit,
                allow_cont,
                &mut batch_cached,
                &mut breaks,
                dropped,
                prep_nodes,
                prep_bo_nodes,
            );
            run_start = run_end;
        }
        stage(5, g.pt.clean_ticks, None);
        (Ok(()), breaks.has_pending())
    }
}
