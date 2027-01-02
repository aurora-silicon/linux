// SPDX-License-Identifier: GPL-2.0-only

//! Unlocked pre-kick preparation: SKSM pools, bulk storage, TVB, targets, and siblings.

use super::*;

/// Merge two M5/HAL400 render pool requirements monotonically (preserving both
/// the maximum block count and the maximum HAL400 per-USC chunk counter).
fn merge_m5_render_need(cur: &mut Option<PoolGeometry>, need: PoolGeometry) {
    match cur {
        Some(g) => {
            let chunks = g.g18_chunks.max(need.g18_chunks);
            if need.blocks > g.blocks {
                *g = need;
            }
            g.g18_chunks = chunks;
        }
        None => *cur = Some(need),
    }
}

/// Whether the warm SKSM pre-kick fast check may proceed without running the unlocked slow path
/// to build or drop the second render pair.
#[allow(clippy::too_many_arguments)]
pub(super) fn render_sibling_fast_ready(
    render_pairs: usize,
    renders: bool,
    is_m5: bool,
    has_sibling: bool,
    sibling_claimed: bool,
    sibling_drop: SiblingDrop,
    drop_tried: bool,
    backoff_ok: bool,
    pair0_in_flight: usize,
    has_render_burst: impl FnOnce() -> bool,
) -> bool {
    if render_pairs <= 1 {
        return true;
    }
    if !drop_tried && sibling_drop != SiblingDrop::None {
        return false;
    }
    if renders
        && !has_sibling
        && backoff_ok
        && (sibling_claimed
            || (is_m5 && render_sibling_demand(pair0_in_flight, false, has_render_burst())))
    {
        return false;
    }
    true
}

impl Queue {
    pub(super) fn plan_fits(&self, cmd: &DecodedCmd) -> Result {
        if cmd.has_resources
            && cmd.pkt_type != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 {
            m5_render_pool_fits(&self.m5_render_need(cmd)?)?;
        }
        if self.spec.is_classic() {
            let att = &cmd.attachments;
            self.vm.check_attachments(att.ranges.get(..att.count).ok_or(EINVAL)?)?;
        }
        let need = self.compute_pool_need(cmd)?;
        if !cmd.has_resources && need != 0 { g17p_pool_fits(need)?; }
        if self.spec.is_classic()
            && cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 {
            crate::rt::classic::Seeds::compute(self.num_cores, cmd.compute_ray.gen1.pages())?;
        }
        /* Where queues reserve no render scratch, the render's plan above holds it. */
        if ring::render_scs_reserved(self.spec)
            && cmd.render_ray.iter().any(|s| s.scratch.enabled()) {
            let pages = cmd.render_ray.map(|s| s.scratch.pages());
            if self.spec.is_classic() {
                crate::rt::classic::Seeds::render(
                    self.num_cores,
                    self.num_clusters,
                    pages,
                    self.render_scs,
                )?;
            } else if self.g17p_render_blocks(pages)? > self.g17p_render_blocks(self.render_scs)? {
                return Err(EINVAL);
            }
        }
        Ok(())
    }
    pub(super) fn g17p_render_blocks(&self, pages: [u16; 2]) -> Result<usize> {
        let pairs = g17p_pool_pairs(self.spec)?;
        crate::rt::g17p_render_blocks(self.num_cores, self.num_clusters, pages, pairs)
    }
    pub(super) fn g17p_render_need(&self) -> Result<usize> {
        if self.spec.is_classic() || self.spec.is_m5_family() {
            return Ok(0);
        }
        if self.render_scs == [0; 2] && !g17p_wide_render_pools(self.spec, self.num_clusters) {
            return Ok(0);
        }
        self.g17p_render_blocks(self.render_scs)
    }
    pub(super) fn compute_pool_need(&self, cmd: &DecodedCmd) -> Result<usize> {
        if cmd.pkt_type != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 { return Ok(0); }
        if cmd.has_resources { return Ok(cmd.compute_plan.geometry.blocks); }
        let scratch = cmd.compute_ray.gen1;
        if self.spec.is_classic() || (!scratch.enabled() && !self.spec.is_sksm_v26b123()) {
            return Ok(0);
        }
        let blocks = crate::rt::g17p_compute_blocks(self.num_cores, scratch.pages())?;
        if self.spec.is_sksm_v26b123() && self.num_clusters >= 4 && self.num_cores >= 40 {
            return Ok(blocks.max(160));
        }
        Ok(blocks)
    }
    pub(super) fn m5_render_need(&self, cmd: &DecodedCmd) -> Result<PoolGeometry> {
        if self.spec.is_hal400() {
            let (blocks, chunks) = if cmd.has_resources {
                let blocks = usize::try_from(
                    cmd.render_plan.ideal_bytes / (hal400::UMA_BLOCK_BYTES as u64),
                )
                .map_err(|_| EINVAL)?;
                (
                    blocks.max(hal400::DEFAULT_RENDER_BLOCKS),
                    cmd.render_plan.g18.chunk_demand.max(hal400::RENDER_CHUNK_COUNTERS[1]),
                )
            } else {
                (hal400::DEFAULT_RENDER_BLOCKS, hal400::RENDER_CHUNK_COUNTERS[1])
            };
            return PoolGeometry::g18_render(
                blocks, chunks, self.num_cores, self.fw.g18_dir_lanes(),
            );
        }
        let plan = if cmd.has_resources { cmd.render_plan } else {
            self.compute_policy.as_ref()
                .ok_or(EINVAL)?.plan_render(core::iter::empty(), self.policy.prio, 0)?
        };
        if plan.minimum_bytes == 0 || plan.minimum_bytes > plan.ideal_bytes { return Err(EINVAL); }
        let board = crate::chip::m5_board();
        let blocks =
            usize::try_from(plan.ideal_bytes / board.block_bytes() as u64).map_err(|_| EINVAL)?;
        PoolGeometry::g17s(board, blocks)
    }
    pub(super) fn await_fw<T>(
        &self, mut take: impl FnMut() -> Result<Option<T>>, since: Option<u64>, from_kick: bool,
        limit_ns: u64, timed_out: impl FnOnce() -> Error, db: &mut KickDoorbells<'_>,
    ) -> (Result<Awaited<T>>, Option<u64>) {
        loop {
            let seen = self.fw.progress_observe();
            match take() {
                Ok(Some(t)) => return (Ok(Awaited::Ready(t)), None),
                Ok(None) => {}
                Err(e) => return (Err(e), since),
            }
            if !self.fw.is_healthy() { return (Err(EIO), since); }
            let now = shim::timer_ns();
            let start = since.unwrap_or(now);
            let waited = now.saturating_sub(start);
            if consume_wait(false, from_kick, waited, limit_ns) == ConsumeWait::TimedOut {
                return (Err(timed_out()), Some(now));
            }
            db.flush();
            match self.fw.progress_wait(seen, install_slice_ns(waited, limit_ns)) {
                Ok(None) => continue,
                Ok(Some(f)) => {
                    self.fw.request_event_pass();
                    return (Ok(Awaited::Pending(Some(f))), Some(start));
                }
                Err(_) => return (Ok(Awaited::Pending(None)), Some(start)),
            }
        }
    }
    #[allow(clippy::too_many_arguments)]
    pub(super) fn await_consumed(
        &self, consumed: impl Fn() -> bool, since: Option<u64>, from_kick: bool, what: &str,
        qid: u32, in_flight: u32, db: &mut KickDoorbells<'_>,
    ) -> (Result<Awaited<()>>, Option<u64>) {
        self.await_fw(|| Ok(consumed().then_some(())),
            since,
            from_kick,
            SLOT_REUSE_LIMIT_NS,
            || {
                self.fw.log_kick_timeout(
                    what, qid, self.vm.asid(), in_flight, (SLOT_REUSE_LIMIT_NS / 1_000_000) as u32,
                );
                ETIMEDOUT
            },
            db,
        )
    }
    pub(super) fn await_room(
        &self, ring: SubmitRing, n: u32, since: Option<u64>, from_kick: bool,
        db: &mut KickDoorbells<'_>,
    ) -> (Result<Awaited<RingRoom<'_>>>, Option<u64>) {
        self.await_fw(
            || self.fw.try_reserve_room(ring, n), since, from_kick, RING_ROOM_LIMIT_NS, || EAGAIN,
            db,
        )
    }
    #[allow(clippy::too_many_arguments)]
    pub(super) fn wait_m5_install<T: Copy + PartialEq>(
        &self, install_end: &mut Option<(T, u64, u64)>, read_done: impl Fn() -> T,
        tag: &'static str, qid: u32, slot: &StampSlot, rgen: u64, wait_ms: u32, from_kick: bool,
        db: &mut KickDoorbells<'_>,
    ) -> Result<Option<Result<Install>>> {
        if install_end.is_some_and(|(_, at, _)| at != rgen) {
            *install_end = None;
        }
        loop {
            let Some((end, _, since)) = *install_end else { return Ok(None) };
            if self.fw.reset_generation() != rgen {
                *install_end = None;
                return Ok(Some(Ok(Install::Recovered)));
            }
            if !self.fw.is_healthy() { return Err(EIO); }
            let seen = self.fw.progress_observe();
            let now = shim::timer_ns();
            let waited = now.saturating_sub(since);
            let limit = u64::from(wait_ms) * 1_000_000;
            match consume_wait(read_done() == end, from_kick, waited, limit) {
                ConsumeWait::Proceed => {
                    *install_end = None;
                    return Ok(Some(Err(EAGAIN)));
                }
                ConsumeWait::TimedOut => {
                    self.fw.log_kick_timeout(
                        tag, qid, self.vm.asid(), slot.in_flight() as u32, wait_ms,
                    );
                    *install_end = Some((end, rgen, now));
                    return Err(ETIMEDOUT);
                }
                ConsumeWait::KeepForWorker | ConsumeWait::RetryLater => {
                    db.flush();
                    match self.fw.progress_wait(seen, install_slice_ns(waited, limit)) {
                        Ok(None) => continue,
                        Ok(Some(f)) => {
                            self.fw.request_event_pass();
                            return Ok(Some(Ok(Install::Pending(Some(f)))));
                        }
                        Err(_) => return Ok(Some(Ok(Install::Pending(None)))),
                    }
                }
            }
        }
    }
    #[inline(never)]
    pub(super) fn install_m5_compute(
        &self, sc: &mut SksmComputeGraph, slot: &StampSlot, rgen: u64, wait_ms: u32,
        from_kick: bool, db: &mut KickDoorbells<'_>,
    ) -> Result<Install> {
        let (prio, qid) = (self.policy.prio, sc.qid);
        loop {
            let mut end = sc.m5_install_end;
            let waited = self.wait_m5_install(
                &mut end, || sc.read_item_done(), "m5_comp_install", qid, slot, rgen, wait_ms,
                from_kick, db,
            );
            sc.m5_install_end = end;
            match waited? {
                Some(Ok(inst)) => return Ok(inst),
                Some(Err(_)) => {
                    sc.m5_installed = true;
                    drop(sc.ctx.consumed());
                    self.fw.release_killed_sched_page(qid);
                }
                None => {}
            }
            if !sc.is_m5 || self.spec.is_j813_forms() || (sc.m5_installed && !sc.needs_reconfig) {
                return Ok(Install::Ready);
            }
            db.flush();
            let mut room = self.fw.reserve_room(SubmitRing::Sksm(usize::from(prio) * 3 + 2), 1)?;
            let _gate = self.fw.enter_kick_gate()?;
            if self.fw.reset_generation() != rgen { return Ok(Install::Recovered); }
            let cur_sleep_epoch = self.fw.sleep_epoch();
            let sleep_reconfig = sc.registered_sleep_epoch != cur_sleep_epoch;
            if sleep_reconfig {
                sc.registered = None;
                sc.registered_sleep_epoch = cur_sleep_epoch;
            }
            let (reconfig, cfg_va) = (sc.m5_installed, sc.records.gpu_va);
            // SAFETY: `records.cpu` covers `0xc0` bytes.
            unsafe {
                let cfg = core::slice::from_raw_parts_mut(sc.records.cpu, 0xc0);
                cmd::encode_sksm_queue_config(
                    cfg, sc.kick_gva, sc.kick_ring.gpu_va, qid, !reconfig, prio, 2,
                    self.policy.policy, self.vm.asid(), 0, u64::MAX, u32::MAX,
                    sc.ctx.scheduler_va(), sc.ctx.qos_id(), true, sc.owner_pid, 0, u64::MAX,
                    u32::MAX, u32::MAX, None, true,
                );
            }
            sc.append_item(cfg_va);
            sc.publish_item_prod();
            let (ring_first, next_started) = sksm_work_ring_activation(sc.started, prio, true);
            let work_first = !reconfig || ring_first;
            let configure = m5_compute_ksm_configure(
                !reconfig, sleep_reconfig, work_first, sc.registered, prio,
            );
            self.fw.published_or_lost(
                self.fw.submit_sksm_m5_compute_and_work(
                    &mut room, sc.graph.gpu_va, qid, sc.item_prod as u16, work_first,
                    sc.kick_gva, prio, configure, false,
                ),
                "M5 compute install host port refused",
            );
            sc.started = next_started;
            self.fw.published_or_lost(
                self.fw.ring_sksm_mailbox_doorbell(2, prio), "M5 compute install doorbell refused",
            );
            sc.m5_cfg_published = true;
            sc.needs_reconfig = false;
            sc.m5_install_end = Some((sc.item_prod, rgen, shim::timer_ns()));
        }
    }
    #[inline(never)]
    pub(super) fn install_m5_render(
        &self, sr: &mut SksmRenderGraph, slot: &StampSlot, rgen: u64, wait_ms: u32, from_kick: bool,
        db: &mut KickDoorbells<'_>,
    ) -> Result<Install> {
        let prio = self.policy.prio;
        loop {
            let mut end = sr.m5_install_end;
            let waited = self.wait_m5_install(
                &mut end, || sr.read_pair_done(), "m5_rend_install", sr.fs_qid, slot, rgen,
                wait_ms, from_kick, db,
            );
            sr.m5_install_end = end;
            match waited? {
                Some(Ok(inst)) => return Ok(inst),
                Some(Err(_)) => {
                    sr.m5_installed = true;
                    drop(sr.ctx.consumed());
                    self.fw.release_killed_sched_page(sr.ta_qid);
                    self.fw.release_killed_sched_page(sr.fs_qid);
                }
                None => {}
            }
            if !sr.is_m5 || self.spec.is_j813_forms() || (sr.m5_installed && !sr.needs_reconfig) {
                return Ok(Install::Ready);
            }
            db.flush();
            let mut room = self.fw.reserve_room(SubmitRing::Sksm(usize::from(prio) * 3 + 2), 2)?;
            let _gate = self.fw.enter_kick_gate()?;
            if self.fw.reset_generation() != rgen { return Ok(Install::Recovered); }
            let (reconfig, ta_cfg_va, fs_cfg_va) =
                (sr.m5_installed, sr.records.gpu_va, sr.records.gpu_va + 0x100);
            let seed_ts = self.fw.qid_last_ts(sr.ta_qid);
            let init_seed = seed_ts | ((seed_ts & 0xff) << 40);
            let ta_seed = if crate::chip::m5_board().g17d_forms { seed_ts } else { init_seed };
            // SAFETY: the two configuration records occupy the first 0x1c0 bytes.
            let cfg = unsafe { core::slice::from_raw_parts_mut(sr.records.cpu, 0x1c0) };
            self.encode_render_configs(sr, cfg, !reconfig, true, Some([ta_seed, init_seed]));
            sr.append_ta_item(ta_cfg_va);
            sr.append_fs_item(fs_cfg_va);
            sr.publish_item_prods();
            let (work_first, next_started) = sksm_work_ring_activation(sr.started, prio, true);
            self.fw.submit_sksm_work_pair_m5(
                &mut room, sr.fs_qva, sr.fs_qid, sr.fs_item_prod as u16,
                sr.ta_qva, sr.ta_qid, sr.ta_item_prod as u16, work_first,
            );
            sr.started = next_started;
            self.fw.published_or_lost(
                self.fw.ring_sksm_mailbox_doorbell(2, prio), "M5 render install doorbell refused",
            );
            sr.m5_cfg_published = true;
            sr.needs_reconfig = false;
            sr.m5_install_end = Some(((sr.ta_item_prod, sr.fs_item_prod), rgen, shim::timer_ns()));
        }
    }

    pub(super) fn try_claim_render_sibling(&self) -> bool {
        let Some(mut owners) = self.fw.render_sibling_owners().try_lock() else { return false; };
        let me = core::ptr::from_ref(self);
        if owners.iter().any(|o| core::ptr::eq(o.0, me)) { return true; }
        if self.fw.render_pair_demand(owners.len()) + 1 > crate::fw::SKSM_RENDER_GRAPH_SLOTS {
            return false;
        }
        owners.push_within_capacity(SiblingOwner(me)).is_ok()
    }
    pub(super) fn unclaim_render_sibling(&self) {
        let me = core::ptr::from_ref(self);
        self.fw.render_sibling_owners().lock().retain(|o| !core::ptr::eq(o.0, me));
    }
    pub(super) fn unclaim_render_sibling_if_unclaimed(&self) {
        let me = core::ptr::from_ref(self);
        let mut owners = self.fw.render_sibling_owners().lock();
        if !self.inner.lock().render_sibling_claimed { owners.retain(|o| !core::ptr::eq(o.0, me)); }
    }
    #[inline(never)]
    pub(super) fn alloc_render_retained(depth: usize) -> Result<KVVec<Option<Retained>>> {
        let mut retained = KVVec::new();
        retained.resize(depth, None, GFP_KERNEL)?;
        Ok(retained)
    }

    pub(super) fn build_render_sibling(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, claim: QuotaClaim,
    ) -> Result<RenderSibling> {
        let retained = if !self.spec.is_m5_family() {
            Self::alloc_render_retained(render_depth(false, self.render_pairs))?
        } else {
            KVVec::new()
        };
        let slot =
            Arc::pin_init(StampSlot::new(self.qid(), self.vm.status_page_ptr()), GFP_KERNEL)?;
        slot.set_usage(self.usage.clone());
        slot.set_allowance(self.render_stamp_slot.allowance_ms());
        if !self.spec.is_m5_family() && self.render_pairs > 1 {
            slot.set_render_hysteresis(true);
        }
        let graph = SksmRenderGraph::checkout_or_create(
            ddev, self.fw.clone(), &self.vm, self.spec, &self.policy, self.owner_pid,
            self.sksm_ctx()?, &slot, 1,
        )?;
        Ok(RenderSibling {
            graph, slot, claim: Some(claim), retained, replay_seen: 0, drain_wait_since: 0,
        })
    }
    #[inline(never)]
    fn service_render_sibling_drop(&self) {
        let should_drop = {
            let mut g = self.inner.lock();
            if g.destroyed || g.closed != Closed::Open || self.vm.is_faulted() {
                return;
            }
            if g.render_sibling.is_none() {
                g.render_sibling_drop = SiblingDrop::None;
                return;
            }
            g.render_sibling_drop != SiblingDrop::None
        };
        if should_drop {
            self.drop_idle_render_sibling(None);
        }
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn prepare_kick_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, prod_bytes: u32,
        scratch: &mut KickScratch,
        pool_claim: &mut [Option<G17pCompPoolClaim<'_>>; 2],
        pkt_buf: &mut [u8], plan: &mut KeepPlan, publishes: bool,
    ) -> Result<KVec<(u32, KBox<TsDropNode>)>> {
        let (cons_start, ring_vmap_ptr, drop_sibling) = {
            let mut g = self.inner.lock();
            if g.destroyed || g.closed != Closed::Open
                || self.vm.is_faulted() || prod_bytes.wrapping_sub(g.cons_bytes) > self.ring_bytes {
                return Ok(KVec::new());
            }
            let drop_sibling = if g.render_sibling.is_some() {
                g.render_sibling_drop
            } else {
                g.render_sibling_drop = SiblingDrop::None;
                SiblingDrop::None
            };
            (g.cons_bytes, g.ring_vmap_ptr, drop_sibling)
        };
        let drop_tried = drop_sibling != SiblingDrop::None;
        if drop_tried {
            self.drop_idle_render_sibling(None);
        }
        // SAFETY: the ring BO's vmap covers `self.ring_bytes` bytes of the pinned shmem BO and
        // `self.pending_kick` serializes all `KICK` ioctls (only `KICK` advances `cons_bytes`).
        let ring_view =
            unsafe { ring::RingView::from_raw(ring_vmap_ptr, self.ring_bytes as usize) };
        let ring_mask = self.ring_bytes - 1;
        let render_limits = ring::RenderLimits::for_queue_uscs(
            self.spec, self.render_pairs, self.num_cores, self.fw.g18_dir_lanes(),
        );
        let compute_resources = self.compute_policy.as_ref().map(|policy| ring::PlanResources {
                policy,
                priority: self.policy.prio,
                render: true,
                render_v2: true,
            });
        let classic = self.spec.is_classic();
        let is_m5 = self.spec.is_m5_family();
        let compute_pkt = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        let mut cons = cons_start;
        let KickScratch { cmd, decoded, render_targets, prepared_ts, .. } = scratch;
        let mut prepared_ts = core::mem::take(prepared_ts);
        prepared_ts.clear();
        decoded.begin(cons_start, prod_bytes);
        let mut cmd_count = 0usize;
        if self.spec.is_tier3() {
            /* Tier 3 plans nothing ahead: resolve timestamps and retain the decoded batch so
             * `kick_tier3` does not re-read the ring for kicks up to `KICK_BATCH` commands. */
            while let Some(is_nop) = ring::read_next_into(
                ring_view, ring_mask, &mut cons, prod_bytes, pkt_buf, &render_limits, None,
                cmd,
            )? {
                if is_nop { continue; }
                if let Some(writes) = self.resolve_timestamps(cmd, cmd.pkt_type == compute_pkt)? {
                    prepared_ts.push((cmd.end_cons, writes), GFP_KERNEL)?;
                }
                decoded.push(cmd);
                cmd_count += 1;
            }
            if cmd_count > BUDGET_COMMANDS { return Err(ENOSPC); }
            decoded.finish(cons);
            return Ok(prepared_ts);
        }
        let mut computes = false;
        let mut channels = self.spec.compute_channels();
        let mut computes_non_scs = false;
        let mut renders = false;
        let mut render_count = 0usize;
        let mut scs = crate::rt::classic::Seeds::default();
        let mut render_scs = crate::rt::classic::Seeds::default();
        let mut max_m5_comp: Option<PoolGeometry> = None;
        let mut max_g18_comp: Option<hal400::ComputePoolHwm> = None;
        let mut max_g17p_comp = 0usize;
        let mut max_m5_rend: Option<PoolGeometry> = None;
        let mut render_targets = ScratchVec::new(render_targets, RENDER_TARGETS_SCRATCH_CAP);
        let mut need_g17p_mesh = false;
        let mut need_m5_mesh = false;
        let mut large_m5_render = false;
        #[inline(never)]
        fn push_render_target(
            dst: &mut KVec<(SksmTargetLayout, uapi::drm_aurora_pkt_render)>,
            layout: SksmTargetLayout,
            pkt: &uapi::drm_aurora_pkt_render,
        ) -> Result {
            dst.push((layout, *pkt), GFP_KERNEL).map_err(Into::into)
        }
        while let Some(is_nop) = ring::read_next_into(
            ring_view, ring_mask, &mut cons, prod_bytes, pkt_buf, &render_limits,
            compute_resources.as_ref(), cmd,
        )? {
            self.plan_fits(cmd)?;
            if is_nop { continue; }
            decoded.push(cmd);
            cmd_count += 1;
            let is_compute = cmd.pkt_type == compute_pkt;
            if cmd.has_timestamps {
                if let Some(writes) = self.resolve_timestamps(cmd, is_compute)? {
                    prepared_ts.push((cmd.end_cons, writes), GFP_KERNEL)?;
                }
            }
            if is_compute {
                computes = true;
                let cost = cmd.compute.compute_flags & ring::COST_MASK;
                if self.spec.compute_placement()
                    && cost != 0
                    && cmd.compute.prior_compute == 0
                    && cmd.compute.compute_flags
                        & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION != 0
                    && compute_spread(cost, self.stamp_slot.sustained()) {
                    channels = COMPUTE_CHANNELS_MAX;
                }
                if classic {
                    let s = crate::rt::classic::Seeds::compute(
                        self.num_cores, cmd.compute_ray.gen1.pages(),
                    )?;
                    if s.needed == 0 { computes_non_scs = true; }
                    scs = scs.fold(s);
                } else if self.spec.is_hal400() {
                    if cmd.has_resources {
                        let req = cmd.compute_plan.g18_hwm();
                        max_g18_comp = Some(match max_g18_comp {
                            Some(cur) => cur.union(req, self.num_cores)?,
                            None => req,
                        });
                    }
                } else if is_m5 {
                    let need = self.compute_pool_need(cmd)?;
                    if need > 0
                        && max_m5_comp.is_none_or(|g| cmd.compute_plan.geometry.blocks > g.blocks) {
                        max_m5_comp = Some(cmd.compute_plan.geometry);
                    }
                } else { max_g17p_comp = max_g17p_comp.max(self.compute_pool_need(cmd)?); }
            } else {
                renders = true;
                render_count += 1;
                if classic {
                    let s = crate::rt::classic::Seeds::render(
                        self.num_cores, self.num_clusters,
                        cmd.render_ray.map(|r| r.scratch.pages()), self.render_scs,
                    )?;
                    render_scs = render_scs.fold(s);
                } else {
                    let layout = self.sksm_target_layout(cmd);
                    let covered = render_targets.iter().any(|(l, _)| {
                        l.tpc >= layout.tpc && l.record >= layout.record
                            && l.tilemap >= layout.tilemap && l.segment >= layout.segment
                    });
                    if !covered { push_render_target(&mut render_targets, layout, &cmd.render)?; }
                    if is_m5 {
                        if !large_m5_render
                            && m5_tvb_should_latch(0, cmd.render.width_px, cmd.render.height_px) {
                            large_m5_render = true;
                        }
                        let need = self.m5_render_need(cmd)?;
                        merge_m5_render_need(&mut max_m5_rend, need);
                        if cmd.has_resources
                            && cmd.render_plan.mesh_class == resources::MESH_CLASS_TASK {
                            need_m5_mesh = true;
                        }
                    } else if cmd.render.render_flags
                        & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT != 0 {
                        need_g17p_mesh = true;
                    }
                }
            }
        }
        // Such a kick could fill the whole backlog budget on its own.
        if cmd_count > BUDGET_COMMANDS { return Err(ENOSPC); }
        decoded.finish(cons);
        /* Claim only the engines this submit uses: an engine it leaves alone may give back its
         * idle graph, pool or QID meanwhile (`park_idle_queue`). */
        if !computes { pool_claim[0] = None; }
        if !renders { pool_claim[1] = None; }
        if classic { plan.reserve_classic(cmd_count)?; }
        if publishes { plan.reserve_fences(cmd_count)?; }
        let min_room = cmd_count.max(1);
        if classic {
            let (grow_caps, mut backlog_renders) = {
                let g = self.inner.lock();
                let caps = [
                    g.backlog[0].needs_grow(min_room),
                    g.backlog[1].needs_grow(min_room),
                ];
                let br = if renders && caps.iter().all(Option::is_none) {
                    Some(
                        g.backlog
                            .iter()
                            .flat_map(Fifo::iter)
                            .flat_map(|d| d.cmds.iter().skip(d.next))
                            .filter(|c| c.pkt_type != compute_pkt)
                            .count(),
                    )
                } else {
                    None
                };
                (caps, br)
            };
            for (l, cap) in grow_caps.into_iter().enumerate() {
                if let Some(cap) = cap {
                    let new_slots = KVVec::with_capacity(cap, GFP_KERNEL)?;
                    let old = {
                        let mut g = self.inner.lock();
                        if g.backlog[l].needs_grow(min_room).is_some() {
                            Some(g.backlog[l].grow_into(new_slots))
                        } else { Some(new_slots) }
                    };
                    drop(old);
                }
            }
            if scs.needed != 0 && self.vm.classic_scs_seeds() == 0 {
                self.vm.ensure_classic_scs(ddev, &self.fw, scs.pool)?;
            }
            if computes_non_scs && !self.vm.classic_compute_ready() {
                self.vm.ensure_classic_compute_mapped(ddev, &self.fw)?;
            }
            if renders {
                let backlog_renders = backlog_renders.take().unwrap_or_else(|| {
                    let g = self.inner.lock();
                    g.backlog
                        .iter()
                        .flat_map(Fifo::iter)
                        .flat_map(|d| d.cmds.iter().skip(d.next))
                        .filter(|c| c.pkt_type != compute_pkt)
                        .count()
                });
                let min_slots = render_count.saturating_add(backlog_renders);
                self.vm.claim_classic_render_at_kick()?;
                self.vm.ensure_classic_render_ready(
                    ddev, &self.fw, &self.usage, false, min_slots,
                )?;
                if render_scs.needed != 0 {
                    if self.vm.classic_scs_render_seeds() == 0 {
                        self.vm.ensure_classic_scs_render(ddev, &self.fw, render_scs.pool)?;
                    }
                    if let Some(pair_id) = self.vm.classic_render_mapped_pair_id() {
                        if !self.vm.classic_scs_render_ready(render_scs.needed, pair_id)? {
                            self.vm.prepare_classic_scs_render(pair_id)?;
                        }
                    }
                }
            }
            return Ok(prepared_ts);
        }
        let g17p_rend_blocks = if renders { self.g17p_render_need()? } else { 0 };
        let has_render_burst = || {
            render_count >= 2
                && decoded.complete
                && (0..decoded.cmds.len()).any(|ci| independent_render_burst(&decoded.cmds, ci))
        };
        if self.prepare_sksm_fast_check(
            min_room, computes, renders, channels, is_m5, drop_tried, max_g18_comp, max_m5_comp,
            max_g17p_comp, &render_targets, need_m5_mesh, need_g17p_mesh, large_m5_render,
            max_m5_rend, g17p_rend_blocks, &has_render_burst,
        ) {
            return Ok(prepared_ts);
        }
        if self.render_pairs > 1 && !drop_tried {
            self.service_render_sibling_drop();
        }
        for l in 0..LANES {
            let grow_cap = self.inner.lock().backlog[l].needs_grow(min_room);
            if let Some(cap) = grow_cap {
                let new_slots = KVVec::with_capacity(cap, GFP_KERNEL)?;
                let old = {
                    let mut g = self.inner.lock();
                    if g.backlog[l].needs_grow(min_room).is_some() {
                        Some(g.backlog[l].grow_into(new_slots))
                    } else { Some(new_slots) }
                };
                drop(old);
            }
        }
        #[inline(never)]
        fn update_bl_target(
            slot: &mut Option<KBox<(SksmTargetLayout, uapi::drm_aurora_pkt_render)>>,
            layout: SksmTargetLayout,
            pkt: &uapi::drm_aurora_pkt_render,
        ) {
            if let Some(b) = slot.as_deref_mut() {
                b.0 = layout;
                b.1 = *pkt;
            } else if let Ok(b) = KBox::new((layout, *pkt), GFP_KERNEL) {
                *slot = Some(b);
            }
        }
        let (bl_tpc, bl_rec, bl_seg) = {
            let g = self.inner.lock();
            let mut bl_tpc: Option<KBox<(SksmTargetLayout, uapi::drm_aurora_pkt_render)>> = None;
            let mut bl_rec: Option<KBox<(SksmTargetLayout, uapi::drm_aurora_pkt_render)>> = None;
            let mut bl_seg: Option<KBox<(SksmTargetLayout, uapi::drm_aurora_pkt_render)>> = None;
            for d in g.backlog.iter().flat_map(Fifo::iter) {
                for cmd in d.cmds.iter().skip(d.next) {
                    if cmd.pkt_type == compute_pkt {
                        if self.spec.is_hal400() {
                            if cmd.has_resources {
                                let req = cmd.compute_plan.g18_hwm();
                                if let Ok(next) = match max_g18_comp {
                                    Some(cur) => cur.union(req, self.num_cores),
                                    None => Ok(req),
                                } {
                                    max_g18_comp = Some(next);
                                }
                            }
                        } else if is_m5 {
                            if let Ok(need) = self.compute_pool_need(cmd) {
                                if need > 0 && max_m5_comp
                                        .is_none_or(|m| cmd.compute_plan.geometry.blocks > m.blocks)
                                {
                                    max_m5_comp = Some(cmd.compute_plan.geometry);
                                }
                            }
                        } else if let Ok(need) = self.compute_pool_need(cmd) {
                            max_g17p_comp = max_g17p_comp.max(need);
                        }
                    } else {
                        let layout = self.sksm_target_layout(cmd);
                        if bl_tpc.as_deref()
                            .is_none_or(|(l, _)| layout.tpc > l.tpc || layout.tilemap > l.tilemap) {
                            update_bl_target(&mut bl_tpc, layout, &cmd.render);
                        }
                        if bl_rec.as_deref().is_none_or(|(l, _)| layout.record > l.record) {
                            update_bl_target(&mut bl_rec, layout, &cmd.render);
                        }
                        if bl_seg.as_deref().is_none_or(|(l, _)| layout.segment > l.segment) {
                            update_bl_target(&mut bl_seg, layout, &cmd.render);
                        }
                        if is_m5 {
                            if let Ok(need) = self.m5_render_need(cmd) {
                                merge_m5_render_need(&mut max_m5_rend, need);
                            }
                            if cmd.has_resources
                                && cmd.render_plan.mesh_class == resources::MESH_CLASS_TASK {
                                need_m5_mesh = true;
                            }
                        } else if cmd.render.render_flags
                            & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT != 0 {
                            need_g17p_mesh = true;
                        }
                    }
                }
            }
            (bl_tpc, bl_rec, bl_seg)
        };
        for item in [bl_tpc, bl_rec, bl_seg].into_iter().flatten() {
            let covered = render_targets.iter().any(|(l, _)| {
                l.tpc >= item.0.tpc && l.record >= item.0.record
                    && l.tilemap >= item.0.tilemap && l.segment >= item.0.segment
            });
            if !covered { push_render_target(&mut render_targets, item.0, &item.1)?; }
        }
        if computes {
            let built = build_unlocked(
                &self.inner,
                |g| {
                    g.last_use_ns[0] = fence::now_ns();
                    (g.closed == Closed::Open && !self.vm.is_faulted() && g.sksm_compute.is_none())
                        .then_some(())
                },
                |()| {
                    let qid = self.compute_qid()?;
                    SksmComputeGraph::checkout_or_create(
                        ddev, &self.fw, &self.vm, self.spec, qid, &self.policy, self.owner_pid,
                        self.sksm_ctx()?, &self.stamp_slot,
                    )
                },
                |g, sc| {
                    if g.closed == Closed::Open && !self.vm.is_faulted() && g.sksm_compute.is_none()
                    {
                        g.sksm_compute = Some(sc);
                        None
                    } else { Some(sc) }
                },
            )?;
            if let Built::Returned(sc) = built {
                let qid = sc.qid;
                if self.release_sksm_compute(
                    sc, &self.stamp_slot, &mut None, &mut SksmReleaseFailure::NONE,
                ) {
                    let _ = self.qid.compare_exchange(
                        qid, NO_QID, Ordering::AcqRel, Ordering::Acquire,
                    );
                    self.vm.note_quarantine();
                }
            }
        }
        if renders {
            let need_claim = {
                let mut g = self.inner.lock();
                g.last_use_ns[1] = fence::now_ns();
                g.closed == Closed::Open && !self.vm.is_faulted()
                    && g.sksm_render.is_none() && g.sksm_render_claim.is_none()
            };
            if need_claim {
                let claim = self.quota.claim(QuotaKind::SksmRenderGraph)?;
                let leftover = {
                    let mut g = self.inner.lock();
                    if g.sksm_render.is_none() && g.sksm_render_claim.is_none() {
                        g.sksm_render_claim = Some(claim);
                        None
                    } else { Some(claim) }
                };
                drop(leftover);
            }
            let built = build_unlocked(
                &self.inner,
                |g| {
                    (g.closed == Closed::Open && !self.vm.is_faulted()
                        && g.sksm_render.is_none() && g.sksm_render_claim.is_some()).then_some(())
                },
                |()| {
                    self.park_retry(Park::Render, || self.fw.sksm_render_slots_full(), || {
                        SksmRenderGraph::checkout_or_create(
                            ddev, self.fw.clone(), &self.vm, self.spec, &self.policy,
                            self.owner_pid, self.sksm_ctx()?, &self.render_stamp_slot, 0,
                        )
                    })
                },
                |g, sr| {
                    if g.closed == Closed::Open && !self.vm.is_faulted() && g.sksm_render.is_none() {
                        g.sksm_render = Some(sr);
                        None
                    } else { Some(sr) }
                },
            )?;
            if let Built::Returned(sr) = built {
                if self.release_sksm_render(
                    sr, &self.render_stamp_slot, &mut None, SksmReleaseFailure::NONE,
                ) {
                    self.vm.note_quarantine();
                }
            }
        }
        if computes && channels > 1 {
            let want_sib = {
                let g = self.inner.lock();
                g.closed == Closed::Open && !self.vm.is_faulted()
                    && g.sksm_compute.is_some() && shim::timer_ns() >= g.sibling_backoff_until
                    && 1 + g.sksm_siblings.len() < channels
                    && (self.stamp_slot.in_flight() > 0 || !g.backlog[LANE_COMPUTE].is_empty())
            };
            if want_sib {
                let sibling = self.quota.claim(QuotaKind::Queue)
                    .and_then(|claim| self.build_compute_sibling(ddev, claim));
                if let Ok(mut sib) = sibling {
                    let sized = if self.spec.is_hal400() {
                        if let Some(hwm) = max_g18_comp {
                            self.presize_new_g18_compute_sibling(ddev, &mut sib.graph, hwm)
                        } else { Ok(()) }
                    } else if is_m5 {
                        if let Some(geom) = max_m5_comp {
                            self.presize_new_compute_sibling(ddev, &mut sib.graph, geom)
                        } else { Ok(()) }
                    } else { Ok(()) };
                    let rejected = if sized.is_ok() {
                        let mut g = self.inner.lock();
                        if g.closed == Closed::Open && !self.vm.is_faulted()
                            && 1 + g.sksm_siblings.len() < channels {
                            let err = g.sksm_siblings.push_within_capacity(sib).err().map(|e| e.0);
                            if err.is_none() {
                                self.sync_has_sibling_stamps(&g);
                            }
                            err
                        } else { Some(sib) }
                    } else {
                        self.inner.lock().sibling_backoff_until =
                            shim::timer_ns().saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                        Some(sib)
                    };
                    if let Some(sib) = rejected {
                        self.unbuild_compute_sibling(sib, SksmReleaseFailure::NONE);
                    }
                } else {
                    self.inner.lock().sibling_backoff_until =
                        shim::timer_ns().saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                }
            }
        }
        if computes {
            let n_ch = 1 + self.inner.lock().sksm_siblings.len();
            for ch in 0..n_ch {
                self.ensure_sksm_compute_bulk_unlocked(ddev, ch)?;
            }
            if self.spec.is_hal400() {
                if let Some(hwm) = max_g18_comp {
                    for ch in 0..n_ch {
                        self.prepare_g18_compute_pool_unlocked(ddev, ch, hwm)?;
                    }
                }
            } else if is_m5 {
                if let Some(geom) = max_m5_comp {
                    for ch in 0..n_ch {
                        self.prepare_sksm_pool_unlocked(ddev, false, ch, Some(geom), geom.blocks)?;
                    }
                }
            } else if max_g17p_comp > 0 {
                self.prepare_sksm_pool_unlocked(ddev, false, 0, None, max_g17p_comp)?;
            }
        }
        if renders {
            // Prepare mandatory primary pair 0 FIRST so primary progress never depends on
            // optional sibling pair 1.
            if large_m5_render {
                self.inner.lock().want_tvb_promote = true;
            }
            self.ensure_sksm_render_bulk_unlocked(ddev, 0)?;
            self.prepare_render_pair_unlocked(
                ddev, 0, &render_targets, need_m5_mesh, need_g17p_mesh, max_m5_rend,
                g17p_rend_blocks,
            )?;
            // Optional sibling pair 1: demand-allocated when parallel render demand exists
            // (including independent render bursts), prepared best-effort without evicting
            // other clients' pools or failing KICK.
            if self.render_pairs > 1 {
                let now = shim::timer_ns();
                let (need_build, has_sib, backoff_ok, dropping_sib) = {
                    let mut g = self.inner.lock();
                    let ok = g.closed == Closed::Open
                        && !self.vm.is_faulted()
                        && g.sksm_render.is_some();
                    let backoff_ok = ok && now >= g.render_sibling_backoff_until;
                    let has_sib = ok && g.render_sibling.is_some();
                    let dropping_sib = g.render_sibling_drop != SiblingDrop::None
                        && !g.has_kept_sibling_render();
                    let need_build = backoff_ok
                        && !has_sib
                        && (g.render_sibling_claimed
                            || (is_m5
                                && render_sibling_demand(
                                    self.render_stamp_slot.in_flight(),
                                    !g.backlog[LANE_RENDER].is_empty(),
                                    has_render_burst(),
                                )));
                    if need_build && !g.render_sibling_claimed {
                        g.render_sibling_claimed = self.try_claim_render_sibling();
                    }
                    (need_build && g.render_sibling_claimed, has_sib, backoff_ok, dropping_sib)
                };
                if need_build {
                    let g17p_blocks = if is_m5 { 0 } else { g17p_rend_blocks };
                    let mut installed = false;
                    let built = self.quota.claim(QuotaKind::SksmSecondGraph)
                        .and_then(|claim| self.build_render_sibling(ddev, claim));
                    match built {
                        Ok(mut sib) => {
                            let sized = self.presize_new_render_sibling(
                                ddev, &mut sib.graph, &render_targets, need_m5_mesh, max_m5_rend,
                                g17p_blocks,
                            );
                            let (rejected, failed) = if sized.is_ok() {
                                let mut g = self.inner.lock();
                                if g.closed == Closed::Open && !self.vm.is_faulted()
                                    && g.render_sibling.is_none() && g.render_sibling_claimed {
                                    if !sib.retained.is_empty() {
                                        if let Some(worker) = g.worker.as_ref() {
                                            sib.slot.set_replay_worker(worker.as_raw());
                                        }
                                    }
                                    g.render_sibling = Some(sib);
                                    g.render_sibling_used_ns = shim::timer_ns();
                                    g.render_sibling_renders = 0;
                                    g.render_sibling_drop = SiblingDrop::None;
                                    g.render_sibling_tvb_pressure = false;
                                    g.render_live_forgotten[1] = 0;
                                    self.sync_has_sibling_stamps(&g);
                                    installed = true;
                                    if !is_m5 {
                                        G17P_PAIR_STATS.siblings.fetch_add(1, Ordering::Relaxed);
                                    }
                                    (None, false)
                                } else { (Some(sib), false) }
                            } else {
                                if is_m5 {
                                    let mut g = self.inner.lock();
                                    g.render_sibling_backoff_until = shim::timer_ns()
                                        .saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                                    g.render_sibling_claimed = false;
                                }
                                (Some(sib), is_m5)
                            };
                            if let Some(mut sib) = rejected {
                                self.release_sksm_render(
                                    sib.graph, &sib.slot, &mut sib.claim, SksmReleaseFailure::NONE,
                                );
                            }
                            if failed {
                                self.unclaim_render_sibling_if_unclaimed();
                            }
                        }
                        Err(_) => {
                            if is_m5 {
                                let mut g = self.inner.lock();
                                g.render_sibling_backoff_until =
                                    shim::timer_ns().saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                                g.render_sibling_claimed = false;
                                drop(g);
                                self.unclaim_render_sibling_if_unclaimed();
                            }
                        }
                    }
                    if !installed && !is_m5 { self.back_off_render_sibling(); }
                }
                let prepare_sib = (has_sib && backoff_ok && !dropping_sib)
                    || (need_build && self.inner.lock().render_sibling.is_some());
                if prepare_sib {
                    let sib_res = self.ensure_sksm_render_bulk_unlocked(ddev, 1).and_then(|()| {
                        self.prepare_render_pair_unlocked(
                            ddev, 1, &render_targets, need_m5_mesh, need_g17p_mesh, max_m5_rend,
                            g17p_rend_blocks,
                        )
                    });
                    /* An idle G17P second pair that cannot grow is given back: its renders run on
                     * the first pair. */
                    if sib_res.is_err() {
                        let drop_backoff = if is_m5 {
                            None
                        } else {
                            let tvb_p = self.inner.lock().render_sibling_tvb_pressure;
                            (!tvb_p).then_some(RENDER_SIBLING_BACKOFF_NS)
                        };
                        if is_m5 || !self.drop_idle_render_sibling(drop_backoff) {
                            self.inner.lock().render_sibling_backoff_until =
                                shim::timer_ns().saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                        }
                    }
                }
            }
        }
        Ok(prepared_ts)
    }
    /// Steady-state SKSM preparation fast path: verify backlog, graph, sibling, bulk, target,
    /// mesh, TVB, and pool readiness under a single `Queue::inner` lock. Returns `false` if any
    /// resource requires allocation, growth, target retirement sweep, or backlog scanning so the
    /// caller runs the unlocked slow path.
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn prepare_sksm_fast_check(
        &self,
        min_room: usize,
        computes: bool,
        renders: bool,
        channels: usize,
        is_m5: bool,
        drop_tried: bool,
        max_g18_comp: Option<hal400::ComputePoolHwm>,
        max_m5_comp: Option<PoolGeometry>,
        max_g17p_comp: usize,
        render_targets: &[(SksmTargetLayout, uapi::drm_aurora_pkt_render)],
        need_m5_mesh: bool,
        need_g17p_mesh: bool,
        large_m5_render: bool,
        max_m5_rend: Option<PoolGeometry>,
        g17p_rend_blocks: usize,
        has_render_burst: &impl Fn() -> bool,
    ) -> bool {
        let mut g = self.inner.lock();
        for l in 0..LANES {
            if g.backlog[l].needs_grow(min_room).is_some() || !g.backlog[l].is_empty() {
                return false;
            }
        }
        if computes || renders {
            let now = fence::now_ns();
            if computes { g.last_use_ns[0] = now; }
            if renders { g.last_use_ns[1] = now; }
        }
        if g.closed != Closed::Open || self.vm.is_faulted() {
            return true;
        }
        let sib_backoff_ok = if renders && self.render_pairs > 1 {
            shim::timer_ns() >= g.render_sibling_backoff_until
        } else {
            false
        };
        if !render_sibling_fast_ready(
            self.render_pairs,
            renders,
            is_m5,
            g.render_sibling.is_some(),
            g.render_sibling_claimed,
            g.render_sibling_drop,
            drop_tried,
            sib_backoff_ok,
            self.render_stamp_slot.in_flight(),
            has_render_burst,
        ) {
            return false;
        }
        if computes {
            if g.sksm_compute.is_none() {
                return false;
            }
            if channels > 1
                && 1 + g.sksm_siblings.len() < channels
                && self.stamp_slot.in_flight() > 0
                && shim::timer_ns() >= g.sibling_backoff_until
            {
                return false;
            }
            let n_ch = 1 + g.sksm_siblings.len();
            for ch in 0..n_ch {
                let sc = if ch == 0 {
                    g.sksm_compute.as_deref_mut()
                } else {
                    g.sksm_siblings.get_mut(ch - 1).map(|s| &mut *s.graph)
                };
                let Some(sc) = sc else { return false; };
                if sc.bulk.is_none() {
                    return false;
                }
                if self.spec.is_hal400() {
                    if let Some(hwm) = max_g18_comp {
                        if let Some(p) = sc.grown_pool.as_mut() { p.note_need(hwm.blocks); }
                        if !sc.g18_hwm.is_some_and(|cur| {
                            cur.covers(&hwm) && sc.pool_blocks() >= cur.blocks
                        }) {
                            return false;
                        }
                    }
                } else if is_m5 {
                    if let Some(geom) = max_m5_comp {
                        if let Some(p) = sc.grown_pool.as_mut() { p.note_need(geom.blocks); }
                        if sc.pool_blocks() < geom.blocks {
                            return false;
                        }
                    }
                } else if max_g17p_comp > 0 && ch == 0 {
                    if let Some(p) = sc.grown_pool.as_mut() { p.note_need(max_g17p_comp); }
                    if sc.pool_blocks() < max_g17p_comp {
                        return false;
                    }
                }
            }
        }
        if renders {
            if g.sksm_render.is_none() {
                return false;
            }
            let want_tvb = g.want_tvb_promote || large_m5_render;
            let n_pairs = if g.render_sibling.is_some()
                && g.render_sibling_drop == SiblingDrop::None
                && sib_backoff_ok
            {
                2
            } else {
                1
            };
            for pair in 0..n_pairs {
                let in_flight = match pair {
                    0 => self.render_stamp_slot.in_flight(),
                    _ => g.render_sibling.as_ref().map_or(0, |s| s.slot.in_flight()),
                };
                let Ok(sr) = g.render_graph(pair) else { return false; };
                if sr.bulk.is_none() || sr.targets.has_retired() {
                    return false;
                }
                for (layout, _) in render_targets.iter() {
                    if !sr.targets.holds(layout) {
                        return false;
                    }
                }
                if need_m5_mesh && sr.mesh_storage.is_none() {
                    return false;
                }
                if is_m5 {
                    if sr.submitted != 0 && in_flight == 0 {
                        if sr.idle_heap_target().is_some() {
                            return false;
                        }
                        let promo_target = 77usize.min(sr.pb_layout.slots / 3);
                        let cur_grown = sr
                            .tvb_growth
                            .try_lock()
                            .map_or(promo_target, |tg| tg.grown);
                        let promoted = sr.tvb_blocks + cur_grown >= promo_target;
                        if m5_tvb_should_promote(
                            want_tvb,
                            promoted,
                            sr.submitted,
                            in_flight,
                            || {
                                sr.tvb_deferred.is_some_and(|t| {
                                    Instant::<Monotonic>::now() - t < TVB_GROWTH_RETRY
                                })
                            },
                            || sr.is_drained(),
                        ) {
                            return false;
                        }
                    }
                } else if need_g17p_mesh {
                    if sr.tvb_blocks + sr.tvb_growth.lock().grown < G17P_MESH_TVB_BLOCKS {
                        return false;
                    }
                } else if sr.g17p_auto_tvb_target().is_some() {
                    return false;
                }
                if is_m5 {
                    if let Some(geom) = max_m5_rend {
                        if let Some(p) = sr.plan_pool.as_mut() { p.note_need(geom.blocks); }
                        if !sr.plan_pool_holds(&geom) {
                            return false;
                        }
                    }
                } else if g17p_rend_blocks > 0 {
                    if let Some(p) = sr.plan_pool.as_mut() { p.note_need(g17p_rend_blocks); }
                    if g17p_rend_blocks > sr.g17p_pool_blocks() {
                        return false;
                    }
                }
            }
            if large_m5_render {
                g.want_tvb_promote = true;
            }
        }
        true
    }
    pub(super) fn ensure_sksm_compute_bulk_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, ch: usize,
    ) -> Result {
        let lay = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(()); }
            let sc = if ch == 0 { g.sksm_compute.as_deref() } else {
                g.sksm_siblings.get(ch - 1).map(|s| &*s.graph)
            };
            match sc {
                Some(sc) if sc.bulk.is_none() => sc.layout(),
                _ => return Ok(()),
            }
        };
        let mut pending_bulk = Some(SksmComputeBulk::new(ddev, &lay)?);
        if let Some(ref b) = pending_bulk {
            map_compute_bulk_client(&self.vm, &self.fw, &lay, b)?;
        }
        let res = {
            let mut g = self.inner.lock();
            let sc = if g.closed != Closed::Open || self.vm.is_faulted() {
                None
            } else if ch == 0 {
                g.sksm_compute.as_deref_mut()
            } else {
                g.sksm_siblings.get_mut(ch - 1).map(|s| &mut *s.graph)
            };
            let r = match sc {
                Some(sc) if sc.bulk.is_none() => sc.install_open_bulk(&mut pending_bulk),
                _ => Ok(()),
            };
            if pending_bulk.is_none() && r.is_ok() {
                self.arm_tvb_idle_work(TVB_SHRINK_IDLE_MS);
            }
            r
        };
        if let Some(unused) = pending_bulk {
            self.vm.unmap_internal_ranges(&lay.bulk_client_ranges());
            drop(unused);
            return res;
        }
        res
    }
    pub(super) fn ensure_sksm_render_bulk_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, pair: usize,
    ) -> Result {
        let lay = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(()); }
            let sr = if pair == 0 { g.sksm_render.as_deref() } else {
                g.render_sibling.as_ref().map(|s| &*s.graph)
            };
            match sr {
                Some(sr) if sr.bulk.is_none() => sr.layout(),
                _ => return Ok(()),
            }
        };
        let mut pending_bulk = Some(SksmRenderBulk::new(ddev, &self.fw, &lay)?);
        if let Some(ref b) = pending_bulk {
            map_render_bulk_client(&self.vm, &self.fw, &lay, b)?;
        }
        let res = {
            let mut g = self.inner.lock();
            let sr = if g.closed != Closed::Open || self.vm.is_faulted() {
                None
            } else if pair == 0 {
                g.sksm_render.as_deref_mut()
            } else {
                g.render_sibling.as_mut().map(|s| &mut *s.graph)
            };
            let r = match sr {
                Some(sr) if sr.bulk.is_none() => sr.install_open_bulk(&mut pending_bulk),
                _ => Ok(()),
            };
            if pending_bulk.is_none() && r.is_ok() {
                self.arm_tvb_idle_work(TVB_SHRINK_IDLE_MS);
            }
            r
        };
        if let Some(unused) = pending_bulk {
            self.vm.unmap_internal_ranges(&lay.bulk_client_ranges());
            drop(unused);
            return res;
        }
        res
    }
    #[inline(never)]
    pub(super) fn presize_new_g18_compute_sibling(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, sc: &mut SksmComputeGraph,
        hwm: hal400::ComputePoolHwm,
    ) -> Result {
        let mut pending = if sc.pool_blocks() < hwm.blocks {
            let dir_lanes = self.fw.g18_dir_lanes();
            let geom = PoolGeometry::g18(hwm.blocks, self.num_cores, dir_lanes)?;
            let bytes = geom.backing_bytes()? as u64;
            let pool0 = SksmPoolLayout::g18_with_blocks(
                false, 0, hwm.blocks, self.num_cores, dir_lanes,
            )?;
            if pool0.total as u64 != bytes {
                return Err(EINVAL);
            }
            let obj = self.alloc_sksm_pool_obj(
                ddev, false, 1, bytes, hwm.blocks, pool0.table_bytes, 0, false,
            )?;
            let pool = match SksmPoolLayout::g18_with_blocks(
                false, obj.gva, hwm.blocks, self.num_cores, dir_lanes,
            ) {
                Ok(p) => p,
                Err(e) => {
                    self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                    return Err(e);
                }
            };
            if let Err(e) = pool.seed_tables(obj.mem()) {
                self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                return Err(e);
            }
            Some((obj, pool.with_g18_compute_plan(hwm.chunk_demand)))
        } else {
            None
        };
        let (mut pending_obj, pool) = match pending.take() {
            Some((obj, pool)) => (Some(obj), pool),
            None => (
                None,
                SksmPoolLayout::g18_with_blocks(
                    false, sc.current_pool_gva(), sc.pool_blocks(), self.num_cores,
                    self.fw.g18_dir_lanes(),
                )?
                .with_g18_compute_plan(hwm.chunk_demand),
            ),
        };
        let res = sc.install_g18_pool_unlocked(
            self.vm.id, self.vm.asid(), &mut pending_obj, hwm, pool,
        );
        if let Some(unused) = pending_obj {
            self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
        }
        match res {
            Ok(Some(old)) => {
                self.vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                Ok(())
            }
            Ok(None) => Ok(()),
            Err(e) => Err(e),
        }
    }
    #[inline(never)]
    pub(super) fn prepare_g18_compute_pool_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, ch: usize,
        hwm: hal400::ComputePoolHwm,
    ) -> Result {
        let target = {
            let mut g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(()); }
            let sc = if ch == 0 { g.sksm_compute.as_deref_mut() } else {
                g.sksm_siblings.get_mut(ch - 1).map(|s| &mut *s.graph)
            };
            let Some(sc) = sc else { return Ok(()); };
            let old_bytes = sc.grown_pool.as_ref().map_or(0, |p| p.obj.bytes);
            if let Some(p) = sc.grown_pool.as_mut() { p.note_need(hwm.blocks); }
            match sc.g18_hwm {
                Some(cur) if cur.covers(&hwm) && sc.pool_blocks() >= cur.blocks => return Ok(()),
                Some(cur) => {
                    let next = cur.union(hwm, self.num_cores)?;
                    (
                        next, next.blocks > sc.pool_blocks(), sc.current_pool_gva(),
                        sc.pool_blocks(), old_bytes,
                    )
                }
                None => (
                    hwm, hwm.blocks > sc.pool_blocks(), sc.current_pool_gva(),
                    sc.pool_blocks(), old_bytes,
                ),
            }
        };
        let (target_hwm, need_alloc, cur_gva, cur_blocks, old_bytes) = target;
        let dir_lanes = self.fw.g18_dir_lanes();
        let (mut pending_obj, pool) = if need_alloc {
            let geom = PoolGeometry::g18(target_hwm.blocks, self.num_cores, dir_lanes)?;
            let bytes = geom.backing_bytes()? as u64;
            let pool0 = SksmPoolLayout::g18_with_blocks(
                false, 0, target_hwm.blocks, self.num_cores, dir_lanes,
            )?;
            if pool0.total as u64 != bytes {
                return Err(EINVAL);
            }
            let obj = self.alloc_sksm_pool_obj(
                ddev, false, ch, bytes, target_hwm.blocks, pool0.table_bytes, old_bytes, ch == 0,
            )?;
            let pool = match SksmPoolLayout::g18_with_blocks(
                false, obj.gva, target_hwm.blocks, self.num_cores, dir_lanes,
            ) {
                Ok(p) => p.with_g18_compute_plan(target_hwm.chunk_demand),
                Err(e) => {
                    self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                    return Err(e);
                }
            };
            if let Err(e) = pool.seed_tables(obj.mem()) {
                self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                return Err(e);
            }
            (Some(obj), pool)
        } else {
            let pool = SksmPoolLayout::g18_with_blocks(
                false, cur_gva, cur_blocks, self.num_cores, dir_lanes,
            )?
            .with_g18_compute_plan(target_hwm.chunk_demand);
            (None, pool)
        };
        let deadline =
            fence::now_ns().saturating_add(u64::from(self.wait_timeout_ms()) * 1_000_000);
        let res: Result<Option<GrownPool>> = loop {
            let (step, wait_fence) = {
                let mut g = self.inner.lock();
                if g.closed != Closed::Open || self.vm.is_faulted() { break Ok(None); }
                let slot = if ch == 0 { Some(self.stamp_slot.clone()) } else {
                    g.sksm_siblings.get(ch - 1).map(|s| s.slot.clone())
                };
                let sc = if ch == 0 { g.sksm_compute.as_deref_mut() } else {
                    g.sksm_siblings.get_mut(ch - 1).map(|s| &mut *s.graph)
                };
                match sc {
                    Some(sc) => {
                        let effective_pool = if pending_obj.is_some() {
                            pool
                        } else {
                            match SksmPoolLayout::g18_with_blocks(
                                false, sc.current_pool_gva(), sc.pool_blocks(), self.num_cores,
                                dir_lanes,
                            ) {
                                Ok(p) => p.with_g18_compute_plan(target_hwm.chunk_demand),
                                Err(e) => break Err(e),
                            }
                        };
                        (
                            sc.install_g18_pool_unlocked(
                                self.vm.id, self.vm.asid(), &mut pending_obj, target_hwm,
                                effective_pool,
                            ),
                            slot.and_then(|s| s.latest_pending()),
                        )
                    }
                    None => break Ok(None),
                }
            };
            match step {
                Ok(old) => break Ok(old),
                Err(e) if e == EAGAIN => {
                    let left_ms = deadline.saturating_sub(fence::now_ns()) / 1_000_000;
                    if left_ms == 0 || !self.fw.is_healthy() { break Err(EAGAIN); }
                    if let Some(f) = wait_fence {
                        if let Err(we) = shim::fence_wait(f.raw(), left_ms.min(50) as u32) {
                            if we == EINTR || we == ERESTARTSYS { break Err(we); }
                        }
                    } else { fsleep(Delta::from_micros(50)); }
                }
                Err(e) => break Err(e),
            }
        };
        let installed = need_alloc && pending_obj.is_none();
        if let Some(unused) = pending_obj {
            self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
        }
        if let Some(old) = res? {
            self.vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
        }
        if installed {
            self.fw.arm_sksm_idle_shrink(Delta::from_nanos(COMPUTE_OPEN_IDLE_NS as i64));
        }
        Ok(())
    }
    pub(super) fn presize_new_compute_sibling(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, sc: &mut SksmComputeGraph,
        geom: PoolGeometry,
    ) -> Result {
        if sc.pool_blocks() >= geom.blocks { return Ok(()); }
        let bytes = geom.backing_bytes()?;
        let dir_lanes = self.fw.g18_dir_lanes();
        let pool0 = SksmPoolLayout::for_spec(
            self.spec, false, 0, geom.blocks, self.num_cores, dir_lanes,
        )?;
        if pool0.total != bytes {
            return Err(EINVAL);
        }
        let obj = self.alloc_sksm_pool_obj(
            ddev, false, 1, bytes as u64, geom.blocks, pool0.table_bytes, 0, false,
        )?;
        let pool = match SksmPoolLayout::for_spec(
            self.spec, false, obj.gva, geom.blocks, self.num_cores, dir_lanes,
        ) {
            Ok(p) => p,
            Err(e) => {
                self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                return Err(e);
            }
        };
        if let Err(e) = pool.seed_tables(obj.mem()) {
            self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
            return Err(e);
        }
        let mut pending = Some(obj);
        let res = sc.install_pool_unlocked(
            self.vm.id, self.vm.asid(), &mut pending, geom.blocks, pool,
        );
        if let Some(unused) = pending {
            self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
        }
        match res {
            Ok(Some(old)) => {
                self.vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                Ok(())
            }
            Ok(None) => Ok(()),
            Err(e) => Err(e),
        }
    }
    pub(super) fn presize_new_render_sibling(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, sr: &mut SksmRenderGraph,
        render_targets: &[(SksmTargetLayout, uapi::drm_aurora_pkt_render)], need_m5_mesh: bool,
        max_m5_rend: Option<PoolGeometry>, g17p_blocks: usize,
    ) -> Result {
        if !self.spec.is_m5_family() {
            let (pair0_blocks, pair0_peak) = {
                let g = self.inner.lock();
                g.sksm_render.as_deref().map_or((sr.tvb_blocks, 0), |p0| {
                    let blocks = p0.tvb_blocks.saturating_add(p0.tvb_growth.lock().grown);
                    (blocks, p0.g17p_live_peak_blocks(blocks))
                })
            };
            if pair0_blocks > sr.tvb_blocks {
                let tvb_presize = (|| -> Result {
                    let chunk = (TVB_EXTENSION_BLOCKS as u64).saturating_mul(sr.tvb_stride);
                    let (arena_bytes, free_bytes, chunk_free_bytes) =
                        self.fw.target_arena_tvb_room(chunk, 0x8000);
                    let (grown_blocks, grown_heaps) = self.fw.g17p_tvb_budget_snapshot();
                    let next_heaps = grown_heaps.saturating_add(1);
                    let want_total = g17p_sibling_tvb_target(
                        pair0_blocks, pair0_peak, sr.tvb_blocks, arena_bytes, free_bytes,
                        chunk_free_bytes, sr.tvb_stride, grown_blocks, next_heaps, 2,
                    ).ok_or(ENOSPC)?;
                    let max_total = sr.pb_layout.slots.saturating_sub(1);
                    let target_total = want_total.min(max_total);
                    let add = target_total.saturating_sub(sr.tvb_blocks);
                    if add > 0 {
                        let need_bytes = (add as u64).saturating_mul(sr.tvb_blk_bytes as u64);
                        let fits = ddev.registration_data_with(|reg| {
                            reg.ledger.growth_fits(need_bytes)
                                && reg.ledger.fits(need_bytes, shim::mem_headroom)
                        });
                        if !fits {
                            return Err(ENOMEM);
                        }
                        let since = shim::timer_ns();
                        let count = add.div_ceil(TVB_EXTENSION_BLOCKS);
                        let mut made = PendingExtensions { vm: &self.vm, exts: KVec::new() };
                        let mut added = KVec::new();
                        sr.tvb_growth.lock().exts.reserve(count, GFP_KERNEL)?;
                        made.exts.reserve(count, GFP_KERNEL)?;
                        added.reserve(add, GFP_KERNEL)?;
                        tvb_chunks(add, false, |n| {
                            let ext = GrownObj::new_blocks(
                                ddev, &self.fw, &self.vm, n, sr.tvb_blk_bytes, sr.tvb_stride,
                            )?;
                            let gva = ext.gva;
                            if let Err(PushError(ext)) = made.exts.push_within_capacity(ext) {
                                ext.discard(&self.vm);
                                return Err(EIO);
                            }
                            for i in 0..n as u64 {
                                added.push_within_capacity(gva + i * sr.tvb_stride)
                                    .map_err(|_| EIO)?;
                            }
                            Ok(())
                        })?;
                        let mut guard = sr.tvb_growth.lock();
                        let _gate = self.fw.kick_gate(true)?.ok_or(EAGAIN)?;
                        if !self.fw.is_healthy() { return Err(EAGAIN); }
                        sr.install_tvb_growth(sr.tvb_blocks, &added, true, true)?;
                        made.commit(&mut guard, added.len());
                        sr.tvb_last_pub_ns = shim::coarse_now_ns();
                        sr.note_heap(
                            tvb::HeapEventKind::IdleGrow, since, sr.tvb_blocks, added.len(), true,
                            sr.heap_words(),
                        );
                        drop(guard);
                        self.arm_tvb_idle_work(TVB_SHRINK_IDLE_MS);
                    }
                    Ok(())
                })();
                if let Err(e) = tvb_presize {
                    if e != EAGAIN {
                        let mut g = self.inner.lock();
                        g.render_sibling_tvb_pressure = true;
                        g.render_sibling_tvb_pressure_streak =
                            g.render_sibling_tvb_pressure_streak.saturating_add(1);
                    }
                    return Err(e);
                }
            }
        }
        if g17p_blocks > sr.g17p_pool_blocks() {
            if g17p_blocks > crate::rt::G17P_MAX_BLOCKS { return Err(EINVAL); }
            let pool0 = SksmPoolLayout::g17p_with_blocks(true, 0, g17p_blocks);
            let bytes = pool0.total as u64;
            /* Optional: never vacates another queue's pool for it. */
            let obj = self.alloc_sksm_pool_obj(
                ddev, true, 1, bytes, g17p_blocks, pool0.table_bytes, 0, false,
            )?;
            let pool = SksmPoolLayout::g17p_with_blocks(true, obj.gva, g17p_blocks);
            if let Err(e) = pool.seed_tables(obj.mem()) {
                self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                return Err(e);
            }
            let mut pending = Some(obj);
            let res = sr.install_render_pool_unlocked(
                self.vm.id, self.vm.asid(), &mut pending, g17p_blocks, pool,
            );
            if let Some(unused) = pending {
                self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
            }
            match res {
                Ok(Some(old)) => self.vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]),
                Ok(None) => {}
                Err(e) => return Err(e),
            }
        }
        for (layout, _) in render_targets.iter() {
            let plan = sr.targets
                .plan_growth_unlocked(&self.fw, &self.vm, layout).map_err(|r| r.err)?;
            if let Some(plan) = plan {
                // First: a grown object that is dropped, not discarded, stays mapped in the VM.
                let mut discard_out = KVec::with_capacity(3, GFP_KERNEL)?;
                let alloc = plan.allocate(ddev, &self.fw, &self.vm).map_err(|r| r.err)?;
                sr.targets.install_growth(alloc, None, &mut discard_out);
                for obj in discard_out { obj.discard(&self.vm); }
            }
        }
        if need_m5_mesh && sr.mesh_storage.is_none() {
            let bytes = crate::target::MESH_STORAGE_CHUNKS * crate::target::MESH_STORAGE_CHUNK;
            sr.mesh_storage = Some(GrownObj::new_mesh_storage(ddev, &self.fw, &self.vm, bytes)?);
        }
        if let Some(geom) = max_m5_rend {
            if !sr.plan_pool_holds(&geom) {
                m5_render_pool_fits(&geom)?;
                let bytes = geom.backing_bytes()? as u64;
                let dir_lanes = self.fw.g18_dir_lanes();
                let pool0 = SksmPoolLayout::for_spec(
                    self.spec, true, 0, geom.blocks, self.num_cores, dir_lanes,
                )?;
                if pool0.total as u64 != bytes {
                    return Err(EINVAL);
                }
                let obj = self.alloc_sksm_pool_obj(
                    ddev, true, 1, bytes, geom.blocks, pool0.table_bytes, 0, false,
                )?;
                let pool = match SksmPoolLayout::for_spec(
                    self.spec, true, obj.gva, geom.blocks, self.num_cores, dir_lanes,
                ) {
                    Ok(p) if self.spec.is_hal400() => p.with_g18_render_chunks(geom.g18_chunks),
                    Ok(p) => p,
                    Err(e) => {
                        self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                        return Err(e);
                    }
                };
                let seeded = if pool.total as u64 != bytes { Err(EINVAL) } else {
                    pool.seed_tables(obj.mem())
                };
                if let Err(e) = seeded {
                    self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                    return Err(e);
                }
                let mut pending = Some(obj);
                let res = sr.install_render_pool_unlocked(
                    self.vm.id, self.vm.asid(), &mut pending, geom.blocks, pool,
                );
                if let Some(unused) = pending {
                    self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
                }
                match res {
                    Ok(Some(old)) => {
                        self.vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                    }
                    Ok(None) => {}
                    Err(e) => return Err(e),
                }
            }
        }
        Ok(())
    }
    /// Vacates this queue's own drained dynamic pool on primary graph `idx == 0` to break
    /// hold-and-wait deadlocks when growing an existing pool under VA contention.
    fn self_vacate_own_pool(&self, render: bool) -> Option<(GrownPool, Arc<Vm>, bool)> {
        if !self.fw.is_healthy()
            || self.fw.is_classic_recovering()
            || self.fw.is_sleep_paused_or_parked()
        {
            return None;
        }
        let has_old = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || g.destroyed || g.kept_any() || self.vm.is_faulted() {
                return None;
            }
            if render {
                g.sksm_render.as_deref().is_some_and(|sr| {
                    sr.holds_dynamic_plan_pool()
                        && sr.bulk.is_some()
                        && self.render_stamp_slot.in_flight() == 0
                        && sr.is_drained()
                        && sr.pool_settled()
                        && sr.m5_install_end.is_none()
                        && !sr.ctx.killed()
                        && !self.fw.channel_ack_pending(&sr.qids(), true)
                        && self.render_stamp_slot.kept_since().is_none()
                        && !(!sr.is_m5 && self.render_stamp_slot.traversal_running())
                })
            } else {
                g.sksm_compute.as_deref().is_some_and(|sc| {
                    sc.grown_pool.is_some()
                        && sc.bulk.is_some()
                        && self.stamp_slot.in_flight() == 0
                        && sc.is_drained()
                        && sc.pool_settled()
                        && sc.m5_install_end.is_none()
                        && !sc.ctx.killed()
                        && !self.fw.channel_ack_pending(&[sc.qid], true)
                        && self.stamp_slot.kept_since().is_none()
                        && !(!sc.is_m5 && self.stamp_slot.traversal_running())
                })
            }
        };
        if !has_old {
            return None;
        }
        let _gate = self.fw.try_enter_kick_gate()?;
        if self.fw.is_sleep_paused_or_parked() {
            return None;
        }
        let mut g = self.inner.lock();
        if g.closed != Closed::Open || g.destroyed || g.kept_any() || self.vm.is_faulted() {
            return None;
        }
        let old = if render {
            let sr = g.sksm_render.as_deref_mut()?;
            if self.render_stamp_slot.in_flight() != 0
                || sr.ctx.killed()
                || self.fw.channel_ack_pending(&sr.qids(), true)
                || self.render_stamp_slot.kept_since().is_some()
                || (!sr.is_m5 && self.render_stamp_slot.traversal_running())
            {
                return None;
            }
            sr.vacate_plan_pool(false)?
        } else {
            let sc = g.sksm_compute.as_deref_mut()?;
            if self.stamp_slot.in_flight() != 0
                || sc.ctx.killed()
                || self.fw.channel_ack_pending(&[sc.qid], true)
                || self.stamp_slot.kept_since().is_some()
                || (!sc.is_m5 && self.stamp_slot.traversal_running())
            {
                return None;
            }
            sc.vacate_grown_pool()?
        };
        Some((old, self.vm.clone(), render))
    }

    /// Reserves GPU VA and allocates a dynamic SKSM pool (`GrownObj`) with unified pressure
    /// reclaim across all SKSM chips (M5/M6 and G17P).
    ///
    /// Reserves VA before charging memory or allocating/zeroing pages. On VA contention
    /// (`ENOSPC`) for primary pools (`allow_vacate == true`), reclaims in strict order:
    /// 1. Drained idle sibling pools (render or compute).
    /// 2. Caller's own drained old pool (avoiding hold-and-wait deadlock during growth).
    /// 3. Oldest drained idle primary pool (render or compute) from another open client.
    /// 4. Bounded interruptible wait before failing cleanly.
    ///
    /// Never holds `sksm_pool_arenas` or `sksm_park_turn` across firmware release waits, page
    /// allocation/zeroing, or sleeps.
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn alloc_sksm_pool_obj(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        render: bool,
        idx: usize,
        bytes: u64,
        blocks: usize,
        table_bytes: usize,
        old_bytes: u64,
        allow_vacate: bool,
    ) -> Result<GrownObj> {
        let trace_err = |e: Error| {
            self.fw.trace_pool_refused(bytes, blocks, old_bytes, render, idx != 0, e);
            e
        };
        let top_down = !render;
        let align = crate::target::sksm_pool_align(&self.fw);
        let va = match crate::target::PoolVaGuard::reserve(&self.fw, bytes, align, top_down) {
            Ok(va) => va,
            Err(e) if e == ENOSPC && allow_vacate => {
                if !self.spec.is_m5_family() {
                    self.fw.note_g17p_pool_pressure();
                }
                let me = core::ptr::from_ref(self);
                let wait_ns = (u64::from(self.wait_timeout_ms()) * 1_000_000)
                    .max(G17P_PRESSURE_WAIT_NS);
                let deadline = fence::now_ns().saturating_add(wait_ns);
                let try_drop_and_reserve = |old: GrownPool,
                                            vm: Arc<Vm>,
                                            was_render: bool|
                 -> Result<Option<crate::target::PoolVaGuard>> {
                    vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                    let _turn = self.fw.sksm_park_turn().lock();
                    drop(old);
                    if was_render {
                        self.fw.note_render_pools_vacated(1, false);
                    }
                    match crate::target::PoolVaGuard::reserve(&self.fw, bytes, align, top_down) {
                        Ok(va) => Ok(Some(va)),
                        Err(err) if err == ENOSPC => Ok(None),
                        Err(err) => Err(err),
                    }
                };
                let mut reserved: Option<crate::target::PoolVaGuard> = None;
                let mut wait_err = ENOSPC;
                loop {
                    if !self.fw.is_healthy() || self.vm.is_faulted() {
                        break;
                    }
                    let seen = self.fw.progress_observe();
                    // 1. Reclaim drained idle sibling pools first.
                    if let Some((old, vm, was_render)) =
                        reclaim::vacate_one_sksm_pool(&self.fw, me, render, true)
                    {
                        match try_drop_and_reserve(old, vm, was_render) {
                            Ok(Some(va)) => { reserved = Some(va); break; }
                            Ok(None) => continue,
                            Err(err) => { wait_err = err; break; }
                        }
                    }
                    // 2. Self-vacate caller's own drained old pool before evicting primaries.
                    if idx == 0 {
                        if let Some((old, vm, was_render)) = self.self_vacate_own_pool(render) {
                            match try_drop_and_reserve(old, vm, was_render) {
                                Ok(Some(va)) => { reserved = Some(va); break; }
                                Ok(None) => continue,
                                Err(err) => { wait_err = err; break; }
                            }
                        }
                    }
                    // 3. Reclaim oldest drained idle primary pool from another open client.
                    if let Some((old, vm, was_render)) =
                        reclaim::vacate_one_sksm_pool(&self.fw, me, render, false)
                    {
                        match try_drop_and_reserve(old, vm, was_render) {
                            Ok(Some(va)) => { reserved = Some(va); break; }
                            Ok(None) => continue,
                            Err(err) => { wait_err = err; break; }
                        }
                    }
                    // Retry once in case another queue released VA concurrently.
                    match crate::target::PoolVaGuard::reserve(&self.fw, bytes, align, top_down) {
                        Ok(va) => { reserved = Some(va); break; }
                        Err(err) if err == ENOSPC => {}
                        Err(err) => { wait_err = err; break; }
                    }
                    // 4. Bounded interruptible wait.
                    let now = fence::now_ns();
                    if now >= deadline {
                        if render { self.fw.note_render_pool_pressure_timeout(); }
                        break;
                    }
                    if shim::cond_resched_or_fatal() {
                        wait_err = EINTR;
                        break;
                    }
                    let slice_ns = deadline.saturating_sub(now).min(2_000_000);
                    match self.fw.progress_wait(seen, slice_ns) {
                        Ok(None) => {}
                        Ok(Some(f)) => {
                            let ms = slice_ns.div_ceil(1_000_000).clamp(1, 2) as u32;
                            if let Err(we) = shim::fence_wait(f.raw(), ms) {
                                if we == EINTR || we == ERESTARTSYS {
                                    wait_err = we;
                                    break;
                                }
                            }
                        }
                        Err(_) => fsleep(Delta::from_micros(500)),
                    }
                }
                match reserved {
                    Some(va) => va,
                    None => return Err(trace_err(wait_err)),
                }
            }
            Err(e) => return Err(trace_err(e)),
        };
        GrownObj::new_sksm_pool_with_va(ddev, &self.fw, &self.vm, va, bytes, table_bytes, render)
            .map_err(trace_err)
    }

    #[inline(never)]
    pub(super) fn prepare_sksm_pool_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, render: bool, idx: usize,
        m5_geom: Option<PoolGeometry>, blocks: usize,
    ) -> Result {
        loop {
        let (need, old_bytes, g18_state) = {
            let mut g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(()); }
            if render {
                let sr = if idx == 0 { g.sksm_render.as_deref_mut() } else {
                    g.render_sibling.as_mut().map(|s| &mut *s.graph)
                };
                match sr {
                    Some(sr) => {
                        let old = sr.plan_pool.as_ref().map_or(0, |p| p.obj.bytes);
                        let cur_blocks = sr.plan_pool.as_ref().map_or(0, |p| p.blocks);
                        let cur_gva = sr.plan_pool.as_ref().map_or(0, |p| p.obj.gva);
                        if let Some(p) = sr.plan_pool.as_mut() { p.note_need(blocks); }
                        (
                            m5_geom
                                .map_or(blocks > sr.g17p_pool_blocks(), |gm| !sr.plan_pool_holds(&gm)),
                            old,
                            (cur_blocks, cur_gva, sr.g18_chunks),
                        )
                    }
                    None => (false, 0, (0, 0, 0)),
                }
            } else {
                let sc = if idx == 0 { g.sksm_compute.as_deref_mut() } else {
                    g.sksm_siblings.get_mut(idx - 1).map(|s| &mut *s.graph)
                };
                match sc {
                    Some(sc) => {
                        let old = sc.grown_pool.as_ref().map_or(0, |p| p.obj.bytes);
                        if let Some(p) = sc.grown_pool.as_mut() { p.note_need(blocks); }
                        (sc.pool_blocks() < blocks, old, (0, 0, 0))
                    }
                    None => (false, 0, (0, 0, 0)),
                }
            }
        };
        if !need { return Ok(()); }
        let allow_vacate = idx == 0;
        let (mut pending_obj, pool, target_blocks) = if let Some(geom) = m5_geom {
            let dir_lanes = self.fw.g18_dir_lanes();
            let (cur_blocks, cur_gva, cur_chunks) = g18_state;
            let is_g18_render = render && self.spec.is_hal400();
            let target_blocks = if is_g18_render {
                geom.blocks.max(cur_blocks)
            } else {
                geom.blocks
            };
            let target_chunks = if is_g18_render {
                geom.g18_chunks.max(cur_chunks)
            } else {
                0
            };
            if is_g18_render && cur_blocks >= target_blocks && cur_gva != 0 {
                let pool = SksmPoolLayout::g18_with_blocks(
                    true, cur_gva, cur_blocks, self.num_cores, dir_lanes,
                )?
                .with_g18_render_chunks(target_chunks);
                (None, pool, target_blocks)
            } else {
                let geom = if is_g18_render && target_blocks != geom.blocks {
                    PoolGeometry::g18_render(
                        target_blocks, target_chunks, self.num_cores, dir_lanes,
                    )?
                } else {
                    geom
                };
                let req_bytes = geom.backing_bytes().unwrap_or(0) as u64;
                let trace_err = |e: Error| {
                    self.fw.trace_pool_refused(
                        req_bytes, target_blocks, old_bytes, render, idx != 0, e,
                    );
                    e
                };
                if render { m5_render_pool_fits(&geom).map_err(trace_err)?; }
                let bytes = geom.backing_bytes().map_err(trace_err)? as u64;
                let pool0 = SksmPoolLayout::for_spec(
                    self.spec, render, 0, geom.blocks, self.num_cores, dir_lanes,
                ).map_err(trace_err)?;
                if pool0.total as u64 != bytes {
                    return Err(trace_err(EINVAL));
                }
                let obj = self.alloc_sksm_pool_obj(
                    ddev, render, idx, bytes, geom.blocks, pool0.table_bytes, old_bytes,
                    allow_vacate,
                )?;
                let pool = match SksmPoolLayout::for_spec(
                    self.spec, render, obj.gva, geom.blocks, self.num_cores, dir_lanes,
                ) {
                    Ok(p) if is_g18_render => p.with_g18_render_chunks(target_chunks),
                    Ok(p) => p,
                    Err(e) => {
                        self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                        return Err(e);
                    }
                };
                if let Err(e) = pool.seed_tables(obj.mem()) {
                    self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                    return Err(e);
                }
                (Some(obj), pool, target_blocks)
            }
        } else {
            if blocks > crate::rt::G17P_MAX_BLOCKS { return Err(EINVAL); }
            let pool0 = SksmPoolLayout::g17p_with_blocks(render, 0, blocks);
            let bytes = pool0.total as u64;
            let table_bytes = pool0.table_bytes;
            let obj = self.alloc_sksm_pool_obj(
                ddev, render, idx, bytes, blocks, table_bytes, old_bytes, allow_vacate,
            )?;
            let pool = SksmPoolLayout::g17p_with_blocks(render, obj.gva, blocks);
            if let Err(e) = pool.seed_tables(obj.mem()) {
                self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                return Err(e);
            }
            (Some(obj), pool, blocks)
        };
        let had_alloc = pending_obj.is_some();
        let deadline =
            fence::now_ns().saturating_add(u64::from(self.wait_timeout_ms()) * 1_000_000);
        let res: Result<Option<GrownPool>> = loop {
            let (step, wait_fence) = {
                let mut g = self.inner.lock();
                if g.closed != Closed::Open || self.vm.is_faulted() { break Ok(None); }
                if render {
                    let slot = if idx == 0 { Some(self.render_stamp_slot.clone()) } else {
                        g.render_sibling.as_ref().map(|s| s.slot.clone())
                    };
                    let sr = if idx == 0 { g.sksm_render.as_deref_mut() } else {
                        g.render_sibling.as_mut().map(|s| &mut *s.graph)
                    };
                    match sr {
                        Some(sr) => (
                            sr.install_render_pool_unlocked(
                                self.vm.id, self.vm.asid(), &mut pending_obj, target_blocks, pool,
                            ),
                            slot.and_then(|s| s.latest_pending()),
                        ),
                        None => break Ok(None),
                    }
                } else {
                    let slot = if idx == 0 { Some(self.stamp_slot.clone()) } else {
                        g.sksm_siblings.get(idx - 1).map(|s| s.slot.clone())
                    };
                    let sc = if idx == 0 { g.sksm_compute.as_deref_mut() } else {
                        g.sksm_siblings.get_mut(idx - 1).map(|s| &mut *s.graph)
                    };
                    match sc {
                        Some(sc) => (
                            sc.install_pool_unlocked(
                                self.vm.id, self.vm.asid(), &mut pending_obj, target_blocks, pool,
                            ),
                            slot.and_then(|s| s.latest_pending()),
                        ),
                        None => break Ok(None),
                    }
                }
            };
            match step {
                Ok(old) => break Ok(old),
                Err(e) if e == EAGAIN => {
                    let left_ms = deadline.saturating_sub(fence::now_ns()) / 1_000_000;
                    if left_ms == 0 || !self.fw.is_healthy() { break Err(EAGAIN); }
                    if let Some(f) = wait_fence {
                        if let Err(we) = shim::fence_wait(f.raw(), left_ms.min(50) as u32) {
                            if we == EINTR || we == ERESTARTSYS { break Err(we); }
                        }
                    } else { fsleep(Delta::from_micros(50)); }
                }
                Err(e) => break Err(e),
            }
        };
        let installed = had_alloc && pending_obj.is_none();
        if let Some(unused) = pending_obj {
            self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
        }
        match res {
            Ok(old) => {
                if let Some(old) = old {
                    self.vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                }
                if installed {
                    if render && idx == 0 {
                        self.fw.note_render_pool_installed();
                    }
                    self.fw.arm_sksm_idle_shrink(Delta::from_nanos(COMPUTE_OPEN_IDLE_NS as i64));
                }
                return Ok(());
            }
            Err(e) if e == kernel::error::code::ESTALE && !had_alloc => continue,
            Err(e) => return Err(e),
        }
        }
    }
    /// Claims both engines for a submit (`[compute, render]`);
    /// [`Queue::prepare_kick_unlocked`] gives back the one it does not use. The idle shrink holds
    /// both while it unmaps what it took ([`Queue::run_tvb_idle_shrink`]).
    pub(super) fn claim_g17p_submit(&self) -> [Option<G17pCompPoolClaim<'_>>; 2] {
        [&self.g17p_comp_pool_claimed, &self.g17p_render_claimed].map(|c| {
            c.fetch_add(1, Ordering::AcqRel);
            Some(G17pCompPoolClaim(c))
        })
    }
    /// A submit claims the render (`render`) or compute engine of this queue.
    pub(super) fn g17p_claimed(&self, render: bool) -> bool {
        let c = if render { &self.g17p_render_claimed } else { &self.g17p_comp_pool_claimed };
        c.load(Ordering::Acquire) != 0
    }
    /// The compute QID this queue holds, or (SKSM) one taken now: a free one, or one an idle
    /// client parks for it. Called under the queue's submit claim, which keeps
    /// [`park_idle_queue`] away from it until the QID's graph is installed and kicked.
    ///
    /// The QID is published only under the queue lock and only on an open queue whose VM has not
    /// faulted: [`Queue::close_for_open_client`] closes the queue under that lock and waits for
    /// the submit claim, so it either sees the QID and frees it, or this sees the queue closed
    /// and frees it here.
    pub(super) fn compute_qid(&self) -> Result<u32> {
        let held = self.qid();
        if held != NO_QID { return Ok(held); }
        let qid = self.park_retry(Park::Qid, || true, || self.fw.alloc_qid())?;
        let published = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() {
                Err(if self.vm.is_faulted() { EIO } else { ENODEV })
            } else {
                Ok(self.qid.compare_exchange(NO_QID, qid, Ordering::AcqRel, Ordering::Acquire))
            }
        };
        match published {
            Ok(Ok(_)) => Ok(qid),
            Ok(Err(held)) => {
                self.fw.free_qid(qid);
                Ok(held)
            }
            Err(e) => {
                self.fw.free_qid(qid);
                Err(e)
            }
        }
    }
    /// Runs `take` (a compute QID or render graph checkout); while it fails with `ENOSPC`
    /// because every one is taken (`full`), parks the least recently used idle one of another
    /// client and tries again, holding the park turn so that no other waiting client takes what
    /// it freed first. While none is idle (each mid-render or not retired yet), waits for one,
    /// as long as a submit may wait for the GPU (`wait_timeout_ms`, at least
    /// `G17P_PRESSURE_WAIT_NS`): with more clients rendering at once than slots, they take
    /// turns instead of failing.
    ///
    /// Where queues hold a second render graph, an idle one of any queue goes back first.
    pub(super) fn park_retry<T>(
        &self, park: Park, full: impl Fn() -> bool, mut take: impl FnMut() -> Result<T>,
    ) -> Result<T> {
        let wait_ns = (u64::from(self.wait_timeout_ms()) * 1_000_000).max(G17P_PRESSURE_WAIT_NS);
        let deadline = fence::now_ns().saturating_add(wait_ns);
        let siblings = second_graph_serves(park, self.render_pairs);
        let mut awaited = None;
        let mut turn = None;
        let mut not_full = 0u32;
        loop {
            let e = match take() {
                Err(e) if e == ENOSPC && (siblings || self.fw.is_sksm()) => e,
                res => return res,
            };
            if !self.fw.is_healthy() || self.vm.is_faulted() { return Err(e); }
            if siblings && awaited.is_none() {
                let waits = self.fw.first_graph_waits();
                waits.fetch_add(1, Ordering::AcqRel);
                awaited = Some(G17pCompPoolClaim(waits));
            }
            if turn.is_none() { turn = self.fw.sksm_park_turn().try_lock(); }
            let step = park_retry_step(
                full(), turn.is_some(), self.fw.sleep_paused(), self.fw.is_classic_recovering(),
                &mut not_full,
            );
            let parked = match step {
                ParkStep::Retry => continue,
                ParkStep::Fail => return Err(e),
                ParkStep::Wait => false,
                ParkStep::Park => {
                    /* Closed since the step was chosen: the next step looks again. */
                    self.fw.try_enter_kick_gate().is_some_and(|_gate| {
                        /* One second graph at a time: a GPU restart waits for the gate. It may be
                         * enough, and a queue that holds one is not parked. */
                        if siblings { self.reclaim_render_siblings(1); }
                        (siblings && !full())
                            || park_idle_queue(&self.fw, core::ptr::from_ref(self), park)
                    })
                }
            };
            if !parked {
                if fence::now_ns() >= deadline {
                    self.fw.note_queue_park_timeout();
                    return Err(e);
                }
                if shim::cond_resched_or_fatal() { return Err(EINTR); }
                /* Not holding the turn while it sleeps lets a client with a candidate park. */
                drop(turn.take());
                fsleep(Delta::from_micros(500));
            }
        }
    }
    /// Leaves the SKSM park/pool owner list before the queue frees anything it reaches.
    pub(super) fn unclaim_g17p_pools(&self) {
        let me = core::ptr::from_ref(self);
        self.fw.sksm_park_owners().lock().retain(|o| !core::ptr::eq(o.0, me));
    }
    #[inline(never)]
    pub(super) fn sweep_retired_targets(&self, pair: usize) -> Result {
        let has_retired = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(()); }
            let sr = match pair {
                0 => g.sksm_render.as_deref(),
                _ => g.render_sibling.as_ref().map(|s| &*s.graph),
            };
            sr.is_some_and(|sr| sr.targets.has_retired())
        };
        if has_retired {
            let mut swept = KVec::with_capacity(8, GFP_KERNEL)?;
            {
                let mut g = self.inner.lock();
                let sr = match pair {
                    0 => g.sksm_render.as_deref_mut(),
                    _ => g.render_sibling.as_mut().map(|s| &mut *s.graph),
                };
                if let Some(sr) = sr {
                    if sr.targets.has_retired() {
                        let (ta, fs) = sr.support_stamps();
                        sr.targets.take_retired(ta, fs, &mut swept);
                    }
                }
            }
            for obj in swept { obj.discard(&self.vm); }
        }
        Ok(())
    }
    #[inline(never)]
    pub(super) fn prepare_render_target_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, pair: usize,
        layout: &SksmTargetLayout, cmd_render: &uapi::drm_aurora_pkt_render,
    ) -> Result<bool> {
        let plan = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(false); }
            let sr = match pair {
                0 => g.sksm_render.as_deref(),
                _ => g.render_sibling.as_ref().map(|s| &*s.graph),
            };
            match sr {
                Some(sr) => sr.targets.plan_growth_unlocked(&self.fw, &self.vm, layout),
                None => return Ok(false),
            }
        };
        let plan = match plan {
            Ok(Some(p)) => p,
            Ok(None) => return Ok(true),
            Err(r) => {
                self.fw.warn_render_target(
                    r.err,
                    cmd_render,
                    &shim::RenderTargetBytes {
                        tilemap: layout.tilemap, record: layout.record, tpc: layout.tpc,
                        need: r.need, avail: r.avail,
                    },
                );
                return Err(r.err);
            }
        };
        // First: a grown object that is dropped, not discarded, stays mapped in the VM.
        let mut discard_out = KVec::with_capacity(3, GFP_KERNEL)?;
        let alloc = match plan.allocate(ddev, &self.fw, &self.vm) {
            Ok(a) => a,
            Err(r) => {
                self.fw.warn_render_target(
                    r.err,
                    cmd_render,
                    &shim::RenderTargetBytes {
                        tilemap: layout.tilemap, record: layout.record, tpc: layout.tpc,
                        need: r.need, avail: r.avail,
                    },
                );
                return Err(r.err);
            }
        };
        let leftover = {
            let mut g = self.inner.lock();
            let sr = match pair {
                0 => g.sksm_render.as_deref_mut(),
                _ => g.render_sibling.as_mut().map(|s| &mut *s.graph),
            };
            if let Some(sr) = sr {
                let busy = if sr.is_drained() { None } else { sr.last_target_stamp };
                sr.targets.install_growth(alloc, busy, &mut discard_out);
                None
            } else { Some(alloc) }
        };
        if let Some(alloc) = leftover { alloc.discard(&self.vm); }
        for obj in discard_out { obj.discard(&self.vm); }
        Ok(true)
    }
    #[inline(never)]
    pub(super) fn ensure_m5_mesh_storage(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, pair: usize,
    ) -> Result {
        let need_alloc = {
            let g = self.inner.lock();
            let sr = match pair {
                0 => g.sksm_render.as_deref(),
                _ => g.render_sibling.as_ref().map(|s| &*s.graph),
            };
            sr.is_some_and(|sr| sr.mesh_storage.is_none())
        };
        if need_alloc {
            let bytes = crate::target::MESH_STORAGE_CHUNKS * crate::target::MESH_STORAGE_CHUNK;
            let storage = GrownObj::new_mesh_storage(ddev, &self.fw, &self.vm, bytes)?;
            let leftover = {
                let mut g = self.inner.lock();
                let sr = match pair {
                    0 => g.sksm_render.as_deref_mut(),
                    _ => g.render_sibling.as_mut().map(|s| &mut *s.graph),
                };
                match sr {
                    Some(sr) if sr.mesh_storage.is_none() => {
                        sr.mesh_storage = Some(storage);
                        None
                    }
                    _ => Some(storage),
                }
            };
            if let Some(storage) = leftover { storage.discard(&self.vm); }
        }
        Ok(())
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn prepare_render_pair_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, pair: usize,
        render_targets: &[(SksmTargetLayout, uapi::drm_aurora_pkt_render)], need_m5_mesh: bool,
        need_g17p_mesh: bool, max_m5_rend: Option<PoolGeometry>, g17p_rend_blocks: usize,
    ) -> Result {
        let is_m5 = self.spec.is_m5_family();
        self.sweep_retired_targets(pair)?;
        for (layout, cmd_render) in render_targets.iter() {
            if !self.prepare_render_target_unlocked(ddev, pair, layout, cmd_render)? {
                return Ok(());
            }
        }
        if need_m5_mesh {
            self.ensure_m5_mesh_storage(ddev, pair)?;
        }
        self.prepare_tvb_unlocked(ddev, pair, need_g17p_mesh)?;
        if is_m5 {
            if let Some(geom) = max_m5_rend {
                self.prepare_sksm_pool_unlocked(ddev, true, pair, Some(geom), geom.blocks)?;
            }
        } else if g17p_rend_blocks > 0 {
            self.prepare_sksm_pool_unlocked(ddev, true, pair, None, g17p_rend_blocks)?;
        }
        Ok(())
    }
    #[inline(never)]
    pub(super) fn prepare_tvb_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, pair: usize, mesh: bool,
    ) -> Result {
        let is_m5 = self.spec.is_m5_family();
        let generation = self.fw.reset_generation();
        let (
            growth, token, blocks, base_blocks, want, uncapped_target, blk_bytes, stride, before,
            strict, used_blocks,
        ) = {
            let mut attempt = 0u8;
            loop {
                let reclaim_bytes = {
                    let mut g = self.inner.lock();
                    let in_flight = match pair {
                        0 => self.render_stamp_slot.in_flight(),
                        _ => g.render_sibling.as_ref().map_or(0, |s| s.slot.in_flight()),
                    };
                    let want_tvb = g.want_tvb_promote;
                    let has_sibling = g.render_sibling.is_some();
                    let sibling_claimed = g.render_sibling_claimed;
                    let now_ns = shim::timer_ns();
                    let indep_recent = g.render_indep_demand_ns != 0
                        && now_ns.saturating_sub(g.render_indep_demand_ns) < G17P_SIBLING_IDLE_NS;
                    let pair0_blocks = if !is_m5 && pair == 1 {
                        g.sksm_render.as_deref().map_or(0, |p0| {
                            p0.tvb_blocks.saturating_add(p0.tvb_growth.lock().grown)
                        })
                    } else {
                        0
                    };
                    let Ok(sr) = g.render_graph(pair) else { return Ok(()); };
                    if is_m5 {
                        if sr.submitted == 0 || in_flight != 0 { return Ok(()); }
                        let target = if let Some(target) = sr.idle_heap_target() {
                            target
                        } else {
                            let promo_target = 77usize.min(sr.pb_layout.slots / 3);
                            let cur_grown =
                                sr.tvb_growth.try_lock().map_or(promo_target, |tg| tg.grown);
                            let promoted = sr.tvb_blocks + cur_grown >= promo_target;
                            if m5_tvb_should_promote(
                                want_tvb,
                                promoted,
                                sr.submitted,
                                in_flight,
                                || {
                                    sr.tvb_deferred.is_some_and(|t| {
                                        Instant::<Monotonic>::now() - t < TVB_GROWTH_RETRY
                                    })
                                },
                                || sr.is_drained(),
                            ) {
                                promo_target
                            } else { return Ok(()); }
                        };
                        let guard = sr.tvb_growth.lock();
                        let blocks = sr.tvb_blocks + guard.grown;
                        if blocks >= target { return Ok(()); }
                        let inventory = sr.m5_inventory();
                        if target > sr.pb_layout.slots / 3
                            || !sr.pb_layout.m5_idle_inventory(inventory, blocks) {
                            return Ok(());
                        }
                        let listed = sr.pb_layout.m5_listed_blocks(inventory[0], inventory[2]);
                        if listed < blocks && self.fw.allow_fw_event_log() {
                            if let Some(dev) = self.fw.dev() {
                                dev_warn!(dev,
                                    "tiler heap {} of asid {} lists only {} of its {} blocks: {:?}\n",
                                    sr.slot_id, sr.mapped_asid, listed, blocks, inventory,
                                );
                            }
                        }
                        break (
                            sr.tvb_growth.clone(), sr.pb_token, blocks, sr.tvb_blocks,
                            target - blocks, target, sr.tvb_blk_bytes, sr.tvb_stride,
                            Some(inventory), false, 0,
                        );
                    }
                    let (target, uncapped_target, used_blocks) = if mesh {
                        (G17P_MESH_TVB_BLOCKS, G17P_MESH_TVB_BLOCKS, 0)
                    } else if let Some((target, used_blocks)) = sr.g17p_auto_tvb_sample() {
                        sr.tvb_peak_blocks = sr.tvb_peak_blocks.max(used_blocks);
                        // Automatic growth stays within chunk-usable free space above the arena
                        // reserve and `fair_share` across grown/growing render graphs (matching
                        // `drm/asahi` `growth_target`).
                        let self_grown = sr.tvb_growth.lock().grown;
                        let blocks = sr.tvb_blocks + self_grown;
                        let chunk = (TVB_EXTENSION_BLOCKS as u64).saturating_mul(sr.tvb_stride);
                        let (arena_bytes, free_bytes, chunk_free_bytes) =
                            self.fw.target_arena_tvb_room(chunk, 0x8000);
                        let (grown_blocks, grown_heaps) = self.fw.g17p_tvb_budget_snapshot();
                        let competing_heaps = if self_grown > 0 {
                            grown_heaps.max(1)
                        } else {
                            grown_heaps.saturating_add(1)
                        };
                        let min_heaps = g17p_tvb_min_heaps(
                            self.render_pairs, has_sibling, sibling_claimed, indep_recent,
                        );
                        let room = g17p_tvb_host_room(
                            target, blocks, sr.tvb_blocks, arena_bytes, free_bytes,
                            chunk_free_bytes, sr.tvb_stride, grown_blocks, competing_heaps,
                            min_heaps,
                        );
                        if room <= blocks {
                            if pair == 1
                                && g17p_sibling_tvb_starved(
                                    blocks, sr.tvb_blocks, pair0_blocks, used_blocks,
                                )
                            {
                                g.render_sibling_drop = SiblingDrop::Pressure;
                                g.render_sibling_tvb_pressure = true;
                                g.render_sibling_tvb_pressure_streak =
                                    g.render_sibling_tvb_pressure_streak.saturating_add(1);
                                return Err(ENOSPC);
                            }
                            sr.tvb_deferred = Some(Instant::<Monotonic>::now());
                            return Ok(());
                        }
                        (room, target, used_blocks)
                    } else { return Ok(()); };
                    let cur_blocks = sr.tvb_blocks + sr.tvb_growth.lock().grown;
                    let base = sr.tvb_blocks;
                    let need_bytes = target
                        .saturating_sub(cur_blocks)
                        .saturating_mul(sr.tvb_blk_bytes) as u64;
                    if attempt == 0 && need_bytes > 0 {
                        let need_reclaim = ddev.registration_data_with(|reg| {
                            (!reg.ledger.growth_fits(need_bytes)
                                || !reg.ledger.fits(need_bytes, shim::mem_headroom))
                                && reg.ledger.has_reclaimable_activity()
                        });
                        if need_reclaim {
                            Some(need_bytes)
                        } else {
                            match sr.tvb_growth(ddev, target, mesh) {
                                TvbStep::Grow { idle } => {
                                    let guard = sr.tvb_growth.lock();
                                    let blocks = sr.tvb_blocks + guard.grown;
                                    if blocks >= target { return Ok(()); }
                                    break (
                                        sr.tvb_growth.clone(), sr.pb_token, blocks, base,
                                        target - blocks, uncapped_target, sr.tvb_blk_bytes,
                                        sr.tvb_stride, None, mesh && idle, used_blocks,
                                    );
                                }
                                TvbStep::Defer
                                    if pair == 1
                                        && !mesh
                                        && g17p_sibling_tvb_starved(
                                            cur_blocks, base, pair0_blocks, used_blocks,
                                        ) =>
                                {
                                    g.render_sibling_drop = SiblingDrop::Pressure;
                                    g.render_sibling_tvb_pressure = true;
                                    g.render_sibling_tvb_pressure_streak =
                                        g.render_sibling_tvb_pressure_streak.saturating_add(1);
                                    return Err(ENOSPC);
                                }
                                _ => return Ok(()),
                            }
                        }
                    } else {
                        match sr.tvb_growth(ddev, target, mesh) {
                            TvbStep::Grow { idle } => {
                                let guard = sr.tvb_growth.lock();
                                let blocks = sr.tvb_blocks + guard.grown;
                                if blocks >= target { return Ok(()); }
                                break (
                                    sr.tvb_growth.clone(), sr.pb_token, blocks, base,
                                    target - blocks, uncapped_target, sr.tvb_blk_bytes,
                                    sr.tvb_stride, None, mesh && idle, used_blocks,
                                );
                            }
                            TvbStep::Defer
                                if pair == 1
                                    && !mesh
                                    && g17p_sibling_tvb_starved(
                                        cur_blocks, base, pair0_blocks, used_blocks,
                                    ) =>
                            {
                                g.render_sibling_drop = SiblingDrop::Pressure;
                                g.render_sibling_tvb_pressure = true;
                                g.render_sibling_tvb_pressure_streak =
                                    g.render_sibling_tvb_pressure_streak.saturating_add(1);
                                return Err(ENOSPC);
                            }
                            _ => return Ok(()),
                        }
                    }
                };
                if let Some(need_bytes) = reclaim_bytes {
                    ddev.registration_data_with(|reg| {
                        let adm = reg.ledger.headroom_admission(
                            need_bytes,
                            reg.ledger.reserve(),
                            shim::mem_headroom,
                        );
                        reg.idle.reclaim_for_growth(reg, Some(self.vm.uid()), need_bytes, adm);
                    });
                    attempt += 1;
                    continue;
                }
                return Ok(());
            }
        };
        let since = shim::timer_ns();
        let mut made = PendingExtensions { vm: &self.vm, exts: KVec::new() };
        let mut added = KVec::new();
        let admitted_with_reclaim = |bytes: u64| {
            ddev.registration_data_with(|reg| {
                let mut adm = reg.ledger.headroom_admission(
                    bytes,
                    reg.ledger.reserve(),
                    shim::mem_headroom,
                );
                if reg.ledger.growth_fits(bytes) && adm.shortfall == 0 {
                    return true;
                }
                if reg.ledger.has_reclaimable_activity() {
                    reg.idle.reclaim_for_growth(reg, Some(self.vm.uid()), bytes, adm);
                    adm = reg.ledger.headroom_admission(
                        bytes,
                        reg.ledger.reserve(),
                        shim::mem_headroom,
                    );
                    return reg.ledger.growth_fits(bytes) && adm.shortfall == 0;
                }
                false
            })
        };
        let prepared = (|| -> Result {
            let count = want.div_ceil(TVB_EXTENSION_BLOCKS);
            growth.lock().exts.reserve(count, GFP_KERNEL)?;
            made.exts.reserve(count, GFP_KERNEL)?;
            added.reserve(want, GFP_KERNEL)?;
            tvb_chunks(want, !strict, |n| {
                let allocate = if is_m5 {
                    let bytes = (n * blk_bytes) as u64;
                    if !admitted_with_reclaim(bytes) { return Err(ENOMEM); }
                    GrownObj::new_m5_blocks
                } else { GrownObj::new_blocks };
                let ext = allocate(ddev, &self.fw, &self.vm, n, blk_bytes, stride)?;
                let gva = ext.gva;
                if let Err(PushError(ext)) = made.exts.push_within_capacity(ext) {
                    ext.discard(&self.vm);
                    return Err(EIO);
                }
                for i in 0..n as u64 {
                    added.push_within_capacity(gva + i * stride).map_err(|_| EIO)?;
                }
                Ok(())
            })
        })();
        let mut g = self.inner.lock();
        if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(()); }
        let pair0_blocks = if !is_m5 && !mesh && pair == 1 {
            g.sksm_render.as_deref().map_or(0, |p0| {
                p0.tvb_blocks.saturating_add(p0.tvb_growth.lock().grown)
            })
        } else {
            0
        };
        let Ok(sr) = g.render_graph(pair) else { return Ok(()); };
        if sr.pb_token != token || !Arc::ptr_eq(&growth, &sr.tvb_growth) { return Ok(()); }
        let mut guard = growth.lock();
        let idle = sr.is_drained();
        let installed = prepared.and_then(|()| {
            let _gate = self.fw.kick_gate(true)?.ok_or(EAGAIN)?;
            if !self.fw.is_healthy() || self.fw.reset_generation() != generation
                || sr.tvb_blocks + guard.grown != blocks {
                return Err(EAGAIN);
            }
            if !idle && !ddev.registration_data_with(|reg| reg.ledger.growth_fits(0)) {
                return Err(ENOMEM);
            }
            if let Some(inventory) = before {
                if !idle || sr.m5_inventory() != inventory { return Err(EAGAIN); }
                sr.install_idle_heap(blocks, added.iter().copied(), inventory[2] as usize);
                // SAFETY: aligned control word of the drained graph under the kick gate.
                unsafe {
                    let reset = sr.pb_graph.cpu.add(SksmRenderGraph::M5_PB_RESET);
                    core::ptr::write_volatile(reset.cast(), 1u32.to_le());
                }
                shim::dsb_sy();
            } else {
                let reset_peak = idle && blocks.saturating_add(added.len()) >= uncapped_target;
                sr.install_tvb_growth(blocks, &added, idle, reset_peak)?;
            }
            made.commit(&mut guard, added.len());
            sr.tvb_last_pub_ns = shim::coarse_now_ns();
            Ok(())
        });
        let grew = installed.is_ok();
        sr.note_heap(
            tvb::HeapEventKind::IdleGrow, since, blocks, added.len(), grew, sr.heap_words(),
        );
        if should_defer_tvb(&installed, added.len(), want) {
            sr.tvb_deferred = Some(Instant::<Monotonic>::now());
        }
        drop(guard);
        if grew {
            self.arm_tvb_idle_work(TVB_SHRINK_IDLE_MS);
        }
        let sibling_starved = !is_m5 && !mesh && pair == 1 && !grew
            && matches!(installed, Err(e) if e != EAGAIN)
            && g17p_sibling_tvb_starved(blocks, base_blocks, pair0_blocks, used_blocks);
        if sibling_starved {
            g.render_sibling_drop = SiblingDrop::Pressure;
            g.render_sibling_tvb_pressure = true;
            g.render_sibling_tvb_pressure_streak =
                g.render_sibling_tvb_pressure_streak.saturating_add(1);
        }
        drop(g);
        if sibling_starved {
            return Err(ENOSPC);
        }
        if strict && idle { installed?; }
        Ok(())
    }

    pub(super) fn build_compute_sibling(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, claim: QuotaClaim,
    ) -> Result<ComputeSibling> {
        let qid = self.fw.alloc_qid()?;
        let slot = match Arc::pin_init(StampSlot::new(qid, self.vm.status_page_ptr()), GFP_KERNEL) {
            Ok(slot) => slot,
            Err(e) => { self.fw.free_qid(qid); return Err(e); }
        };
        slot.set_usage(self.usage.clone());
        slot.set_allowance(self.stamp_slot.allowance_ms());
        let graph = match SksmComputeGraph::checkout_or_create(
            ddev, &self.fw, &self.vm, self.spec, qid, &self.policy, self.owner_pid,
            self.sksm_ctx()?, &slot,
        ) {
            Ok(graph) => graph,
            Err(e) => {
                self.fw.finish_slot(qid);
                self.fw.free_qid(qid);
                return Err(e);
            }
        };
        Ok(ComputeSibling { graph, slot, claim: Some(claim) })
    }
    /// Gives back a compute channel, `failure` being the state of its context. Returns whether its
    /// graph went to the quarantine, which keeps the QID until the graph leaves it.
    pub(super) fn unbuild_compute_sibling(
        &self, mut sib: ComputeSibling, mut failure: SksmReleaseFailure,
    ) -> bool {
        let qid = sib.graph.qid;
        let kept = self.release_sksm_compute(sib.graph, &sib.slot, &mut sib.claim, &mut failure);
        if !kept { self.fw.free_qid(qid); }
        kept
    }
}
