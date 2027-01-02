// SPDX-License-Identifier: GPL-2.0-only

//! SKSM render graphs, bulk memory, QID ownership, and TVB/pool lifecycle.

use super::*;

pub(crate) struct SksmRenderGraph {
    pub(super) fw: Arc<Firmware>,
    pub(super) _retained_charge: gem::MemReservation,
    pub(crate) slot_id: u32,
    pub(super) is_m5: bool,
    pub(super) g17p_compact: bool,
    pub(super) is_v26b123: bool,
    pub(super) is_hal400: bool,
    pub(super) has_gtp: bool,
    pub(super) pb_initialized: bool,
    pub(super) mapped_vm_id: u32,
    pub(super) mapped_asid: u32,
    pub(super) stamp_base: u64,
    pub(super) last_reset_gen: u64,
    pub(super) needs_reconfig: bool,
    pub(super) ta_qid: u32,
    pub(crate) fs_qid: u32,
    pub(super) pb_slot: u32,
    pub(super) pb_token: u64,
    pub(super) fl_slot: u32,
    pub(super) fl_gen: u64,
    /// Reset generation at which `fl_ctrl + 0x54` was last known synced with `fl_state + 0`.
    pub(super) fl_synced_rgen: u64,
    pub(super) ta_kick_ring: FwObj,
    pub(super) ta_kick_gva: u64,
    pub(super) fs_kick_ring: FwObj,
    pub(super) fs_kick_gva: u64,
    pub(super) descriptors: FwObj,
    pub(super) template: Option<KVBox<template::TemplateSlot>>,
    pub(super) desc_gva: u64,
    pub(super) queues: FwObj,
    pub(super) previous_queues: Option<FwObj>,
    pub(super) binding_start: u64,
    pub(super) ta_qva: u64,
    pub(super) fs_qva: u64,
    pub(super) ta_support: FwObj,
    pub(super) fs_support: FwObj,
    pub(super) records: FwObj,
    pub(crate) ctx: ContextBinding<Arc<SksmContext>>,
    pub(super) pb_graph: Arc<FwObj>,
    pub(super) pb_page_list_client: u64,
    pub(super) pb_layout: cmd::PbLayout,
    pub(super) metrics: FwObj,
    pub(super) metrics_client_gva: u64,
    pub(super) pb_scratch_gva: u64,
    pub(super) pb_discard_gva: u64,
    pub(super) tvb_gva: u64,
    pub(super) tvb_blocks: usize,
    pub(super) tvb_blk_bytes: usize,
    pub(super) tvb_stride: u64,
    pub(super) tvb_growth: Arc<Mutex<tvb::Growth>>,
    /// Highest sampled G17P TVB demand in blocks since the last reset/shrink/reclaim.
    pub(super) tvb_peak_blocks: usize,
    pub(super) tvb_published: bool,
    pub(super) tvb_deferred: Option<Instant<Monotonic>>,
    pub(super) tvb_last_pub_ns: u64,
    pub(super) mesh_storage: Option<GrownObj>,
    pub(super) state_gva: u64,
    pub(super) target_rec_gva: u64,
    pub(super) target_bytes: usize,
    pub(super) tpc_gva: u64,
    pub(super) targets: SksmTargets,
    pub(super) fl_ctrl: FwObj,
    pub(super) fl_state: FwObj,
    pub(super) bulk: Option<SksmRenderBulk>,
    pub(super) bulk_scrub: BulkScrub,
    pub(super) rpool_bytes: usize,
    pub(super) plan_pool: Option<GrownPool>,
    pub(super) plan_pool_used: bool,
    /// Installed HAL400 render `PoolCtrl.chunks[1]` high-water mark (`0` when no pool).
    pub(super) g18_chunks: u32,
    /// When this graph last installed [`Self::plan_pool`] or published a render on it: the idle
    /// clock of [`vacate_open_g17p_render_pools`].
    pub(super) plan_pool_last_pub_ns: u64,
    pub(super) ta_item_prod: u32,
    pub(super) fs_item_prod: u32,
    pub(super) ta_rec_item_end: [Option<u32>; SKSM_RENDER_REC_SLOTS],
    pub(super) fs_rec_item_end: [Option<u32>; SKSM_RENDER_REC_SLOTS],
    pub(super) last_target_stamp: Option<u32>,
    pub(super) submitted: u64,
    pub(super) tiling: TilingWaits,
    pub(super) wn_since: Option<u64>,
    pub(super) room_since: Option<u64>,
    pub(super) obj_pred: u32,
    pub(super) m5_installed: bool,
    pub(super) m5_cfg_published: bool,
    pub(super) m5_install_end: Option<((u32, u32), u64, u64)>,
    pub(super) consume_since: Option<u64>,
    pub(super) policy: SksmPolicy,
    pub(super) owner_pid: u32,
    pub(super) started: u8,
    pub(super) registered: Option<u8>,
    pub(super) registered_sleep_epoch: u64,
    pub(super) cluster_affinity: u32,
    pub(super) aux_fb_dirty: [bool; SKSM_RENDER_SLOTS_MAX],
    pub(super) kill_cookie: u64,
    /// Persists firmware kill ack even if the rolling cookie ring wraps.
    pub(super) kill_acked: AtomicBool,
    /// Reset generation (+1) at which `ContextKilled` was first observed settled.
    pub(super) kill_ack_rgen: AtomicU64,
    pub(super) quarantine_rgen: u64,
    pub(super) quarantined_undrained: bool,
    pub(super) pinned_vm: Option<Arc<Vm>>,
    pub(super) quarantine_claim: Option<QuotaClaim>,
    pub(crate) held_until_stop: bool,
    pub(super) _qids: RenderQids,
}

pub(super) struct SksmRenderBulk {
    pub(super) state_obj: FwObj,
    pub(super) pb_aux: PinnedPages,
    pub(super) tvb: PinnedPages,
    pub(super) target_rec: FwObj,
    pub(super) target: PinnedPages,
    pub(super) rpool: Option<PinnedPages>,
    pub(super) _charge: gem::MemReservation,
}

pub(super) struct ReclaimedRenderBulk {
    pub(super) _bulk: SksmRenderBulk,
    pub(super) client_ranges: [(u64, u64); SKSM_RENDER_MAPS.len()],
    pub(super) plan_pool: Option<GrownPool>,
    pub(super) mesh_storage: Option<GrownObj>,
    pub(super) tvb_exts: KVec<GrownObj>,
    pub(super) targets: TakenTargets,
}

impl ReclaimedRenderBulk {
    #[inline(never)]
    pub(super) fn discard(mut self: KBox<Self>, vm: &Vm) {
        vm.unmap_internal_ranges(&self.client_ranges);
        while let Some(ext) = self.tvb_exts.pop() {
            ext.discard(vm);
        }
        if let Some(pp) = self.plan_pool.take() {
            vm.unmap_internal_ranges(&[(pp.obj.gva, pp.obj.bytes)]);
            drop(pp);
        }
        if let Some(ms) = self.mesh_storage.take() {
            ms.discard(vm);
        }
        self.targets.discard_in_place(vm);
        drop(self);
    }
}

pub(super) fn map_render_bulk_client(
    vm: &Vm, fw: &Firmware, lay: &SksmRenderLayout, bulk: &SksmRenderBulk,
) -> Result {
    let (tvb_blocks, tvb_blk_bytes, tvb_stride) = lay.tvb_geometry();
    let target_bytes = lay.target_bytes();
    let (_, rpool_bytes) = lay.range(RendObj::Pool);
    for m in SKSM_RENDER_MAPS.iter().filter(|m| m.bulk) {
        let src = match m.obj {
            RendObj::State => MapPages::Pages(&bulk.state_obj.pages),
            RendObj::PbScratch => MapPages::Pages(bulk.pb_aux.range(0, 4 * PAGE_SIZE)?),
            RendObj::PbDiscard => MapPages::Pages(bulk.pb_aux.range(4 * PAGE_SIZE, 2 * PAGE_SIZE)?),
            RendObj::Tvb => MapPages::Blocks {
                pages: bulk.tvb.pages(), n: tvb_blocks, blk: tvb_blk_bytes, stride: tvb_stride,
            },
            RendObj::TargetRec => MapPages::Pages(&bulk.target_rec.pages),
            RendObj::Tpc => MapPages::Pages(bulk.target.range(0, target_bytes)?),
            RendObj::Pool => match (lay.pool(), &bulk.rpool) {
                (Some(pool), Some(mem)) => MapPages::SplitCachedTail {
                    pages: mem.range(0, rpool_bytes as usize)?,
                    table_bytes: pool.table_bytes,
                },
                _ => MapPages::None,
            },
            _ => MapPages::None,
        };
        if let Err(e) = map_graph_range(
            Some(vm), fw, lay.range(m.obj), m.perm(lay.is_m5), LowerMap::None, src,
        ) {
            vm.unmap_internal_ranges(&lay.bulk_client_ranges());
            return Err(e);
        }
    }
    Ok(())
}

impl SksmRenderBulk {
    #[inline(never)]
    pub(super) fn new(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Firmware, lay: &SksmRenderLayout,
    ) -> Result<Self> {
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, lay.pinned_bytes() as u64)
        });
        let dev = {
            let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
            bound_dev.as_raw()
        };
        let (state_gva, state_bytes) = lay.range(RendObj::State);
        let state_obj = fw.alloc_fw_obj_with_lower_wc_nosync(state_bytes as usize, state_gva)?;
        let pb_aux = PinnedPages::new(dev, SKSM_PB_AUX_BYTES)?;
        let tvb = PinnedPages::new(dev, lay.tvb_bytes())?;
        let (target_gva, target_rec_bytes) = lay.range(RendObj::TargetRec);
        let target_rec =
            fw.alloc_fw_obj_with_lower_wc_nosync(target_rec_bytes as usize, target_gva)?;
        let target = PinnedPages::new(dev, lay.target_bytes())?;
        let rpool = match lay.pool() {
            Some(pool) => {
                let mem = PinnedPages::new(dev, pool.total)?;
                pool.seed_tables(&mem)?;
                Some(mem)
            }
            None => None,
        };
        Ok(Self { state_obj, pb_aux, tvb, target_rec, target, rpool, _charge: charge })
    }
}

pub(super) struct RenderQids {
    pub(super) fw: Arc<Firmware>,
    pub(super) ta: u32,
    pub(super) fs: u32,
}

impl Drop for RenderQids {
    fn drop(&mut self) { self.fw.free_qid(self.ta); self.fw.free_qid(self.fs); }
}

impl SksmRenderGraph {
    #[inline]
    pub(super) fn layout(&self) -> SksmRenderLayout {
        SksmRenderLayout::new_for_compact_hal(
            self.pb_layout, self.g17p_compact, self.has_gtp, self.is_hal400,
            crate::fw::sksm_render_pair_of(self.ta_qid),
        )
    }
    pub(super) fn client_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        self.layout().client_ranges()
    }
    pub(super) fn lower_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] { self.layout().lower_ranges() }
    pub(super) fn pages_of(&self, obj: RendObj) -> Result<MapPages<'_>> {
        let bulk = || self.bulk.as_ref().ok_or(EINVAL);
        Ok(match obj {
            RendObj::TaKickRing => MapPages::Pages(&self.ta_kick_ring.pages),
            RendObj::FsKickRing => MapPages::Pages(&self.fs_kick_ring.pages),
            RendObj::Descriptors => MapPages::Pages(&self.descriptors.pages),
            RendObj::State => MapPages::Pages(&bulk()?.state_obj.pages),
            RendObj::PbPageList => MapPages::Pages(
                self.pb_graph .pages_slice(self.pb_layout.pages_off, self.pb_layout.page_bytes),
            ),
            RendObj::Metrics => MapPages::Pages(&self.metrics.pages),
            RendObj::PbScratch => MapPages::Pages(bulk()?.pb_aux.range(0, 4 * PAGE_SIZE)?),
            RendObj::PbDiscard => {
                MapPages::Pages(bulk()?.pb_aux.range(4 * PAGE_SIZE, 2 * PAGE_SIZE)?)
            }
            RendObj::Tvb => MapPages::Blocks {
                pages: bulk()?.tvb.pages(), n: self.tvb_blocks, blk: self.tvb_blk_bytes,
                stride: self.tvb_stride,
            },
            RendObj::TargetRec => MapPages::Pages(&bulk()?.target_rec.pages),
            RendObj::Tpc => MapPages::Pages(bulk()?.target.range(0, self.target_bytes)?),
            RendObj::Pool => match (self.layout().pool(), &bulk()?.rpool) {
                (Some(pool), Some(mem)) => MapPages::SplitCachedTail {
                    pages: mem.range(0, self.rpool_bytes)?,
                    table_bytes: pool.table_bytes,
                },
                _ => MapPages::None,
            },
        })
    }
    pub(super) fn map_ranges(&self, vm: &Vm, with_lower: bool) -> Result {
        let lay = self.layout();
        for m in SKSM_RENDER_MAPS.iter() {
            let need_lower =
                m.lower || (self.is_m5 && self.g17p_compact && matches!(m.obj, RendObj::Metrics));
            map_graph_range(
                Some(vm), &self.fw, lay.range(m.obj), m.perm(self.is_m5),
                m.lower_map(self.is_m5, with_lower && need_lower), self.pages_of(m.obj)?,
            )?;
        }
        Ok(())
    }
    pub(super) fn map_bulk_lower(&self) -> Result {
        let lay = self.layout();
        for m in SKSM_RENDER_MAPS.iter().filter(|m| m.bulk && m.lower) {
            map_graph_range(
                None, &self.fw, lay.range(m.obj), ClientPerm::None,
                m.lower_map(self.is_m5, true), self.pages_of(m.obj)?,
            )?;
        }
        Ok(())
    }
    pub(super) fn free_bulk(&mut self) {
        if let Some(bulk) = self.bulk.take() {
            let ranges = self.layout().bulk_lower_ranges();
            release_after_unmap(|| self.fw.unmap_lower_ranges(&ranges), bulk);
            self.bulk_scrub.dropped();
        }
    }
    pub(crate) fn scrub_given_back(&mut self) {
        if self.bulk.is_none() { return; }
        let Some(gen) = self.bulk_scrub.begin() else { return; };
        let ranges = self.layout().bulk_lower_ranges();
        self.fw.unmap_lower_ranges(&ranges);
        let ok = self.scrub_bulk().is_ok() && self.map_bulk_lower().is_ok();
        if ok {
            self.fw.sync_and_tlbi_fw();
        } else {
            self.fw.unmap_lower_ranges(&ranges);
        }
        self.bulk_scrub.finish(gen, ok);
    }
    pub(super) fn restore_bulk(&mut self, ddev: &AuroraDrmDevice<kernel::drm::Registered>) -> Result {
        if self.bulk.is_some() { return Ok(()); }
        let lay = self.layout();
        self.bulk = Some(SksmRenderBulk::new(ddev, &self.fw, &lay)?);
        if let Err(e) = self.map_bulk_lower() { self.free_bulk(); return Err(e); }
        self.bulk_scrub.fresh();
        if self.is_m5 {
            let (tvb_blocks, tvb_blk_bytes, _) = lay.tvb_geometry();
            self.fw.sksm_install_pb_desc(
                self.pb_slot, self.pb_page_list_client,
                (tvb_blocks * (tvb_blk_bytes / 0x8000)) as u32,
            );
        }
        self.fw.sync_and_tlbi_fw();
        Ok(())
    }
    #[inline(never)]
    pub(super) fn reclaim_open_bulk_take(&mut self) -> Option<KBox<ReclaimedRenderBulk>> {
        if self.bulk.is_none() || !self.is_drained() || !self.pool_settled()
            || !self.fw.is_healthy() || self.fw.stopped() || self.fw.is_classic_recovering()
            || self.fw.is_sleep_paused_or_parked()
        {
            return None;
        }
        // The backlog worker may wait for the queue lock held here, so this must not reclaim.
        let slot = KBox::<ReclaimedRenderBulk>::new_uninit(GFP_NOWAIT).ok()?;
        let fw = self.fw.clone();
        // Unpublish TVB before releasing freelist/bulk so no firmware TVB-grow worker can
        // commit an extension concurrently, and hold the kick gate across freelist release
        // so `stage_c_drain()` waits instead of stopping firmware mid-release. Lock order
        // matches `reply_tvb` and `shrink_grown_tvb_take`: `tvb_growth` -> nonblocking gate.
        let _gate = {
            let _growth = self.tvb_growth.lock();
            let gate = fw.try_enter_kick_gate()?;
            if fw.is_sleep_paused_or_parked() {
                return None;
            }
            if self.tvb_published {
                fw.unregister_tvb(self.pb_slot, self.pb_token);
                self.tvb_published = false;
            }
            gate
        };
        if self.plan_pool_used {
            if !self.release_freelist_if_needed() {
                return None;
            }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
            self.plan_pool_used = false;
        }
        drop(_gate);
        let (grown, tvb_exts) = self.tvb_growth.lock().take_grown();
        self.note_heap(
            tvb::HeapEventKind::Reclaim, shim::timer_ns(), self.tvb_blocks + grown, 0, true,
            self.heap_words(),
        );
        self.tvb_deferred = None;
        self.tvb_peak_blocks = 0;
        self.tvb_last_pub_ns = 0;
        self.pb_initialized = false;
        self.pb_token = self.fw.next_pb_token();
        self.needs_reconfig = true;
        self.fw.clear_idle_fl_slot(self.slot_id);
        let plan_pool = self.plan_pool.take();
        self.g18_chunks = 0;
        if !self.is_m5 {
            if let Some(ref p) = plan_pool {
                self.fw.note_vacated_pool(
                    self.mapped_asid, self.fl_slot, p.fl_gen, p.obj.gva, p.obj.bytes,
                    crate::fw::VacatedPoolKind::RenderBulkReclaim,
                );
            }
        }
        let mesh_storage = self.mesh_storage.take();
        let targets = self.targets.take_all();
        let bulk = self.bulk.take()?;
        let lay = self.layout();
        self.fw.unmap_lower_ranges(&lay.bulk_lower_ranges());
        self.bulk_scrub.dropped();
        Some(slot.write(ReclaimedRenderBulk {
            _bulk: bulk,
            client_ranges: lay.bulk_client_ranges(),
            plan_pool,
            mesh_storage,
            tvb_exts,
            targets,
        }))
    }
    pub(super) fn install_open_bulk(&mut self, bulk: &mut Option<SksmRenderBulk>) -> Result {
        let lay = self.layout();
        let taken = bulk.take().ok_or(EINVAL)?;
        self.bulk = Some(taken);
        if let Err(e) = self.map_bulk_lower() {
            self.fw.unmap_lower_ranges(&lay.bulk_lower_ranges());
            self.bulk_scrub.dropped();
            *bulk = self.bulk.take();
            return Err(e);
        }
        let mut block_gvas = [0u64; 48];
        let n = self.tvb_blocks.min(block_gvas.len());
        for (i, bva) in block_gvas.iter_mut().take(n).enumerate() {
            *bva = self.tvb_gva + (i as u64) * self.tvb_stride;
        }
        // SAFETY: `pb_graph.cpu` covers `pb_graph.size` bytes (`>= pb_layout.bytes()`).
        let pb = unsafe { core::slice::from_raw_parts_mut(self.pb_graph.cpu, self.pb_graph.size) };
        let pages = match cmd::encode_sksm_pb_shrink(pb, self.pb_layout, &block_gvas[..n]) {
            Ok(pages) => pages,
            Err(e) => {
                self.fw.unmap_lower_ranges(&lay.bulk_lower_ranges());
                self.bulk_scrub.dropped();
                *bulk = self.bulk.take();
                return Err(e);
            }
        };
        self.clean_reset_heap();
        self.fw.sksm_install_pb_desc(self.pb_slot, self.pb_page_list_client, pages);
        if let Some(pool) = lay.pool() {
            pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fl_synced_rgen = self.fw.reset_generation();
        }
        self.bulk_scrub.fresh();
        self.bulk_scrub.mapped();
        self.aux_fb_dirty = [true; SKSM_RENDER_SLOTS_MAX];
        self.pb_initialized = false;
        self.needs_reconfig = true;
        self.tvb_peak_blocks = 0;
        self.tvb_last_pub_ns = shim::coarse_now_ns();
        self.fw.sync_and_tlbi_fw();
        Ok(())
    }
    pub(super) fn g17p_pool_blocks(&self) -> usize {
        match self.plan_pool.as_ref() {
            Some(p) => p.blocks,
            None => self.layout().pool().map_or(0, |p| p.blocks),
        }
    }
    pub(super) fn release_freelist_if_needed(&self) -> bool {
        if let Some(posted_seq) = self.fw.claim_idle_fl_slot(self.slot_id) {
            let released = self.fw.wait_sksm_devctl_seq_consumed(posted_seq);
            if !released { self.ctx.poison(); }
            released
        } else {
            self.ctx.release_freelist(self.fl_gen, self.fl_slot)
        }
    }
    pub(super) fn install_render_pool_unlocked(
        &mut self, vm_id: u32, asid: u32, obj: &mut Option<GrownObj>, blocks: usize,
        pool: SksmPoolLayout,
    ) -> Result<Option<GrownPool>> {
        if self.mapped_vm_id != vm_id { return Err(EINVAL); }
        let already = if self.is_m5 {
            self.plan_pool.as_ref().is_some_and(|p| {
                p.blocks >= blocks && (!self.is_hal400 || self.g18_chunks >= pool.g18_chunks[1])
            })
        } else { self.g17p_pool_blocks() >= blocks };
        if already { return Ok(None); }
        let reuse_g18 = obj.is_none();
        if reuse_g18 {
            let matches_pool = self
                .plan_pool
                .as_ref()
                .is_some_and(|p| p.blocks >= blocks && p.obj.gva == pool.gva);
            if !self.is_hal400 || !matches_pool {
                return Err(kernel::error::code::ESTALE);
            }
        }
        if self.plan_pool_used && (!self.is_drained() || !self.pool_settled()) {
            return Err(EAGAIN);
        }
        if self.plan_pool_used {
            if !self.release_freelist_if_needed() { return Err(EIO); }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
        }
        if reuse_g18 {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fw.sync_and_tlbi_fw();
            self.g18_chunks = pool.g18_chunks[1];
            if let Some(p) = self.plan_pool.as_mut() {
                p.fl_gen = self.fl_gen;
            }
            self.plan_pool_used = false;
            self.plan_pool_last_pub_ns = shim::coarse_now_ns();
            return Ok(None);
        }
        let obj = obj.take().ok_or(EINVAL)?;
        let gva = obj.gva;
        if self.is_m5 {
            if self.plan_pool.is_some() {
                pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            } else {
                let mut submitted = [0u8; 8];
                self.fl_state.sync_for_cpu(0, 64);
                // SAFETY: `fl_state` is a 16 KiB coherent DMA page; the host counter is at +0.
                unsafe {
                    core::ptr::copy_nonoverlapping(self.fl_state.cpu, submitted.as_mut_ptr(), 8);
                }
                pool.reinstall_m5_completed(
                    &self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state, submitted,
                );
            }
            self.fw.sync_and_tlbi_fw();
            self.fw.log_m5_render_pool_grown(self.fs_qid, asid, blocks, gva);
        } else {
            /* Both first/re-install of a wide render pool (after vacate/bulk-reclaim/rebind)
             * and replacing a drained G17P pool carry the monotonic host counter in `fl_state`
             * into `fl_ctrl`'s completed field, keeping both synchronized across pool reuse
             * and recovery (matches `pool.install()` on a brand-new graph where `fl_state`
             * starts at 0). */
            pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fl_synced_rgen = self.fw.reset_generation();
            self.fw.sync_and_tlbi_fw();
        }
        let old = self.plan_pool.replace(GrownPool::new(obj, blocks, self.fl_gen));
        self.g18_chunks = if self.is_hal400 { pool.g18_chunks[1] } else { 0 };
        if !self.is_m5 {
            if let Some(ref prev) = old {
                self.fw.note_vacated_pool(
                    asid, self.fl_slot, prev.fl_gen, prev.obj.gva, prev.obj.bytes,
                    crate::fw::VacatedPoolKind::RenderReplace,
                );
            }
        }
        self.plan_pool_used = false;
        self.plan_pool_last_pub_ns = shim::coarse_now_ns();
        Ok(old)
    }
    /// Whether this graph holds a dynamic render pool (`plan_pool`) placed in the shared SKSM
    /// pool arena (M5/M6 render pools, wide G17P render pools, or grown G17P RT render pools).
    pub(super) fn holds_dynamic_plan_pool(&self) -> bool {
        self.plan_pool.is_some()
    }
    /// Before a park ([`park_idle_queue`]): releases the free list of this drained graph in
    /// place, as before a pool goes back, so its release at the park needs nothing more of the
    /// firmware and cannot end in a quarantine that kills the still-open client's context.
    /// False, and the graph stays with its queue, when the firmware did not acknowledge.
    pub(super) fn settle_for_park(&mut self) -> bool {
        if !self.is_drained() || !self.pool_settled() || self.m5_install_end.is_some() {
            return false;
        }
        if self.plan_pool_used {
            if !self.release_freelist_if_needed() { return false; }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
            self.plan_pool_used = false;
        }
        true
    }
    /// Takes back a dynamic render pool from a drained graph across all SKSM chips (M5/M6 and
    /// G17P): firmware acknowledges the free-list release before anything is unmapped, the
    /// generation advances so the next render reconfigures the graph, and on non-wide G17P the
    /// fixed default pool is reinstalled. The caller unmaps and drops the returned pool outside
    /// the queue lock.
    pub(super) fn vacate_plan_pool(&mut self, idle: bool) -> Option<GrownPool> {
        if !self.holds_dynamic_plan_pool()
            || self.bulk.is_none()
            || !self.is_drained()
            || !self.pool_settled()
            || self.m5_install_end.is_some()
        {
            return None;
        }
        if self.plan_pool_used {
            if !self.release_freelist_if_needed() { return None; }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
            self.plan_pool_used = false;
        }
        self.fw.clear_idle_fl_slot(self.slot_id);
        if !self.is_m5 && !self.pb_layout.wide_render_pool {
            if let Some(pool) = self.layout().pool() {
                pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
                self.fl_synced_rgen = self.fw.reset_generation();
                self.fw.sync_and_tlbi_fw();
            }
        }
        let old = self.plan_pool.take();
        self.g18_chunks = 0;
        self.plan_pool_last_pub_ns = 0;
        if !self.is_m5 {
            if let Some(ref p) = old {
                let kind = if idle {
                    crate::fw::VacatedPoolKind::RenderIdleVacate
                } else {
                    crate::fw::VacatedPoolKind::RenderPressureVacate
                };
                self.fw.note_vacated_pool(
                    self.mapped_asid, self.fl_slot, p.fl_gen, p.obj.gva, p.obj.bytes, kind,
                );
            }
        }
        old
    }
    pub(super) fn plan_pool_holds(&self, geometry: &PoolGeometry) -> bool {
        self.plan_pool.as_ref().is_some_and(|p| {
            p.blocks >= geometry.blocks
                && (!self.is_hal400 || self.g18_chunks >= geometry.g18_chunks)
        })
    }
    /// Whether this render graph has every backing resource ready to execute a render with
    /// `layout`, `need_mesh`, and pool requirement (`m5_need` on M5/M6, `g17p_need` on G17P).
    pub(super) fn ready_for_render(
        &self,
        layout: &SksmTargetLayout,
        need_mesh: bool,
        m5_need: Option<&PoolGeometry>,
        g17p_need: usize,
    ) -> bool {
        let pool_holds = if self.is_m5 {
            m5_need.is_none_or(|g| self.plan_pool_holds(g))
        } else {
            g17p_need == 0 || self.g17p_pool_blocks() >= g17p_need
        };
        sksm_render_pair_ready(
            self.bulk.is_some(),
            self.targets.holds(layout),
            need_mesh,
            self.mesh_storage.is_some(),
            pool_holds,
        )
    }
    pub(super) fn note_heap(
        &self, kind: tvb::HeapEventKind, since: u64, blocks: usize, added: usize, granted: bool,
        words: tvb::HeapWords,
    ) {
        self.fw.note_heap(self.pb_slot, since, tvb::HeapEvent {
            kind, blocks: blocks as u16, added: added as u16, granted, words, ..Default::default()
        });
    }
    pub(super) fn heap_words(&self) -> tvb::HeapWords { tvb::HeapWords::read(&self.pb_graph, self.pb_layout) }
    /// Warns that a drained heap of `blocks` blocks lists only `listed` of them. `inventory` holds
    /// its total, committed, read and reset words before it grows.
    pub(super) fn warn_missing_blocks(&self, listed: usize, blocks: usize, inventory: [u32; 4]) {
        if !self.fw.allow_fw_event_log() { return; }
        let Some(dev) = self.fw.dev() else { return; };
        dev_warn!(dev,
            "tiler heap {} of asid {} lists only {} of its {} blocks: {:?}\n",
            self.slot_id, self.mapped_asid, listed, blocks, inventory,
        );
    }
    pub(super) fn publish_tvb(&self, vm: &Arc<Vm>) {
        self.fw.register_tvb(
            self.pb_slot,
            tvb::Owner {
                token: self.pb_token, asid: self.mapped_asid, generation: vm.asid_generation(),
                vm: vm.clone(), pb: self.pb_graph.clone(), pb_layout: self.pb_layout,
                growth: self.tvb_growth.clone(),
            },
        );
    }
    pub(super) fn unpublish_tvb(&mut self) {
        if self.tvb_published {
            let _growth = self.tvb_growth.lock();
            self.fw.unregister_tvb(self.pb_slot, self.pb_token);
            self.tvb_published = false;
        }
    }
    pub(crate) fn release_tvb_accounting(&mut self) {
        self.tvb_peak_blocks = 0;
        self.tvb_growth.lock().release_counted();
    }
    pub(crate) fn unbind_vm(&mut self, vm: &Vm) {
        self.unpublish_tvb();
        self.tvb_peak_blocks = 0;
        vm.unmap_internal_ranges(&self.client_ranges());
        self.targets.release(vm);
        let (_, exts) = self.tvb_growth.lock().take_grown();
        for ext in exts { ext.discard(vm); }
        self.tvb_last_pub_ns = 0;
        if let Some(pool) = self.plan_pool.take() {
            if !self.is_m5 {
                self.fw.note_vacated_pool(
                    vm.asid(), self.fl_slot, pool.fl_gen, pool.obj.gva, pool.obj.bytes,
                    crate::fw::VacatedPoolKind::RenderUnbind,
                );
            }
            vm.unmap_internal_ranges(&[(pool.obj.gva, pool.obj.bytes)]);
        }
        self.g18_chunks = 0;
        self.plan_pool_used = false;
        if let Some(storage) = self.mesh_storage.take() { storage.discard(vm); }
        if self.mapped_vm_id == vm.id {
            self.mapped_vm_id = 0;
            self.wn_since = None;
            self.room_since = None;
            self.consume_since = None;
        }
    }
    pub(super) fn support_stamps(&self) -> (u32, u32) {
        self.ta_support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
        self.fs_support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
        // SAFETY: `ta_support` & `fs_support` are PAGE_SIZE coherent DMA pages and
        // `SKSM_SUPPORT_STAMP_OFF + 64 <= PAGE_SIZE`.
        unsafe {
            (
                u32::from_le(core::ptr::read_volatile(
                    self.ta_support .cpu .add(SKSM_SUPPORT_STAMP_OFF) .cast::<u32>(),
                )),
                u32::from_le(core::ptr::read_volatile(
                    self.fs_support .cpu .add(SKSM_SUPPORT_STAMP_OFF) .cast::<u32>(),
                )),
            )
        }
    }
    pub(super) fn mesh_storage_register_noalloc(&self) -> Result<u64> {
        let storage = self.mesh_storage.as_ref().ok_or(ENOMEM)?;
        Ok((storage.gva & 0xffff_ffff_ffff) | (crate::target::MESH_STORAGE_CHUNKS << 48))
    }
    pub(super) const M5_PB_PEAK_PAGES: usize = 0x340;
    pub(super) const M5_PB_RESET: usize = 0x360;
    pub(super) fn m5_pb_word(&self, off: usize) -> u32 {
        // SAFETY: aligned words of the M5 PB control, kept by this graph.
        unsafe { u32::from_le(core::ptr::read_volatile(self.pb_graph.cpu.add(off).cast::<u32>())) }
    }
    pub(super) fn m5_inventory(&self) -> [u32; 4] {
        [0x300, 0x304, 0x308, Self::M5_PB_RESET].map(|o| self.m5_pb_word(o))
    }
    pub(super) fn idle_heap_target(&self) -> Option<usize> {
        if !self.is_drained() { return None; }
        let peak = self.m5_pb_word(Self::M5_PB_PEAK_PAGES);
        self.pb_layout.m5_idle_target(peak, self.tvb_blocks)?;
        let blocks = self.tvb_blocks + self.tvb_growth.try_lock()?.grown;
        let target = self.pb_layout.m5_idle_target(peak, blocks)?;
        if self.tvb_deferred.is_some_and(|t| Instant::<Monotonic>::now() - t < TVB_GROWTH_RETRY) {
            return None;
        }
        Some(target)
    }
    pub(super) fn install_idle_heap(
        &self, blocks: usize, added: impl ExactSizeIterator<Item = u64>, read: usize,
    ) {
        let base = self.pb_graph.cpu;
        let layout = self.pb_layout;
        let off = layout.pages_off;
        // SAFETY: the private state and block table end at the first client page.
        let header = unsafe { core::slice::from_raw_parts_mut(base, off) };
        let (total, pages) = layout.m5_idle_heap(header, blocks, added, read, |i, p| {
            // SAFETY: every inventory slot has space for all its aligned page words.
            unsafe { core::ptr::write_volatile(base.add(off + i * 4).cast::<u32>(), p.to_le()) }
        });
        self.pb_graph.clean_range(0, 0xc0);
        self.pb_graph.clean_range(0x4000, layout.slots * 8);
        self.pb_graph.clean_range(off, layout.page_bytes);
        shim::dsb_sy();
        put_u32(header, 0x300, total);
        self.pb_graph.clean_range(0x300, 64);
        shim::dsb_sy();
        put_u32(header, 0x304, total);
        self.pb_graph.clean_range(0x300, 64);
        shim::dsb_sy();
        self.fw.sksm_install_pb_desc(self.pb_slot, self.pb_page_list_client, pages);
    }
    pub(super) fn g17p_read_max_pages(&self) -> usize {
        if self.is_m5 {
            return 0;
        }
        self.pb_graph.sync_for_cpu(cmd::G17P_PB_MAX_PAGES_OFF, 64);
        // SAFETY: `pb_graph` covers `G17P_PB_CONTROL + 0x80`; firmware writes `max_pages` at +0x40.
        unsafe {
            u32::from_le(core::ptr::read_volatile(
                self.pb_graph.cpu.add(cmd::G17P_PB_MAX_PAGES_OFF).cast::<u32>(),
            )) as usize
        }
    }
    pub(super) fn g17p_live_peak_blocks(&self, blocks: usize) -> usize {
        let live = g17p_tvb_used_blocks(self.g17p_read_max_pages(), blocks);
        self.tvb_peak_blocks.max(live).min(blocks)
    }
    pub(super) fn g17p_auto_tvb_sample(&self) -> Option<(usize, usize)> {
        let blocks = self.tvb_blocks + self.tvb_growth.lock().grown;
        let max_blocks = self.pb_layout.normal_blocks;
        if blocks >= max_blocks { return None; }
        let since_bind = self.submitted.wrapping_sub(self.binding_start);
        if since_bind == 0 || (since_bind >= 8 && since_bind % 8 != 0) { return None; }
        if self.tvb_deferred.is_some_and(|t| Instant::<Monotonic>::now() - t < TVB_GROWTH_RETRY) {
            return None;
        }
        let used_pages = self.g17p_read_max_pages();
        let target = g17p_tvb_auto_target(used_pages, blocks, max_blocks)?;
        let used_blocks = g17p_tvb_used_blocks(used_pages, blocks);
        Some((target, used_blocks))
    }
    pub(super) fn g17p_auto_tvb_target(&self) -> Option<usize> {
        self.g17p_auto_tvb_sample().map(|(target, _)| target)
    }
    pub(super) fn tvb_growth(
        &mut self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, required: usize,
        mandatory: bool,
    ) -> TvbStep {
        let blocks = self.tvb_blocks + self.tvb_growth.lock().grown;
        if blocks >= required { return TvbStep::Hold; }
        let idle = self.is_drained();
        let now = Instant::<Monotonic>::now();
        let deferred = self.tvb_deferred.is_some_and(|t| now - t < TVB_GROWTH_RETRY);
        let bytes = ((required - blocks) * self.tvb_blk_bytes) as u64;
        let admitted = (idle && mandatory)
            || ddev.registration_data_with(|reg| {
                reg.ledger.growth_fits(bytes) && reg.ledger.fits(bytes, shim::mem_headroom)
            });
        let step = if mandatory { tvb_step(blocks, required, idle, deferred, admitted) } else {
            tvb_auto_step(blocks, required, idle, deferred, admitted)
        };
        if step == TvbStep::Defer { self.tvb_deferred = Some(now); }
        step
    }
    pub(super) fn install_tvb_growth(
        &self, blocks: usize, added: &[u64], idle: bool, reset_peak: bool,
    ) -> Result {
        let size = self.pb_graph.size;
        let before = self.heap_words();
        self.pb_graph.sync_for_cpu(cmd::G17P_PB_CONTROL, 64);
        self.pb_graph.sync_for_cpu(cmd::G17P_PB_BLOCK_TABLE, cmd::G17P_PB_BLOCK_SLOTS * 8);
        // SAFETY: `pb_graph` is the G17P PB graph `create` encoded, `size` bytes; this queue holds
        // the pair. The block table and control are read as firmware last wrote them.
        let pb = unsafe { core::slice::from_raw_parts_mut(self.pb_graph.cpu, size) };
        let grown = cmd::encode_sksm_pb_growth(pb, blocks, added, idle)?;
        self.pb_graph.clean_range(cmd::G17P_PB_BLOCK_TABLE, cmd::G17P_PB_BLOCK_SLOTS * 8);
        if grown.pages.is_some() {
            self.pb_graph.clean_range(0, 0xc0);
            self.pb_graph.clean_range(cmd::G17P_PB_PAGE_LIST, self.pb_layout.page_bytes);
        }
        shim::dsb_sy();
        put_u32(pb, cmd::G17P_PB_CONTROL, grown.total);
        self.pb_graph.clean_range(cmd::G17P_PB_CONTROL, 64);
        shim::dsb_sy();
        put_u32(pb, cmd::G17P_PB_CONTROL + 4, grown.total);
        self.pb_graph.clean_range(cmd::G17P_PB_CONTROL, 64);
        shim::dsb_sy();
        if reset_peak {
            // SAFETY: `pb_graph` covers `G17P_PB_CONTROL + 0x80` (WC mapping). Requesting a
            // firmware reset of `max_pages` (+0x40) via `Control::reset` (+0x60) is done only on
            // idle growths that met the uncapped target (and fresh sibling presizing), matching
            // `encode_sksm_pb_graph` / `reset_for_pool` and `drm/asahi` `sample_max_pages`.
            // Busy growths skip `+0x60` (matching `drm/asahi` `busy_target`), and share-capped
            // or partial idle growths also skip it so the unsupplied peak survives for retry.
            unsafe {
                let reset = self.pb_graph.cpu.add(cmd::G17P_PB_RESET_OFF);
                core::ptr::write_volatile(reset.cast(), 1u32.to_le());
            }
            self.pb_graph.clean_range(cmd::G17P_PB_RESET_OFF, 4);
            shim::dsb_sy();
        }
        if let Some(pages) = grown.pages {
            self.fw.sksm_install_pb_desc(self.pb_slot, self.pb_page_list_client, pages);
            let listed = pages as usize / cmd::G17P_PB_BLOCK_PAGES - added.len();
            if listed < blocks {
                let inventory = [before.total, before.committed, before.read, before.reset];
                self.warn_missing_blocks(listed, blocks, inventory);
            }
        }
        Ok(())
    }
    #[inline]
    pub(super) fn records_in_use(&self, bulk: &SksmRenderBulk) -> (u64, *mut u8, usize) {
        self.targets.records().unwrap_or((
            self.target_rec_gva, bulk.target_rec.cpu, bulk.target_rec.size,
        ))
    }
    #[inline]
    pub(super) fn tpc_in_use(&self) -> u64 { self.targets.tpc_va().unwrap_or(self.tpc_gva) }
    pub(crate) fn unbind_pinned_vm(&mut self) {
        if let Some(vm) = self.pinned_vm.take() {
            vm.release_quarantined_sksm_wns(self.fs_qid);
            vm.note_asid_fence(self.fw.control_fence());
            self.unbind_vm(&vm);
        }
    }
    pub(super) fn observe_kill_ack(&self, was_killed: impl Fn(u64) -> bool) -> bool {
        persist_kill_ack(&self.kill_acked, self.kill_cookie, was_killed)
    }

    /// Whether a deep sleep may stop firmware with this graph still in quarantine: its context is
    /// dead there, even if the graph is not fit for reuse. Leaves `kill_ack_rgen` alone, which
    /// only a sweep outside a recovery may set.
    pub(crate) fn lets_firmware_stop(&self, was_killed: impl Fn(u64) -> bool) -> bool {
        self.held_until_stop || self.observe_kill_ack(was_killed)
    }

    pub(crate) fn kill_scheduled(&self) -> bool {
        self.held_until_stop || self.kill_cookie != 0
    }

    pub(super) fn v26_counters_settled(&self) -> bool {
        !self.plan_pool_used || self.freelist_counters_settled()
    }

    pub(super) fn kill_cookie_seed(&self) -> u64 {
        (u64::from(self.fs_qid) + 1) | (self.submitted.wrapping_add(1) << 16) | (1u64 << 63)
    }

    pub(crate) fn hold_log_info(&self) -> (u32, u32, u64, u32, u32) {
        let (d_ta, d_fs) = self.read_pair_done();
        (
            self.fs_qid,
            self.mapped_asid,
            self.submitted,
            (self.ta_item_prod << 16) | (self.fs_item_prod & 0xffff),
            (d_ta << 16) | (d_fs & 0xffff),
        )
    }

    /// As [`SksmComputeGraph::begin_v26b123_kill_escalation`], for a render graph.
    pub(crate) fn begin_v26b123_kill_escalation(
        &mut self, cur_rgen: u64,
    ) -> Option<(Arc<SksmContext>, u64)> {
        if !self.is_v26b123 || self.held_until_stop || self.kill_cookie != 0 {
            return None;
        }
        let existing = self.ctx.kill_cookie();
        let ctx_killed = existing != 0;
        if !ctx_killed && cur_rgen <= self.quarantine_rgen {
            return None;
        }
        let drained = !ctx_killed && self.is_drained();
        let counters_settled = !ctx_killed && self.v26_counters_settled();
        if !sksm_v26b123_needs_kill_escalation(
            self.is_v26b123, self.held_until_stop, false, ctx_killed, drained, counters_settled,
            cur_rgen, self.quarantine_rgen,
        ) {
            return None;
        }
        if existing != 0 {
            self.kill_cookie = existing;
            self.kill_acked.store(false, Ordering::Release);
            self.kill_ack_rgen.store(0, Ordering::Release);
            return None;
        }
        let seed = self.kill_cookie_seed();
        self.kill_cookie = seed;
        self.kill_acked.store(false, Ordering::Release);
        self.kill_ack_rgen.store(0, Ordering::Release);
        Some((self.ctx.current().clone(), seed))
    }

    pub(crate) fn finish_v26b123_kill_escalation(
        &mut self, ctx: &Arc<SksmContext>, seed: u64, actual: u64,
    ) {
        if Arc::ptr_eq(self.ctx.current(), ctx) {
            sksm_finish_kill_escalation(
                &mut self.kill_cookie, &self.kill_acked, &self.kill_ack_rgen, seed, actual,
            );
        }
    }

    /// Whether an acked undrained `v26b123` graph should be moved to `held_until_stop` so
    /// quarantine sweeps and sleep settle stop polling it while keeping its slot held until
    /// firmware stops for good (`stopped() == crashed || halted`).
    pub(crate) fn should_hold_until_stop(
        &self, channel_ack_pending: bool, was_killed: impl Fn(u64) -> bool,
    ) -> bool {
        if !self.is_v26b123 || self.held_until_stop || self.kill_cookie == 0 {
            return false;
        }
        let acked = self.observe_kill_ack(was_killed);
        let v26_settled =
            !self.quarantined_undrained && self.is_drained() && self.v26_counters_settled();
        sksm_v26b123_hold_until_stop(
            self.is_v26b123, self.held_until_stop, true, v26_settled, acked, channel_ack_pending,
        )
    }

    pub(crate) fn can_reclaim(
        &self, cur_rgen: u64, stopped: bool, was_killed: impl Fn(u64) -> bool,
    ) -> bool {
        sksm_graph_can_reclaim(
            self.is_m5,
            self.is_v26b123,
            true,
            self.held_until_stop,
            self.quarantined_undrained,
            self.kill_cookie,
            self.ctx.killed(),
            &self.kill_acked,
            &self.kill_ack_rgen,
            self.quarantine_rgen,
            cur_rgen,
            stopped,
            self.plan_pool_used,
            self.queues_published(),
            || self.is_drained(),
            || self.pool_settled(),
            || self.freelist_counters_settled(),
            was_killed,
        )
    }
    pub(crate) fn qids(&self) -> [u32; 2] { [self.ta_qid, self.fs_qid] }
    pub(super) fn scrub_bulk(&self) -> Result {
        let bulk = self.bulk.as_ref().ok_or(EINVAL)?;
        bulk.pb_aux.zero(0, SKSM_PB_AUX_BYTES)?;
        bulk.tvb.zero(0, self.tvb_blocks * self.tvb_blk_bytes)?;
        bulk.target.zero(0, self.target_bytes)?;
        if let (Some(pool), Some(mem)) = (self.layout().pool(), &bulk.rpool) {
            mem.zero(pool.table_bytes, self.rpool_bytes.saturating_sub(pool.table_bytes))?;
            pool.reseed_tables(mem)?;
        }
        zero_fw_obj(&bulk.state_obj);
        zero_fw_obj(&bulk.target_rec);
        Ok(())
    }
    /// Writes back everything `encode_sksm_pb_shrink` resets, the control words last.
    pub(super) fn clean_reset_heap(&self) {
        let layout = self.pb_layout;
        self.pb_graph.clean_range(0, 0xc0);
        self.pb_graph.clean_range(layout.blocks_off(), layout.slots * 8);
        self.pb_graph.clean_range(layout.pages_off, layout.page_bytes);
        shim::dsb_sy();
        self.pb_graph.clean_range(layout.control_off(), 0x80);
        shim::dsb_sy();
    }
    pub(super) fn scrub_retained(&mut self) -> Result {
        if self.is_m5 {
            let parent = kick_entry_off(self.fw.qid_last_ts(self.ta_qid));
            zero_fw_obj_except(&self.ta_kick_ring, parent, 0x200);
            zero_fw_obj_except(&self.fs_kick_ring, parent, 0x200);
        } else {
            zero_fw_obj(&self.ta_kick_ring);
            zero_fw_obj(&self.fs_kick_ring);
        }
        zero_fw_obj(&self.descriptors);
        if let Some(t) = self.template.as_deref_mut() { t.forget_slots(); }
        zero_fw_obj(&self.metrics);
        let mut block_gvas = [0u64; 48];
        let n = self.tvb_blocks.min(block_gvas.len());
        for (i, bva) in block_gvas.iter_mut().take(n).enumerate() {
            *bva = self.tvb_gva + (i as u64) * self.tvb_stride;
        }
        // SAFETY: `pb_graph.cpu` covers `pb_graph.size` bytes, the PB graph `create` encoded.
        let pb = unsafe { core::slice::from_raw_parts_mut(self.pb_graph.cpu, self.pb_graph.size) };
        if self.is_m5 {
            rebind_m5_heap(pb, self.pb_layout, &block_gvas[..n])?;
            self.clean_reset_heap();
        } else {
            cmd::encode_sksm_pb_graph(
                pb, self.pb_layout, self.pb_graph.gpu_va, self.pb_page_list_client,
                self.metrics_client_gva, self.metrics.gpu_va, &block_gvas[..n], self.pb_scratch_gva,
                self.pb_discard_gva, self.pb_slot,
            );
            self.pb_graph.clean_all();
            self.cluster_affinity = 0;
        }
        Ok(())
    }
    pub(super) fn bind_vm(&mut self, vm: &Vm) -> Result {
        if self.mapped_vm_id == vm.id { return Ok(()); }
        if !self.bulk_scrub.usable() { return Err(EINVAL); }
        self.scrub_retained()?;
        self.bulk_scrub.mapped();
        self.map_ranges(vm, false)?;
        let (tvb_blocks, tvb_blk_bytes, _) = self.layout().tvb_geometry();
        self.fw.sksm_install_pb_desc(
            self.pb_slot, self.pb_page_list_client,
            (tvb_blocks * (tvb_blk_bytes / 0x8000)) as u32,
        );
        if !self.is_m5 {
            if let Some(pool) = self.layout().pool() {
                pool.reinstall_g17p_submitted(
                    &self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state,
                );
                self.fl_synced_rgen = self.fw.reset_generation();
            }
        }
        self.fw.sync_and_tlbi_fw();
        if self.mapped_asid != vm.asid() {
            self.needs_reconfig = true;
            self.mapped_asid = vm.asid();
            self.pb_token = self.fw.next_pb_token();
        }
        self.aux_fb_dirty = [true; SKSM_RENDER_SLOTS_MAX];
        self.mapped_vm_id = vm.id;
        self.tvb_last_pub_ns = shim::coarse_now_ns();
        let words = self.heap_words();
        let desc_pages = self.fw.sksm_pb_desc_pages(self.pb_slot);
        let base = (self.tvb_blocks * self.pb_layout.block_pages()) as u32;
        if (words.pages != base || desc_pages != base) && self.fw.allow_fw_event_log() {
            if let Some(dev) = self.fw.dev() {
                dev_warn!(dev,
                    "tiler heap {} bound to asid {} with {} pages in its header and {} in its descriptor, not {}: {:?}\n",
                    self.slot_id, self.mapped_asid, words.pages, desc_pages, base, words,
                );
            }
        }
        self.note_heap(
            tvb::HeapEventKind::Bind, shim::timer_ns(), self.tvb_blocks, 0, true, words,
        );
        Ok(())
    }
    pub(super) fn set_cluster_affinity(&mut self, affinity: u32) {
        if self.cluster_affinity == affinity { return; }
        // SAFETY: `pb_graph` covers the parameter buffer state, its first 0xc0 bytes.
        unsafe {
            core::ptr::write_volatile(
                self.pb_graph .cpu .add(SKSM_PB_CLUSTER_AFFINITY_OFF) .cast::<u32>(),
                affinity.to_le(),
            );
        }
        self.pb_graph.clean_range(0, 64);
        self.cluster_affinity = affinity;
    }
    #[allow(clippy::too_many_arguments)]
    pub(super) fn checkout_or_create(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: Arc<Firmware>, vm: &Vm,
        spec: &ChipSpec, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
        render_stamp_slot: &Arc<StampSlot>, pair: usize,
    ) -> Result<KBox<Self>> {
        let affinity = sksm_render_cluster_affinity(
            spec,
            pair,
            if spec.is_m5_family() { crate::chip::m5_board().clusters } else { 0 },
        );
        let (slot_id, existing) = fw.checkout_sksm_render_slot()?;
        if let Some(mut sr) = existing {
            if !sr.bulk_scrub.usable() { sr.free_bulk(); }
            if let Err(e) = sr.restore_bulk(ddev) {
                fw.return_sksm_render_graph(slot_id, Some(sr));
                return Err(e);
            }
            if let Err(e) = sr.bind_vm(vm) {
                sr.unbind_vm(vm);
                fw.return_sksm_render_graph(slot_id, Some(sr));
                return Err(e);
            }
            if !sksm_render_rebinds_fresh_queues(spec) {
                sr.set_policy(policy);
                sr.set_owner(owner_pid);
                sr.set_context(ctx);
                sr.binding_start = sr.submitted;
                sr.m5_cfg_published = false;
            } else if let Err(e) = sr.rebind_g17p_queues(spec, policy, owner_pid, ctx) {
                sr.unbind_vm(vm);
                fw.return_sksm_render_graph(slot_id, Some(sr));
                return Err(e);
            }
            sr.set_cluster_affinity(affinity);
            if carry_stamp(render_stamp_slot, sr.stamp_base, &[&sr.ta_support, &sr.fs_support]) {
                sr.last_target_stamp = None;
            }
            ctx.set_asid(vm.asid());
            fw.register_slot(
                sr.fs_qid, render_stamp_slot.clone(),
                (sr.fs_support.cpu as usize) + SKSM_SUPPORT_STAMP_OFF, vm.asid(), sr.ta_qid,
                Some(sksm_render_watch(&sr)),
            );
            return Ok(sr);
        }
        match Self::create(
            ddev, fw.clone(), slot_id, vm, spec, policy, owner_pid, ctx, render_stamp_slot,
        ) {
            Ok(mut sr) => {
                sr.set_cluster_affinity(affinity);
                Ok(sr)
            }
            Err(e) => { fw.return_sksm_render_graph(slot_id, None); Err(e) }
        }
    }
    pub(super) fn queues_published(&self) -> bool { self.submitted != self.binding_start }
    pub(super) fn owner_published(&self) -> bool {
        sksm_owner_published(self.submitted, self.binding_start, self.m5_cfg_published)
    }
    pub(super) fn rebind_g17p_queues(
        &mut self, spec: &ChipSpec, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
    ) -> Result {
        let context_changed = !Arc::ptr_eq(self.ctx.current(), ctx);
        let same_binding = self.policy == *policy && self.owner_pid == owner_pid && !context_changed;
        let action = sksm_rebind_queues_action(same_binding, self.submitted, self.binding_start);
        if action == RebindQueuesAction::KeepCurrent {
            for qid in self.qids() { ctx.note_qid(qid); }
            return Ok(());
        }
        let queues = self.fw.alloc_render_queues_nosync()?;
        let [ta, fs] = Self::seed_queues(&queues, spec, self.qids(), policy, owner_pid, ctx);
        self.fw.sync_and_tlbi_fw();
        let gate = self.fw.enter_kick_gate()?;
        let mut old = core::mem::replace(&mut self.queues, queues);
        self.ta_qva = ta;
        self.fs_qva = fs;
        self.register_queues();
        drop(gate);
        if self.ctx.poisoned() { old.set_cached_return(0, true); }
        if let Some(retire) = sksm_replace_queues_slot(action, &mut self.previous_queues, old) {
            self.retire_queues(retire);
        }
        self.ta_item_prod = 0;
        self.fs_item_prod = 0;
        self.ta_rec_item_end.fill(None);
        self.fs_rec_item_end.fill(None);
        self.binding_start = self.submitted;
        self.last_target_stamp = None;
        ctx.note_qid(self.ta_qid);
        ctx.note_qid(self.fs_qid);
        if context_changed { drop(self.ctx.rebind(ctx.clone())); }
        self.policy = *policy;
        self.owner_pid = owner_pid;
        self.needs_reconfig = true;
        Ok(())
    }
    pub(super) fn set_policy(&mut self, policy: &SksmPolicy) {
        if self.policy == *policy { return; }
        let stride = if self.is_m5 { 0x80 } else { 0xc0 };
        for qid in [self.ta_qid, self.fs_qid] {
            let off = qid as usize * stride;
            // SAFETY: `queues` is 0x1c000 bytes and every QID's record ends below 0x9000.
            let rec = unsafe { core::slice::from_raw_parts_mut(self.queues.cpu.add(off), stride) };
            cmd::put_sksm_queue_record_policy(rec, self.is_m5, policy);
            self.queues.clean_range(off, stride);
        }
        self.policy = *policy;
        self.needs_reconfig = true;
    }
    pub(super) fn set_owner(&mut self, owner_pid: u32) {
        if self.owner_pid == owner_pid { return; }
        let stride = if self.is_m5 { 0x80 } else { 0xc0 };
        for qid in [self.ta_qid, self.fs_qid] {
            let off = qid as usize * stride;
            // SAFETY: `queues` is 0x1c000 bytes and every QID's record ends below 0x9000.
            let rec = unsafe { core::slice::from_raw_parts_mut(self.queues.cpu.add(off), stride) };
            cmd::put_sksm_queue_record_owner(rec, self.is_m5, owner_pid);
            self.queues.clean_range(off, stride);
        }
        self.owner_pid = owner_pid;
        self.needs_reconfig = true;
    }
    pub(super) fn set_context(&mut self, ctx: &Arc<SksmContext>) {
        ctx.note_qid(self.ta_qid);
        ctx.note_qid(self.fs_qid);
        if Arc::ptr_eq(self.ctx.current(), ctx) { return; }
        let stride = if self.is_m5 { 0x80 } else { 0xc0 };
        // SAFETY: `queues` is 0x1c000 bytes and every QID's record ends below 0x9000.
        let qs = unsafe {
            core::slice::from_raw_parts_mut(self.queues.cpu, crate::fw::SKSM_RENDER_QUEUE_SIZE)
        };
        rebind_sksm_render_queue_records(
            qs, self.is_m5, [self.ta_qid, self.fs_qid], ctx.work_head_va(), ctx.scheduler_va(),
        );
        for qid in [self.ta_qid, self.fs_qid] {
            self.queues.clean_range(qid as usize * stride, stride);
        }
        drop(self.ctx.rebind(ctx.clone()));
        self.needs_reconfig = true;
    }
    pub(super) fn seed_queues(
        queues: &FwObj, spec: &ChipSpec, qids: [u32; 2], policy: &SksmPolicy, owner_pid: u32,
        ctx: &SksmContext,
    ) -> [u64; 2] {
        let base = queues.gpu_va;
        let is_m5 = spec.is_m5_family();
        let stride = if is_m5 { 0x80 } else { 0xc0 };
        // SAFETY: alloc_render_queues_nosync supplies 0x1c000 zeroed WC bytes.
        let qs = unsafe {
            core::slice::from_raw_parts_mut(queues.cpu, crate::fw::SKSM_RENDER_QUEUE_SIZE)
        };
        seed_pointer_blocks(qs, [0x9000, 0x9080], spec.is_sksm_v26b123());
        put_u64(qs, 0xa008, base + 0xa000);
        let mut vas = [0; 2];
        for (stage, qid) in qids.into_iter().enumerate() {
            let off = qid as usize * stride;
            let pointers = 0x9000 + stage * 0x80;
            let items = 0xc000 + stage * 0x4000;
            cmd::encode_sksm_queue_record(
                &mut qs[off..off + stride], is_m5, base + pointers as u64, base + items as u64,
                ctx.work_head_va(), ctx.scheduler_va(), policy, owner_pid,
            );
            vas[stage] = base + off as u64;
        }
        queues.clean_all();
        vas
    }
    pub(super) fn register_queues(&self) {
        let cpu = self.queues.cpu as usize;
        self.fw.register_sksm_queue(self.ta_qid, self.ta_qva, cpu + 0x9000);
        self.fw.register_sksm_queue(self.fs_qid, self.fs_qva, cpu + 0x9080);
    }
    pub(super) fn retire_queues(&self, mut queues: FwObj) {
        if queues.cached_qrec() {
            let poisoned =
                self.ctx.poisoned() || self.ctx.bound.as_ref().is_some_and(|c| c.poisoned());
            queues.set_cached_return(self.fw.control_fence(), poisoned);
        }
    }
    #[inline(never)]
    pub(super) fn init_buffers(
        &mut self, spec: &ChipSpec, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
    ) {
        let pb_bytes = self.pb_layout.bytes();
        let mut block_gvas = [0u64; 48];
        for (i, bva) in block_gvas.iter_mut().take(self.tvb_blocks).enumerate() {
            *bva = self.tvb_gva + (i as u64) * self.tvb_stride;
        }
        // SAFETY: `pb_graph.cpu` covers `pb_bytes`.
        unsafe {
            let pb_slice = core::slice::from_raw_parts_mut(self.pb_graph.cpu, pb_bytes);
            cmd::encode_sksm_pb_graph(
                pb_slice, self.pb_layout, self.pb_graph.gpu_va, self.pb_page_list_client,
                self.metrics_client_gva, self.metrics.gpu_va, &block_gvas[..self.tvb_blocks],
                self.pb_scratch_gva, self.pb_discard_gva, self.pb_slot,
            );
        }
        self.pb_graph.clean_all();
        self.ta_support.clean_all();
        self.fs_support.clean_all();
        let [ta_qva, fs_qva] = Self::seed_queues(
            &self.queues, spec, [self.ta_qid, self.fs_qid], policy, owner_pid, ctx,
        );
        self.ta_qva = ta_qva;
        self.fs_qva = fs_qva;
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn alloc_graph_box(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Arc<Firmware>, slot_id: u32,
        vm: &Vm, spec: &ChipSpec, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
        ta_qid: u32, fs_qid: u32, pb_slot: u32, fl_slot: u32, pb_layout: cmd::PbLayout,
        lay: &SksmRenderLayout,
    ) -> Result<KBox<Self>> {
        let is_m5 = spec.is_m5_family();
        let g17p_compact = spec.is_g17p_silicon();
        let is_v26b123 = spec.is_sksm_v26b123();
        let is_hal400 = spec.is_hal400();
        let has_gtp = spec.has_sksm_gtp_slices();
        let (metrics_client_gva, metrics_bytes) = lay.range(RendObj::Metrics);
        let (ta_kick_gva, ta_kick_bytes) = lay.range(RendObj::TaKickRing);
        let (fs_kick_gva, fs_kick_bytes) = lay.range(RendObj::FsKickRing);
        let (desc_gva, desc_bytes) = lay.range(RendObj::Descriptors);
        let per_render_meta = (pb_layout.wide_render_pool || is_v26b123) && !is_hal400;
        let pb_bytes = pb_layout.bytes();
        let obj_pred = cmd::render_graph_object().ok_or(EOVERFLOW)?;
        let pb_token = fw.next_pb_token();
        let registered_sleep_epoch = fw.sleep_epoch();
        let fw_ref: &Firmware = fw;
        let fw_self = fw.clone();
        let fw_qids = fw.clone();
        let zero_charge =
            ddev.registration_data_with(|reg| gem::MemReservation::kernel(&reg.ledger, 0));
        let mut g = KBox::try_init(
            try_init!(Self {
                ta_kick_ring: fw_ref.alloc_fw_obj_with_lower_wc_nosync(
                    ta_kick_bytes as usize, ta_kick_gva,
                )?,
                fs_kick_ring: fw_ref.alloc_fw_obj_with_lower_wc_nosync(
                    fs_kick_bytes as usize, fs_kick_gva,
                )?,
                descriptors: fw_ref.alloc_fw_obj_with_lower_wc_fw_cached_nosync(
                    desc_bytes as usize, desc_gva, !is_m5 || spec.render_pairs() > 1,
                )?,
                template: None,
                queues: fw_ref.alloc_render_queues_nosync()?,
                ta_support: fw_ref.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                fs_support: fw_ref.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                records: fw_ref.alloc_fw_obj_wc_nosync(
                    SKSM_RENDER_REC_SLOTS * SKSM_RENDER_REC_STRIDE, false,
                )?,
                pb_graph: Arc::new(
                    fw_ref.alloc_fw_obj_wc_nosync(pb_bytes, true)?, GFP_KERNEL,
                )?,
                metrics: fw_ref.alloc_fw_obj_with_lower_nosync(
                    metrics_bytes as usize, metrics_client_gva,
                )?,
                fl_ctrl: fw_ref.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                fl_state: fw_ref.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                bulk: None,
                tvb_growth: Arc::pin_init(
                    new_mutex!(tvb::Growth::new(
                        (!is_m5).then(|| fw_ref.g17p_tvb_budget())
                    )),
                    GFP_KERNEL,
                )?,
                tvb_peak_blocks: 0,
                fw: fw_self, _retained_charge: zero_charge, slot_id, is_m5,
                g17p_compact, is_v26b123, is_hal400, has_gtp, pb_initialized: false,
                mapped_vm_id: 0, mapped_asid: vm.asid(),
                stamp_base: 0, last_reset_gen: 0, needs_reconfig: false, ta_qid, fs_qid,
                pb_slot, pb_token, fl_slot, fl_gen: 1, fl_synced_rgen: 0, ta_kick_gva, fs_kick_gva, desc_gva,
                previous_queues: None, binding_start: 0, ta_qva: 0, fs_qva: 0,
                ctx: ContextBinding::new(ctx.clone()),
                pb_page_list_client: lay.range(RendObj::PbPageList).0, pb_layout,
                metrics_client_gva,
                pb_scratch_gva: lay.range(RendObj::PbScratch).0,
                pb_discard_gva: lay.range(RendObj::PbDiscard).0,
                tvb_gva: lay.range(RendObj::Tvb).0,
                tvb_blocks: lay.tvb_geometry().0,
                tvb_blk_bytes: lay.tvb_geometry().1,
                tvb_stride: lay.tvb_geometry().2,
                tvb_published: false, tvb_last_pub_ns: shim::coarse_now_ns(),
                mesh_storage: None, tvb_deferred: None,
                state_gva: lay.range(RendObj::State).0,
                target_rec_gva: lay.range(RendObj::TargetRec).0,
                target_bytes: lay.target_bytes(),
                tpc_gva: lay.range(RendObj::Tpc).0,
                targets: SksmTargets::new(*is_m5, *has_gtp, per_render_meta),
                bulk_scrub: BulkScrub::default(),
                rpool_bytes: lay.range(RendObj::Pool).1 as usize,
                plan_pool: None, plan_pool_used: false, g18_chunks: 0,
                plan_pool_last_pub_ns: 0,
                ta_item_prod: 0, fs_item_prod: 0,
                ta_rec_item_end <- pin_init::init_array_from_fn(|_| None),
                fs_rec_item_end <- pin_init::init_array_from_fn(|_| None),
                last_target_stamp: None,
                submitted: 0, tiling: TilingWaits::default(), wn_since: None, room_since: None,
                obj_pred, cluster_affinity: 0,
                m5_installed: false, m5_cfg_published: false, m5_install_end: None,
                consume_since: None,
                policy: *policy, owner_pid, started: 0, registered: None,
                registered_sleep_epoch,
                aux_fb_dirty <- pin_init::init_array_from_fn(|_| true),
                kill_cookie: 0, kill_acked: AtomicBool::new(false),
                kill_ack_rgen: AtomicU64::new(0),
                quarantine_rgen: 0, quarantined_undrained: false, pinned_vm: None,
                quarantine_claim: None, held_until_stop: false,
                _qids: RenderQids { fw: fw_qids, ta: *ta_qid, fs: *fs_qid },
            }? Error),
            GFP_KERNEL,
        )?;
        g._retained_charge = charge_retained(
            ddev,
            &[
                &g.ta_kick_ring, &g.fs_kick_ring, &g.descriptors, &g.queues,
                &g.ta_support, &g.fs_support, &g.records, &g.pb_graph, &g.metrics,
                &g.fl_ctrl, &g.fl_state,
            ],
            &[],
        );
        Ok(g)
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn attach_bulk_and_init(
        &mut self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Firmware, spec: &ChipSpec,
        policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>, lay: &SksmRenderLayout,
        ta_mode_1: bool,
    ) -> Result {
        if !self.is_hal400 {
            let variant = if self.is_m5 {
                template::Variant::M5
            } else if self.is_v26b123 {
                template::Variant::V25g83 { ta_mode_1 }
            } else {
                template::Variant::G17p
            };
            self.template = Some(template::TemplateSlot::new_for_variant(variant)?);
        }
        self.bulk = Some(SksmRenderBulk::new(ddev, fw, lay)?);
        self.init_buffers(spec, policy, owner_pid, ctx);
        Ok(())
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn create(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: Arc<Firmware>, slot_id: u32, vm: &Vm,
        spec: &ChipSpec, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
        render_stamp_slot: &Arc<StampSlot>,
    ) -> Result<KBox<Self>> {
        let is_m5 = spec.is_m5_family();
        let g17p_compact = spec.is_g17p_silicon();
        let is_hal400 = spec.is_hal400();
        let has_gtp = spec.has_sksm_gtp_slices();
        let (ta_qid, fs_qid) = fw.alloc_render_qid_pair()?;
        let pair_idx = crate::fw::sksm_render_pair_of(ta_qid);
        let pb_slot = 2 + pair_idx;
        let fl_slot = 129 + pair_idx;
        let (ram, clusters, cores) = ddev.registration_data_with(|reg| (
            reg.topo.total_system_ram, reg.topo.num_clusters_total, reg.topo.num_cores_total,
        ));
        let pb_layout = cmd::PbLayout::new_for(
            is_m5, ram, spec.wide_pb(clusters, cores),
        ).with_wide_render_pool(g17p_wide_render_pools(spec, clusters));
        let lay = SksmRenderLayout::new_for_compact_hal(
            pb_layout, g17p_compact, has_gtp, is_hal400, pair_idx,
        );
        let res = Self::alloc_graph_box(
            ddev, &fw, slot_id, vm, spec, policy, owner_pid, ctx, ta_qid, fs_qid, pb_slot,
            fl_slot, pb_layout, &lay,
        );
        let mut g = match res {
            Ok(g) => g,
            Err(e) => {
                fw.free_qid(ta_qid);
                fw.free_qid(fs_qid);
                return Err(e);
            }
        };
        g.attach_bulk_and_init(
            ddev, &fw, spec, policy, owner_pid, ctx, &lay, clusters >= 4 && cores > 32,
        )?;
        if let Err(e) = g.map_ranges(vm, true) { g.unbind_vm(vm); return Err(e); }
        g.mapped_vm_id = vm.id;
        // A failed mapping returns both QIDs without exposing this pair.
        ctx.note_qid(ta_qid);
        ctx.note_qid(fs_qid);
        let (tvb_blocks, tvb_blk_bytes, _) = g.layout().tvb_geometry();
        let tvb_pages_32k = (tvb_blocks * (tvb_blk_bytes / 0x8000)) as u32;
        fw.sksm_install_pb_desc(pb_slot, g.pb_page_list_client, tvb_pages_32k);
        if let Some(pool) = g.layout().pool() {
            pool.install(&fw, fl_slot, &g.fl_ctrl, &g.fl_state);
        }
        fw.sync_and_tlbi_fw();
        carry_stamp(render_stamp_slot, g.stamp_base, &[&g.ta_support, &g.fs_support]);
        ctx.set_asid(vm.asid());
        fw.register_slot(
            fs_qid, render_stamp_slot.clone(), (g.fs_support.cpu as usize) + SKSM_SUPPORT_STAMP_OFF,
            vm.asid(), ta_qid, Some(sksm_render_watch(&g)),
        );
        g.register_queues();
        g.last_reset_gen = fw.reset_generation();
        g.fl_synced_rgen = g.last_reset_gen;
        Ok(g)
    }
    pub(super) fn append_ta_item(&mut self, item_va: u64) {
        let idx = (self.ta_item_prod % SKSM_ITEM_RING_ENTRIES) as usize;
        let off = 0xc000 + idx * 8;
        // SAFETY: `off + 8 <= 0x10000` inside `queues`.
        unsafe {
            core::ptr::write_volatile(self.queues.cpu.add(off).cast::<u64>(), item_va.to_le());
        }
        self.ta_item_prod = (self.ta_item_prod + 1) % SKSM_ITEM_RING_ENTRIES;
    }
    pub(super) fn append_fs_item(&mut self, item_va: u64) {
        let idx = (self.fs_item_prod % SKSM_ITEM_RING_ENTRIES) as usize;
        let off = 0x10000 + idx * 8;
        // SAFETY: `off + 8 <= 0x14000` inside `queues`.
        unsafe {
            core::ptr::write_volatile(self.queues.cpu.add(off).cast::<u64>(), item_va.to_le());
        }
        self.fs_item_prod = (self.fs_item_prod + 1) % SKSM_ITEM_RING_ENTRIES;
    }
    /// Publish both fragment and tiling item-ring producer pointers after ordering all prior
    /// descriptor, record, kick-ring, work-node, and item-ring stores in the full-system domain.
    /// Callers follow with work-ring submission (or an explicit `dsb_st`) before ringing the
    /// mailbox doorbell.
    pub(super) fn publish_item_prods(&self) {
        shim::dsb_st();
        let rel = cmd::sksm_pointer_prod_off(self.is_v26b123);
        // SAFETY: both pointer blocks lie within queues[0x9000..0x9100].
        unsafe {
            let fs = self.queues.cpu.add(0x9080 + rel).cast::<u32>();
            core::ptr::write_volatile(fs, self.fs_item_prod.to_le());
            let ta = self.queues.cpu.add(0x9000 + rel).cast::<u32>();
            core::ptr::write_volatile(ta, self.ta_item_prod.to_le());
        }
    }
    pub(super) fn read_pair_done(&self) -> (u32, u32) {
        // SAFETY: `0x9000` and `0x9080` lie inside `queues`.
        unsafe {
            (
                u32::from_le(core::ptr::read_volatile(self.queues.cpu.add(0x9000).cast::<u32>())),
                u32::from_le(core::ptr::read_volatile(self.queues.cpu.add(0x9080).cast::<u32>())),
            )
        }
    }
    pub(super) fn rec_consumed(&self, rec_slot: usize) -> bool {
        let (d_ta, d_fs) = self.read_pair_done();
        self.ta_rec_item_end[rec_slot]
            .is_none_or(|end| sksm_item_consumed(self.ta_item_prod, d_ta, end))
            && self.fs_rec_item_end[rec_slot]
                .is_none_or(|end| sksm_item_consumed(self.fs_item_prod, d_fs, end))
    }
    pub(super) fn reset_for_pool(&mut self, fw: &Firmware) {
        self.unpublish_tvb();
        if let Some(old) = sksm_take_retired_previous_queues(
            self.queues_published(), &mut self.previous_queues,
        ) {
            self.retire_queues(old);
        }
        let grown = self.tvb_growth.lock().grown;
        self.note_heap(
            tvb::HeapEventKind::Close, shim::timer_ns(), self.tvb_blocks + grown, 0, true,
            self.heap_words(),
        );
        if self.is_m5 && self.tvb_growth.lock().grown != 0 {
            let primary = (0..self.tvb_blocks).map(|i| self.tvb_gva + i as u64 * self.tvb_stride);
            self.install_idle_heap(0, primary, 0);
        }
        self.tvb_deferred = None;
        self.tvb_peak_blocks = 0;
        let control_off: usize = if self.is_m5 { 0x300 } else { 0x20000 };
        // SAFETY: `pb_graph` covers `control_off + 0x80`.
        unsafe {
            let ctrl = core::slice::from_raw_parts_mut(self.pb_graph.cpu.add(control_off), 0x80);
            ctrl.fill(0);
            put_u32(ctrl, 0x00, self.tvb_blocks as u32);
            put_u32(ctrl, 0x04, self.tvb_blocks as u32);
            put_u32(ctrl, 0x60, 1);
            self.pb_graph.clean_range(control_off, 0x80);
        }
        self.pb_token = fw.next_pb_token();
        self.fl_gen = next_freelist_gen(self.fl_gen);
        self.plan_pool_used = false;
        self.ta_rec_item_end = [None; SKSM_RENDER_REC_SLOTS];
        self.fs_rec_item_end = [None; SKSM_RENDER_REC_SLOTS];
        self.last_target_stamp = None;
        self.m5_cfg_published = false;
        if self.m5_install_end.take().is_some_and(|(_, at, _)| at == fw.reset_generation()) {
            self.m5_installed = true;
        }
        self.pb_initialized = false;
        self.needs_reconfig = true;
        fw.clear_idle_fl_slot(self.slot_id);
    }
    pub(super) fn grown_tvb_state_trylock(&self) -> Option<bool> {
        self.tvb_growth.try_lock().map(|tg| !tg.exts.is_empty() || tg.grown != 0)
    }
    pub(super) fn shrink_grown_tvb_take(&mut self) -> Option<(usize, KVec<GrownObj>)> {
        if !self.is_drained() || !self.fw.is_healthy() || self.fw.stopped()
            || self.fw.is_classic_recovering()
        {
            return None;
        }
        {
            let tg = self.tvb_growth.lock();
            if tg.exts.is_empty() && tg.grown == 0 {
                return None;
            }
        }
        let mut block_gvas = [0u64; 48];
        if self.tvb_blocks == 0 || self.tvb_blocks > block_gvas.len() {
            return None;
        }
        let n = self.tvb_blocks;
        for (i, bva) in block_gvas.iter_mut().take(n).enumerate() {
            *bva = self.tvb_gva + (i as u64) * self.tvb_stride;
        }
        // Unpublish before locking `tvb_growth` for the PB reset so no firmware TVB-grow
        // worker can commit a concurrent extension.
        self.unpublish_tvb();
        let mut meta = TvbShrinkMeta {
            pb_layout: self.pb_layout,
            tvb_published: self.tvb_published,
            pb_initialized: self.pb_initialized,
            needs_reconfig: self.needs_reconfig,
            pb_token: self.pb_token,
        };
        let (freed_blocks, freed_exts) = {
            // Lock order matches `reply_tvb`: `tvb_growth` -> nonblocking kick gate.
            let mut tg = self.tvb_growth.lock();
            let _gate = self.fw.try_enter_kick_gate()?;
            let drained = self.is_drained() && self.fw.is_healthy() && !self.fw.stopped();
            // SAFETY: `pb_graph.cpu` covers `pb_graph.size` bytes (`>= pb_layout.bytes()`).
            let pb = unsafe {
                core::slice::from_raw_parts_mut(self.pb_graph.cpu, self.pb_graph.size)
            };
            let growth = &mut *tg;
            let (pages, freed_blocks, freed_exts) = apply_tvb_shrink(
                pb,
                &mut meta,
                &block_gvas[..n],
                drained,
                &mut growth.exts,
                &mut growth.grown,
                || self.fw.next_pb_token(),
            )?;
            growth.release_counted();
            self.clean_reset_heap();
            self.fw.sksm_install_pb_desc(self.pb_slot, self.pb_page_list_client, pages);
            (freed_blocks, freed_exts)
        };
        self.note_heap(
            tvb::HeapEventKind::Shrink, shim::timer_ns(), self.tvb_blocks + freed_blocks, 0, true,
            self.heap_words(),
        );
        self.tvb_published = meta.tvb_published;
        self.pb_initialized = meta.pb_initialized;
        self.needs_reconfig = meta.needs_reconfig;
        self.pb_token = meta.pb_token;
        self.tvb_deferred = None;
        self.tvb_peak_blocks = 0;
        self.tvb_last_pub_ns = 0;
        Some((freed_blocks, freed_exts))
    }
    pub(crate) fn leave_quarantine(mut g: KBox<Self>, fw: &Firmware, stopped: bool) {
        let slot_id = g.slot_id;
        match quarantine_exit(stopped, || g.items_consumed()) {
            QuarantineExit::Free => {
                fw.clear_idle_fl_slot(slot_id);
                fw.clear_j813_last_fragment_qid(g.fs_qid);
                fw.finish_slot(g.fs_qid);
                g.unbind_pinned_vm();
                for qid in g.qids() { g.ctx.qids.give_back(qid); }
                drop(g);
                fw.return_sksm_render_graph(slot_id, None);
            }
            QuarantineExit::Keep => fw.quarantine_sksm_render_graph(slot_id, g),
            QuarantineExit::Recycle => {
                let published = g.owner_published();
                if published && g.plan_pool_used && !g.release_freelist_if_needed() {
                    if !g.held_until_stop {
                        g.held_until_stop = true;
                        fw.note_quarantine_held(true);
                    }
                    fw.quarantine_sksm_render_graph(slot_id, g);
                    return;
                }
                fw.clear_j813_last_fragment_qid(g.fs_qid);
                fw.finish_slot(g.fs_qid);
                g.reset_for_pool(fw);
                g.unbind_pinned_vm();
                g.last_target_stamp = None;
                g.kill_cookie = 0;
                g.quarantined_undrained = false;
                g.kill_acked.store(false, Ordering::Release);
                g.kill_ack_rgen.store(0, Ordering::Release);
                drop(g.quarantine_claim.take());
                let rebound =
                    sksm_quarantine_releases_bound_ctx(published, g.previous_queues.is_none());
                if rebound { drop(g.ctx.consumed()); }
                let qids = g.qids();
                for qid in qids { g.ctx.qids.give_back(qid); }
                fw.return_sksm_render_graph(slot_id, Some(g));
                if rebound {
                    for qid in qids { fw.release_killed_sched_page(qid); }
                }
            }
        }
    }
    pub(super) fn item_cursors(&self) -> [(u32, u32, u32); 2] {
        self.queues.sync_for_cpu(0x9000, 0x100);
        // SAFETY: `0x9000..0x9100` lies inside `queues`.
        unsafe {
            let d_ta = u32::from_le(core::ptr::read_volatile(
                self.queues.cpu.add(0x9000).cast::<u32>(),
            ));
            let r_ta = u32::from_le(core::ptr::read_volatile(
                self.queues.cpu.add(0x9030).cast::<u32>(),
            ));
            let d_fs = u32::from_le(core::ptr::read_volatile(
                self.queues.cpu.add(0x9080).cast::<u32>(),
            ));
            let r_fs = u32::from_le(core::ptr::read_volatile(
                self.queues.cpu.add(0x90b0).cast::<u32>(),
            ));
            [(d_ta, r_ta, self.ta_item_prod), (d_fs, r_fs, self.fs_item_prod)]
        }
    }
    pub(super) fn items_consumed(&self) -> bool {
        let [(d_ta, r_ta, p_ta), (d_fs, r_fs, p_fs)] = self.item_cursors();
        d_ta == p_ta && r_ta == p_ta && d_fs == p_fs && r_fs == p_fs
    }
    pub(crate) fn clear_skipped_kill(&mut self, cookie: u64, detached: bool) -> Option<bool> {
        if self.kill_cookie != cookie {
            return None;
        }
        if detached && self.is_drained() {
            self.kill_cookie = 0;
            self.kill_acked.store(false, Ordering::Release);
            self.kill_ack_rgen.store(0, Ordering::Release);
            Some(false)
        } else {
            Some(true)
        }
    }

    pub(crate) fn is_drained(&self) -> bool {
        if !self.owner_published() { return true; }
        if !self.items_consumed() { return false; }
        let Some(target) = self.last_target_stamp else { return true; };
        self.ta_support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
        // SAFETY: `SKSM_SUPPORT_STAMP_OFF + 4 <= PAGE_SIZE`.
        unsafe {
            let ta_cur = u32::from_le(core::ptr::read_volatile(
                self.ta_support .cpu .add(SKSM_SUPPORT_STAMP_OFF) .cast::<u32>(),
            ));
            if !target_stamp_drained(ta_cur, Some(target), self.is_m5) { return false; }
            self.fs_support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
            let fs_cur = u32::from_le(core::ptr::read_volatile(
                self.fs_support .cpu .add(SKSM_SUPPORT_STAMP_OFF) .cast::<u32>(),
            ));
            target_stamp_drained(fs_cur, Some(target), self.is_m5)
        }
    }
    pub(super) fn freelist_counters_settled(&self) -> bool {
        sksm_freelist_counters_settled(
            self.is_hal400, self.is_m5 && !self.fw.spec().is_j813_forms(), &self.fl_ctrl,
            &self.fl_state,
        )
    }
    pub(super) fn pool_settled(&self) -> bool {
        sksm_render_pool_settled(
            self.is_m5, self.plan_pool_used, self.fw.reset_generation(), self.fl_synced_rgen,
            || self.freelist_counters_settled(),
        )
    }
}

impl SksmRenderGraph {
    pub(super) fn reclaimable_scratch_bytes(&self) -> u64 {
        let mut bytes = self.bulk.as_ref().map_or(0, |b| b._charge.bytes());
        if let Some(ref p) = self.plan_pool {
            bytes = bytes.saturating_add(p.obj.mem().size() as u64);
        }
        if let Some(ref m) = self.mesh_storage {
            bytes = bytes.saturating_add(m.mem().size() as u64);
        }
        bytes = bytes.saturating_add(self.targets.pinned_bytes());
        if let Some(tg) = self.tvb_growth.try_lock() {
            bytes = bytes.saturating_add(
                (tg.grown as u64).saturating_mul(self.tvb_blk_bytes as u64),
            );
        }
        bytes
    }
}

impl PooledGraph for SksmRenderGraph {
    fn warm(&self) -> bool { self.bulk.is_some() }
    fn warm_bytes(&self) -> u64 { self.bulk.as_ref().map_or(0, |b| b._charge.bytes()) }
    fn named_asid(&self) -> u32 { self.mapped_asid }
    fn firmware_done(&self) -> bool { self.is_drained() }
    fn shrink(&mut self) { self.free_bulk(); }
    fn ready(&self) -> bool { self.bulk.is_some() && self.bulk_scrub.usable() }
    fn scrub_pending(&self) -> bool { self.bulk.is_some() && self.bulk_scrub.pending() }
}

impl Drop for SksmRenderGraph {
    fn drop(&mut self) {
        self.fw.clear_idle_fl_slot(self.slot_id);
        self.unpublish_tvb();
        self.fw.finish_slot(self.fs_qid);
        self.unbind_pinned_vm();
        self.fw.unregister_sksm_queue(self.ta_qid);
        self.fw.unregister_sksm_queue(self.fs_qid);
        if self.queues.cached_qrec() {
            self.queues.set_cached_return(self.fw.control_fence(), self.ctx.poisoned());
        }
        if let Some(old) = self.previous_queues.take() { self.retire_queues(old); }
        self.fw.unmap_lower_ranges(&self.lower_ranges());
    }
}
