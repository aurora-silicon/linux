// SPDX-License-Identifier: GPL-2.0-only

//! SKSM compute graphs, contexts, bulk memory, scrubbing, and work-node publishing.

use super::*;

pub(crate) struct SksmComputeGraph {
    pub(super) fw: Arc<Firmware>,
    pub(super) _retained_charge: gem::MemReservation,
    pub(crate) qid: u32,
    pub(super) is_m5: bool,
    pub(super) is_v26b123: bool,
    pub(super) is_hal400: bool,
    pub(super) lay: SksmComputeLayout,
    pub(super) registered: Option<u8>,
    pub(super) registered_sleep_epoch: u64,
    pub(super) mapped_vm_id: u32,
    pub(super) mapped_asid: u32,
    pub(super) stamp_base: u64,
    pub(super) last_reset_gen: u64,
    pub(super) needs_reconfig: bool,
    pub(super) needs_steady_cfg: bool,
    pub(super) kick_ring: FwObj,
    pub(super) kick_gva: u64,
    pub(super) descriptors: FwObj,
    pub(super) desc_gva: u64,
    pub(super) graph: FwObj,
    pub(super) support: FwObj,
    pub(super) records: FwObj,
    pub(super) cfg_records: Option<FwObj>,
    pub(super) m5_ticks: Option<FwObj>,
    pub(crate) ctx: ContextBinding<Arc<SksmContext>>,
    pub(super) preempt: FwObj,
    pub(super) preempt_gva: u64,
    pub(super) usage: FwObj,
    pub(super) usage_gva: u64,
    pub(super) operand: FwObj,
    pub(super) operand_gva: u64,
    pub(super) context_high: Option<FwObj>,
    pub(super) fl_ctrl: FwObj,
    pub(super) fl_state: FwObj,
    pub(super) bulk: Option<SksmComputeBulk>,
    pub(super) bulk_scrub: BulkScrub,
    pub(super) pool_bytes: usize,
    pub(super) grown_pool: Option<GrownPool>,
    pub(super) g18_hwm: Option<hal400::ComputePoolHwm>,
    pub(super) comp_last_pub_ns: u64,
    pub(super) grown_pool_last_pub_ns: u64,
    pub(super) fl_slot: u32,
    pub(super) fl_gen: u64,
    /// Reset generation at which `fl_ctrl + 0x54` was last known synced with `fl_state + 0`.
    pub(super) fl_synced_rgen: u64,
    pub(super) pool_used: bool,
    pub(super) item_prod: u32,
    pub(super) desc_slots: usize,
    pub(super) rec_item_end: [Option<u32>; SKSM_COMP_REC_SLOTS],
    pub(super) desc_item_end: [Option<u32>; SKSM_COMP_DESC_SLOTS],
    pub(super) last_target_stamp: Option<u32>,
    pub(super) submitted: u64,
    pub(super) binding_start: u64,
    pub(super) wn_since: Option<u64>,
    pub(super) room_since: Option<u64>,
    pub(super) m5_installed: bool,
    pub(super) m5_cfg_published: bool,
    pub(super) m5_install_end: Option<(u32, u64, u64)>,
    pub(super) consume_since: Option<u64>,
    pub(super) policy: SksmPolicy,
    pub(super) owner_pid: u32,
    pub(super) started: u8,
    pub(super) kick_parent: KickParent,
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
}

pub(super) struct SksmComputeBulk {
    pub(super) pool: Arc<PinnedPages>,
    pub(super) _charge: gem::MemReservation,
}

pub(super) struct ReclaimedComputeBulk {
    pub(super) _bulk: SksmComputeBulk,
    pub(super) client_ranges: [(u64, u64); SKSM_COMPUTE_MAPS.len()],
    pub(super) grown_pool: Option<GrownPool>,
}

impl ReclaimedComputeBulk {
    #[inline(never)]
    pub(super) fn discard(mut self: KBox<Self>, vm: &Vm) {
        vm.unmap_internal_ranges(&self.client_ranges);
        if let Some(gp) = self.grown_pool.take() {
            vm.unmap_internal_ranges(&[(gp.obj.gva, gp.obj.bytes)]);
            drop(gp);
        }
        drop(self);
    }
}

pub(super) fn map_compute_bulk_client(
    vm: &Vm, fw: &Firmware, lay: &SksmComputeLayout, bulk: &SksmComputeBulk,
) -> Result {
    for m in SKSM_COMPUTE_MAPS.iter().filter(|m| m.bulk) {
        let src = match m.obj {
            CompObj::Pool => {
                let pool = lay.pool();
                MapPages::SplitCachedTail {
                    pages: bulk.pool.range(0, pool.total)?,
                    table_bytes: pool.table_bytes,
                }
            }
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

pub(super) fn charge_retained(
    ddev: &AuroraDrmDevice<kernel::drm::Registered>, objs: &[&FwObj], extras: &[Option<&FwObj>],
) -> gem::MemReservation {
    let bytes = retained_bytes(
        objs.iter().map(|o| o.size), extras.iter().map(|o| o.map(|o| o.size)),
    );
    ddev.registration_data_with(|reg| gem::MemReservation::kernel(&reg.ledger, bytes))
}

pub(crate) fn retained_bytes(
    objs: impl Iterator<Item = usize>, extras: impl Iterator<Item = Option<usize>>,
) -> u64 { objs.chain(extras.flatten()).map(|size| size as u64).sum() }

pub(crate) struct WnWords {
    pub(super) next: core::sync::atomic::AtomicU32,
}

impl WnWords {
    pub(crate) const fn new() -> Self {
        Self { next: core::sync::atomic::AtomicU32::new(0x40) }
    }
    pub(crate) fn claim_with(
        &self, claim: impl FnOnce(u64, &mut u32) -> Option<(usize, u32)>,
    ) -> Option<(usize, u32)> {
        let owner = core::ptr::from_ref(self) as usize as u64;
        let mut next = self.next.load(Ordering::Relaxed);
        let claimed = claim(owner, &mut next);
        self.next.store(next, Ordering::Relaxed);
        claimed
    }
}

pub(crate) struct ContextBinding<T> {
    pub(super) current: T,
    pub(super) bound: Option<T>,
}

impl<T> ContextBinding<T> {
    pub(crate) fn new(current: T) -> Self {
        Self { current, bound: None }
    }
    pub(crate) fn rebind(&mut self, ctx: T) -> Option<T> {
        let old = core::mem::replace(&mut self.current, ctx);
        if self.bound.is_none() {
            self.bound = Some(old);
            None
        } else { Some(old) }
    }
    pub(crate) fn consumed(&mut self) -> Option<T> { self.bound.take() }
    pub(crate) fn current(&self) -> &T { &self.current }
}

impl<T> core::ops::Deref for ContextBinding<T> {
    type Target = T;
    fn deref(&self) -> &T { &self.current }
}

impl ContextBinding<Arc<SksmContext>> {
    pub(crate) fn note_retained(&self) {
        self.current.mark.note_retained();
        if let Some(ctx) = &self.bound { ctx.mark.note_retained(); }
    }
    pub(crate) fn poison(&self) {
        self.current.poison();
        if let Some(ctx) = &self.bound { ctx.poison(); }
    }
    pub(super) fn release_freelist(&self, generation: u64, slot: u32) -> bool {
        let released = self.current.fw.sksm_release_freelist(generation, slot);
        if !released { self.poison(); }
        released
    }
}

pub(crate) struct CtxReturnMark(pub(super) AtomicU64);

impl CtxReturnMark {
    pub(super) const UNSEEN: u64 = 0;
    pub(super) const STRICT: u64 = u64::MAX - 1;
    pub(super) const RETAINED: u64 = u64::MAX;
    pub(crate) fn new() -> Self { Self(AtomicU64::new(Self::UNSEEN)) }
    pub(crate) fn expose(&self) {
        let _ = self.0.compare_exchange(
            Self::UNSEEN, Self::STRICT, Ordering::AcqRel, Ordering::Acquire,
        );
    }
    pub(crate) fn note_retained(&self) { self.0.store(Self::RETAINED, Ordering::Release); }
    pub(crate) fn note_released(&self, witnessed: u64) {
        let _ = self.0.compare_exchange(
            Self::STRICT, witnessed.clamp(1, Self::STRICT - 1), Ordering::AcqRel, Ordering::Acquire,
        );
    }
    pub(crate) fn fence(&self, strict: impl FnOnce() -> u64) -> u64 {
        match self.0.load(Ordering::Acquire) {
            Self::STRICT | Self::RETAINED => strict(),
            witnessed => witnessed,
        }
    }
}

/// The QIDs whose queue records ever named a context's scheduler page, and those of them it gave
/// back. An open queue gives a QID back when it is parked ([`park_idle_queue`]) or loses its second
/// render pair; another context may run on that QID from then on.
pub(crate) struct CtxQids {
    named: [AtomicU64; 2],
    returned: [AtomicU64; 2],
}

impl CtxQids {
    pub(crate) fn new() -> Self {
        Self {
            named: [const { AtomicU64::new(0) }; 2], returned: [const { AtomicU64::new(0) }; 2],
        }
    }
    pub(crate) fn note(&self, qid: u32) {
        if qid < 128 {
            let (word, bit) = ((qid / 64) as usize, 1u64 << (qid % 64));
            self.returned[word].fetch_and(!bit, Ordering::Relaxed);
            self.named[word].fetch_or(bit, Ordering::Relaxed);
        }
    }
    pub(crate) fn give_back(&self, qid: u32) {
        if qid < 128 {
            self.returned[(qid / 64) as usize].fetch_or(1u64 << (qid % 64), Ordering::Relaxed);
        }
    }
    fn mask(words: &[AtomicU64; 2]) -> u128 {
        u128::from(words[0].load(Ordering::Relaxed))
            | (u128::from(words[1].load(Ordering::Relaxed)) << 64)
    }
    pub(crate) fn named(&self) -> u128 { Self::mask(&self.named) }
    pub(crate) fn held(&self) -> u128 { self.named() & !Self::mask(&self.returned) }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct SksmSchedState {
    pub(crate) slot: u8,
    pub(crate) qids: u128,
    pub(crate) killed: u32,
}

impl SksmSchedState {
    pub(crate) fn decode(bytes: &[u8; 0x38]) -> Self {
        let mut lo = [0u8; 8];
        let mut hi = [0u8; 8];
        let mut killed = [0u8; 4];
        lo.copy_from_slice(&bytes[0x12..0x1a]);
        hi.copy_from_slice(&bytes[0x1a..0x22]);
        killed.copy_from_slice(&bytes[0x34..0x38]);
        Self {
            slot: bytes[0x01],
            qids: u128::from(u64::from_le_bytes(lo)) | (u128::from(u64::from_le_bytes(hi)) << 64),
            killed: u32::from_le_bytes(killed),
        }
    }

    /// Whether firmware's live scheduler page still names only this context's queues
    /// (`own_qids`, excluding reserved QIDs `0..=1` and any `foreign_qids`) and has not
    /// already been detached (`slot == 0xff`) or marked killed (`killed != 0`).
    pub(crate) const fn kill_valid(self, own_qids: u128, foreign_qids: u128) -> bool {
        if self.slot == 0xff || self.killed != 0 {
            return false;
        }
        let allowed = own_qids & !foreign_qids & !0b11;
        if allowed == 0 {
            return false;
        }
        (self.qids & allowed) != 0 && (self.qids & !allowed) == 0
    }
}

#[pin_data(PinnedDrop)]
pub(crate) struct SksmContext {
    pub(super) fw: Arc<Firmware>,
    pub(super) page: FwObj,
    pub(super) mark: CtxReturnMark,
    pub(super) poisoned: AtomicBool,
    pub(super) failed: AtomicBool,
    pub(super) traversal_spared: AtomicBool,
    pub(super) qids_released: AtomicBool,
    pub(super) _charge: gem::MemReservation,
    pub(super) asid: core::sync::atomic::AtomicU32,
    pub(super) qids: CtxQids,
    pub(super) qos_id: u8,
    #[pin]
    pub(super) kill_lock: Mutex<()>,
    pub(super) kill_cookie: core::sync::atomic::AtomicU64,
    pub(super) released: AtomicBool,
    pub(super) published: core::sync::atomic::AtomicBool,
    pub(super) wn_words: WnWords,
}

impl SksmContext {
    #[inline(never)]
    pub(super) fn new(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Arc<Firmware>, asid: u32,
    ) -> Result<Arc<Self>> {
        let mut page = fw.alloc_sksm_context_page_nosync()?;
        if fw.is_killed_sched_page(page.gpu_va) {
            page.set_cached_return(0, true);
            return Err(EBUSY);
        }
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, page.size as u64)
        });
        let qos_id = fw.sksm_qos_acquire_id().ok_or(EBUSY)?;
        // SAFETY: `page` is 48 KiB of zeroed WriteCombined DMA memory.
        unsafe { seed_sksm_ctx_state_wc(page.cpu, page.gpu_va) };
        fw.sync_and_tlbi_fw();
        Arc::pin_init(
            pin_init!(Self {
                fw: fw.clone(),
                page,
                mark: CtxReturnMark::new(),
                poisoned: AtomicBool::new(false),
                failed: AtomicBool::new(false),
                traversal_spared: AtomicBool::new(false),
                qids_released: AtomicBool::new(false),
                _charge: charge,
                asid: core::sync::atomic::AtomicU32::new(asid),
                qos_id,
                qids: CtxQids::new(),
                kill_lock <- new_mutex!(()),
                kill_cookie: core::sync::atomic::AtomicU64::new(0),
                released: AtomicBool::new(false),
                published: core::sync::atomic::AtomicBool::new(false),
                wn_words: WnWords::new(),
            }),
            GFP_KERNEL,
        )
    }
    pub(crate) fn asid(&self) -> u32 { self.asid.load(Ordering::Acquire) }
    pub(crate) fn set_asid(&self, asid: u32) { self.asid.store(asid, Ordering::Release); }
    pub(crate) fn note_failed(&self) { self.failed.store(true, Ordering::Release); }
    pub(crate) fn is_failed(&self) -> bool { self.failed.load(Ordering::Acquire) }
    pub(super) fn note_traversal_spared(&self) {
        self.traversal_spared.store(true, Ordering::Release);
    }
    pub(super) fn traversal_spared(&self) -> bool {
        self.traversal_spared.load(Ordering::Acquire)
    }
    pub(super) fn note_qids_released(&self) { self.qids_released.store(true, Ordering::Release); }
    pub(crate) fn scheduler_va(&self) -> u64 { self.page.gpu_va }
    pub(super) fn va(&self) -> u64 { self.page.gpu_va }
    pub(super) fn work_head_va(&self) -> u64 { self.page.gpu_va + 0x8100 }
    pub(super) fn wn_words(&self) -> &WnWords { &self.wn_words }
    pub(super) fn qos_id(&self) -> u32 { u32::from(self.qos_id) }
    pub(super) fn cpu(&self) -> *mut u8 { self.page.cpu }
    pub(super) fn note_qid(&self, qid: u32) {
        self.mark.expose();
        self.qids.note(qid);
    }
    pub(crate) fn qid_mask(&self) -> u128 { self.qids.named() }
    /// The QIDs whose pending work is this context's own. Another thread may give one back at any
    /// time, so compare it only with slots that are locked, or registered before it was read.
    pub(crate) fn active_qid_mask(&self) -> u128 {
        if self.qids_released.load(Ordering::Acquire) { 0 } else { self.qids.held() }
    }
    pub(crate) fn read_sched_state(&self) -> Option<SksmSchedState> {
        if self.page.cpu.is_null() || self.page.size < 0x38 {
            return None;
        }
        self.page.sync_for_cpu(0, 0x38);
        let mut bytes = [0u8; 0x38];
        for (i, dst) in bytes.chunks_exact_mut(4).enumerate() {
            // SAFETY: `self.page.cpu` covers at least 0x38 bytes of 4-byte aligned WC DMA memory.
            let word = unsafe { core::ptr::read_volatile(self.page.cpu.cast::<u32>().add(i)) };
            dst.copy_from_slice(&word.to_le_bytes());
        }
        core::sync::atomic::fence(Ordering::Acquire);
        Some(SksmSchedState::decode(&bytes))
    }
    pub(crate) fn kill(self: &Arc<Self>, cookie: u64, post: bool, failed: bool) -> u64 {
        if failed { self.note_failed(); }
        let _guard = self.kill_lock.lock();
        if self.released.load(Ordering::Acquire) { return 0; }
        self.poison();
        let held = self.kill_cookie.load(Ordering::Acquire);
        if held != 0 || !post { return held; }
        let failed = failed || self.is_failed();
        let cookie = self.fw.kill_token(cookie);
        self.kill_cookie.store(cookie, Ordering::Release);
        self.fw.kill_or_hold(self, cookie, failed);
        cookie
    }
    pub(crate) fn watchdog_kill(&self, cookie: u64) -> Option<bool> {
        self.note_failed();
        let _guard = self.kill_lock.lock();
        if self.kill_cookie.load(Ordering::Acquire) != 0 || self.released.load(Ordering::Acquire) {
            return None;
        }
        let Some(_gate) = self.fw.try_enter_kick_gate() else { return Some(false); };
        let foreign_qids = self.fw.foreign_qids_for(self.scheduler_va());
        if !self.read_sched_state().is_some_and(|st| st.kill_valid(self.qid_mask(), foreign_qids)) {
            return Some(false);
        }
        let killed = self.fw.sksm_context_kill(self.scheduler_va(), cookie);
        if killed {
            self.poison();
            self.kill_cookie.store(cookie, Ordering::Release);
        }
        Some(killed)
    }
    pub(super) fn release_scheduler_state(self: &Arc<Self>, fallback_cookie: u64, failed: bool) {
        if failed { self.note_failed(); }
        let _guard = self.kill_lock.lock();
        if self.kill_cookie.load(Ordering::Acquire) != 0 || self.released.load(Ordering::Acquire) {
            return;
        }
        if self.fw.sksm_release_scheduler_state(self.cpu(), self.scheduler_va()) {
            self.released.store(true, Ordering::Release);
            self.mark.note_released(self.fw.sksm_control_witnessed());
        } else {
            self.poison();
            let failed = failed || self.is_failed();
            let fallback_cookie = self.fw.kill_token(fallback_cookie);
            self.kill_cookie.store(fallback_cookie, Ordering::Release);
            self.fw.kill_or_hold(self, fallback_cookie, failed);
        }
    }
    pub(super) fn note_published(&self) { self.mark.expose(); self.published.store(true, Ordering::Relaxed); }
    pub(crate) fn poison(&self) { self.poisoned.store(true, Ordering::Release); }
    pub(super) fn poisoned(&self) -> bool { self.poisoned.load(Ordering::Acquire) }
    pub(super) fn released(&self) -> bool { self.released.load(Ordering::Acquire) }
    pub(super) fn kill_cookie(&self) -> u64 { self.kill_cookie.load(Ordering::Acquire) }
    pub(super) fn killed(&self) -> bool { self.kill_cookie() != 0 }
}

#[pinned_drop]
impl PinnedDrop for SksmContext {
    fn drop(self: Pin<&mut Self>) {
        let seen = self.qid_mask() != 0;
        let killed = self.killed();
        let poisoned = self.poisoned();
        let qid_mask = self.qid_mask();
        let qos_id = self.qos_id;
        // SAFETY: `page` (`FwObj`) is `Unpin` and `self` is being dropped.
        let this = unsafe { self.get_unchecked_mut() };
        /* Clear the QoS table row before returning or parking `page` so firmware never reads a
         * recycled or unmapped scheduler VA through the QoS owner array. */
        this.fw.sksm_qos_release_id(qos_id, seen);
        if killed || poisoned {
            this.page.set_cached_return(0, true);
            if killed {
                let page = core::mem::replace(&mut this.page, FwObj::empty());
                this.fw.park_killed_sched_page(qid_mask, page);
            }
        } else {
            let fence = this.mark.fence(|| this.fw.control_fence());
            this.page.set_cached_return(fence, false);
        }
    }
}

impl SksmComputeBulk {
    #[inline(never)]
    pub(super) fn new(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, lay: &SksmComputeLayout,
    ) -> Result<Self> {
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, lay.pinned_bytes() as u64)
        });
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
        let pool = lay.pool();
        let mem = Arc::new(PinnedPages::new(bound_dev.as_raw(), pool.total)?, GFP_KERNEL)?;
        pool.seed_tables(&mem)?;
        Ok(Self { pool: mem, _charge: charge })
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct KickParent {
    pub(super) previous: bool,
}

impl KickParent {
    pub(crate) const fn none() -> Self {
        Self { previous: false }
    }
    pub(crate) fn take(&mut self, prev_ts: u64) -> u64 {
        let parent = if self.previous { prev_ts } else { 0 };
        self.previous = true;
        parent
    }
    pub(crate) fn clear(&mut self) { self.previous = false; }
}

#[derive(Copy, Clone, Default)]
pub(crate) struct BulkScrub {
    pub(super) state: BulkState,
    pub(super) gen: u32,
}

#[derive(Copy, Clone, Default)]
pub(super) enum BulkState {
    #[default]
    Dirty,
    Scrubbing,
    Scrubbed,
    Failed,
    Fresh,
}

impl BulkScrub {
    pub(crate) fn fresh(&mut self) {
        self.gen = self.gen.wrapping_add(1);
        self.state = BulkState::Fresh;
    }
    pub(crate) fn dropped(&mut self) {
        self.gen = self.gen.wrapping_add(1);
        self.state = BulkState::Dirty;
    }
    pub(crate) fn mapped(&mut self) { self.state = BulkState::Dirty; }
    pub(crate) const fn pending(&self) -> bool { matches!(self.state, BulkState::Dirty) }
    pub(crate) fn begin(&mut self) -> Option<u32> {
        if !self.pending() { return None; }
        self.state = BulkState::Scrubbing;
        Some(self.gen)
    }
    pub(crate) fn finish(&mut self, gen: u32, ok: bool) {
        if matches!(self.state, BulkState::Scrubbing) && self.gen == gen {
            self.state = if ok { BulkState::Scrubbed } else { BulkState::Failed };
        }
    }
    pub(crate) const fn usable(&self) -> bool {
        matches!(self.state, BulkState::Scrubbed | BulkState::Fresh)
    }
}

pub(crate) struct BulkScrubJob {
    pub(super) gen: u32,
    pub(super) mem: Arc<PinnedPages>,
    pub(super) pool: SksmPoolLayout,
    pub(super) pool_bytes: usize,
}

impl BulkScrubJob {
    pub(crate) fn begin_compute(
        scrub: &mut BulkScrub,
        mem: Arc<PinnedPages>,
        lay: &SksmComputeLayout,
    ) -> Option<Self> {
        let gen = scrub.begin()?;
        let pool = lay.pool();
        Some(Self { gen, mem, pool, pool_bytes: pool.total })
    }
    pub(crate) fn gen(&self) -> u32 { self.gen }
    pub(crate) fn run(&self) -> Result {
        let data = self.pool_bytes.saturating_sub(self.pool.table_bytes);
        self.mem.zero(self.pool.table_bytes, data)?;
        self.pool.reseed_tables(&self.mem)?;
        shim::dsb_sy();
        Ok(())
    }
}

pub(crate) fn release_after_unmap<B>(unmap: impl FnOnce(), bulk: B) { unmap(); drop(bulk); }
/// Brings a queue's `slot` and the idle graph it takes to one stamp: the graph's (`base`), or the
/// queue's where that is ahead, as it is once a parked queue ([`park_idle_queue`]) takes another
/// graph. The graph's stamp cells, in `supports`, then hold the stamp before the next command's, as
/// they do after a queue close. Left behind, they read as a command still running and, from 2^23
/// stamps on, as every later command done. Returns whether the cells moved.
pub(crate) fn carry_stamp(slot: &StampSlot, base: u64, supports: &[&FwObj]) -> bool {
    slot.set_base(base);
    let stamp = slot.current_stamp();
    if stamp == base { return false; }
    for support in supports {
        if support.cpu.is_null() || support.size < SKSM_SUPPORT_STAMP_OFF + 64 { continue; }
        // SAFETY: the cell lies within the `support.size` bytes at `support.cpu`, and no command
        // writes the cell of an idle graph.
        unsafe {
            core::ptr::write_volatile(
                support.cpu.add(SKSM_SUPPORT_STAMP_OFF).cast::<u32>(),
                (stamp as u32).wrapping_mul(0x100).to_le(),
            );
        }
        support.clean_range(SKSM_SUPPORT_STAMP_OFF, 64);
    }
    true
}
pub(super) fn zero_fw_obj(obj: &FwObj) { zero_fw_obj_except(obj, 0, 0); }
pub(super) fn zero_fw_obj_except(obj: &FwObj, keep_off: usize, keep_len: usize) {
    if obj.cpu.is_null() || obj.size == 0 { return; }
    let keep_off = keep_off.min(obj.size);
    let keep_end = keep_off.saturating_add(keep_len).min(obj.size);
    // SAFETY: both ranges lie within the `obj.size` bytes of coherent DMA memory at `obj.cpu`.
    unsafe {
        core::ptr::write_bytes(obj.cpu, 0, keep_off);
        core::ptr::write_bytes(obj.cpu.add(keep_end), 0, obj.size - keep_end);
    }
    obj.clean_all();
}

pub(super) fn seed_pointer_blocks(buf: &mut [u8], offsets: [usize; 2], v26: bool) {
    for off in offsets {
        let block = &mut buf[off..off + 0x80];
        if v26 {
            cmd::encode_sksm_pointer_block_v25g83(block);
        } else { cmd::encode_sksm_pointer_block(block); }
    }
}

#[inline]
pub(super) fn kick_entry_off(ts: u64) -> usize { ((ts & 0xff) as usize) * 0x200 }
#[inline]
pub(crate) fn sksm_item_consumed(prod: u32, done: u32, end: u32) -> bool {
    let count = SKSM_ITEM_RING_ENTRIES;
    let p = prod % count;
    let c = done % count;
    let unconsumed = (p + count - c) % count;
    let following = (p + count - (end % count)) % count;
    unconsumed <= following
}

/// # Safety
/// `ctx_cpu` must point to the 48 KiB WriteCombined context object (`SksmContext`) and
/// `wn_idx < 63`.
pub(super) unsafe fn init_sksm_work_node_wc(
    ctx_cpu: *mut u8, ctx_gpu_va: u64, wn_idx: usize, wn_word: u32, kicks: u32,
) {
    let wn_off = 0x4000 + wn_idx * 0x100;
    let wn_cnt_off = 0x8200 + wn_idx * 0x40;
    // SAFETY: Caller guarantees `ctx_cpu` covers `0xc000` bytes and `wn_idx < 63`.
    unsafe {
        let wn_ptr = ctx_cpu.add(wn_off);
        shim::zero_region(wn_ptr, 0xc8, false);
        core::ptr::write_volatile(wn_ptr.cast::<u64>(), (ctx_gpu_va + wn_cnt_off as u64).to_le());
        core::ptr::write_volatile(wn_ptr.add(0x08).cast::<u32>(), wn_word.to_le());
        core::ptr::write_volatile(wn_ptr.add(0x0c).cast::<u32>(), 0u32);
        core::ptr::write_volatile(wn_ptr.add(0x10).cast::<u32>(), 0x50u32.to_le());
        let wn_cnt = ctx_cpu.add(wn_cnt_off).cast::<u32>();
        core::ptr::write_volatile(wn_cnt, 0u32);
        shim::dsb_st();
        core::ptr::write_volatile(wn_cnt, kicks.to_le());
        shim::dsb_st();
    }
}

/// # Safety
/// As [`init_sksm_work_node_wc`].
pub(super) unsafe fn publish_sksm_work_node_wc(
    ctx_cpu: *mut u8, ctx_gpu_va: u64, wn_idx: usize, wn_word: u32, kicks: u32, shared: Option<u32>,
) {
    let Some(count) = shared else {
        // SAFETY: as the caller's.
        unsafe { init_sksm_work_node_wc(ctx_cpu, ctx_gpu_va, wn_idx, wn_word, kicks) };
        return;
    };
    // SAFETY: Caller guarantees `ctx_cpu` covers `0xc000` bytes and `wn_idx < 63`.
    unsafe {
        let wn_cnt = ctx_cpu.add(0x8200 + wn_idx * 0x40).cast::<u32>();
        core::ptr::write_volatile(wn_cnt, count.to_le());
    }
    shim::dsb_st();
}

/// # Safety
/// `ctx_cpu` must point to 48 KiB zeroed by `fw_alloc_wc` or `take_cached_ctx`.
pub(super) unsafe fn seed_sksm_ctx_state_wc(ctx_cpu: *mut u8, ctx_gpu_va: u64) {
    let work_head_va = ctx_gpu_va + 0x8100;
    // SAFETY: Caller guarantees `ctx_cpu` covers `0xc000` bytes.
    unsafe {
        core::ptr::write_volatile(ctx_cpu.cast::<u64>(), 0x0000_0100_0000_ffffu64.to_le());
        core::ptr::write_volatile(
            ctx_cpu.add(0x0020).cast::<u64>(), 0x0002_0000_0000_0000u64.to_le(),
        );
        core::ptr::write_volatile(
            ctx_cpu.add(0x0030).cast::<u64>(), 0x0000_0000_ff00_0000u64.to_le(),
        );
        core::ptr::write_volatile(ctx_cpu.add(0x8108).cast::<u64>(), work_head_va.to_le());
        shim::dsb_sy();
    }
}

pub(crate) const fn sksm_owner_published(
    submitted: u64, binding_start: u64, m5_cfg_published: bool,
) -> bool {
    submitted != binding_start || m5_cfg_published
}

pub(crate) const fn sksm_quarantine_releases_bound_ctx(
    published: bool, previous_queues_none: bool,
) -> bool {
    published && previous_queues_none
}

/// Queue-object lifecycle action taken by `SksmRenderGraph::rebind_g17p_queues`.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum RebindQueuesAction {
    /// Same owner, policy, and context: keep the current `queues` object and `binding_start`.
    KeepCurrent,
    /// Binding changed after the current `queues` object published: install fresh queues and retain
    /// the previous firmware-installed object until the new binding publishes.
    RetainOld,
    /// Binding changed before the current `queues` object ever published: install fresh queues and
    /// retire the unused current object immediately.
    RetireOld,
}

#[inline]
pub(crate) const fn sksm_rebind_queues_action(
    same_binding: bool, submitted: u64, binding_start: u64,
) -> RebindQueuesAction {
    if same_binding {
        RebindQueuesAction::KeepCurrent
    } else if submitted != binding_start {
        RebindQueuesAction::RetainOld
    } else {
        RebindQueuesAction::RetireOld
    }
}

/// Applies `action` to `previous` when replacing an installed `queues` object (`old`), returning
/// any object that should be retired immediately via `retire_queues()`.
#[inline]
pub(crate) fn sksm_replace_queues_slot<T>(
    action: RebindQueuesAction, previous: &mut Option<T>, old: T,
) -> Option<T> {
    match action {
        RebindQueuesAction::RetainOld => previous.replace(old),
        RebindQueuesAction::RetireOld => Some(old),
        RebindQueuesAction::KeepCurrent => None,
    }
}

/// Takes any retained `previous_queues` object to retire on `reset_for_pool()` once the current
/// binding has published at least one kick.
#[inline]
pub(crate) fn sksm_take_retired_previous_queues<T>(
    queues_published: bool, previous: &mut Option<T>,
) -> Option<T> {
    if queues_published { previous.take() } else { None }
}

/// Whether a recycled SKSM render graph allocates a fresh seeded `queues` object
/// (`rebind_g17p_queues`) when owner/policy/context changes instead of mutating `QueueRecord`s
/// in place. Only M5/M6 rebinds in place; all G17P/HAL200 chips (including T6040/T6041 `v26b123`)
/// allocate fresh seeded queue objects so firmware-mutated/cached `0xc0` records and job lists
/// are never rewritten under a live firmware instance.
#[inline]
pub(crate) const fn sksm_render_rebinds_fresh_queues(spec: &ChipSpec) -> bool {
    !spec.is_m5_family()
}

pub(crate) fn rebind_sksm_render_queue_records(
    queues: &mut [u8], is_m5: bool, qids: [u32; 2], work_head_va: u64, scheduler_va: u64,
) {
    let stride = if is_m5 { 0x80 } else { 0xc0 };
    for qid in qids {
        let off = qid as usize * stride;
        if let Some(rec) = queues.get_mut(off..off + stride) {
            cmd::put_sksm_queue_record_new_owner(rec, is_m5, work_head_va, scheduler_va);
        }
    }
}

impl SksmComputeGraph {
    pub(super) fn owner_published(&self) -> bool {
        sksm_owner_published(self.submitted, self.binding_start, self.m5_cfg_published)
    }
    #[inline]
    pub(super) fn layout(&self) -> SksmComputeLayout { self.lay }
    pub(super) fn client_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        self.layout().client_ranges()
    }
    pub(super) fn pages_of(&self, obj: CompObj) -> Result<MapPages<'_>> {
        Ok(match obj {
            CompObj::KickRing => MapPages::Pages(&self.kick_ring.pages),
            CompObj::Descriptors => MapPages::Pages(&self.descriptors.pages),
            CompObj::Preempt => MapPages::Pages(&self.preempt.pages),
            CompObj::Usage => MapPages::Pages(&self.usage.pages),
            CompObj::Operand => MapPages::Pages(&self.operand.pages),
            CompObj::Pool => MapPages::SplitCachedTail {
                pages: self.bulk.as_ref().ok_or(EINVAL)?.pool.range(0, self.pool_bytes)?,
                table_bytes: self.layout().pool().table_bytes,
            },
        })
    }
    pub(super) fn map_ranges(&self, vm: &Vm, with_lower: bool) -> Result {
        let lay = self.layout();
        for m in SKSM_COMPUTE_MAPS.iter() {
            map_graph_range(
                Some(vm), &self.fw, lay.range(m.obj), m.perm(self.is_m5),
                m.lower_map(self.is_m5, with_lower && m.lower), self.pages_of(m.obj)?,
            )?;
        }
        Ok(())
    }
    pub(super) fn map_bulk_lower(&self) -> Result {
        let lay = self.layout();
        for m in SKSM_COMPUTE_MAPS.iter().filter(|m| m.bulk && m.lower) {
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
    pub(super) fn begin_bulk_scrub(&mut self) -> Option<BulkScrubJob> {
        let mem = self.bulk.as_ref()?.pool.clone();
        BulkScrubJob::begin_compute(&mut self.bulk_scrub, mem, &self.lay)
    }
    pub(crate) fn scrub_given_back(&mut self) {
        let Some(job) = self.begin_bulk_scrub() else { return; };
        let ranges = self.layout().bulk_lower_ranges();
        self.fw.unmap_lower_ranges(&ranges);
        let ok = job.run().is_ok() && self.map_bulk_lower().is_ok();
        if ok {
            self.fw.sync_and_tlbi_fw();
        } else {
            self.fw.unmap_lower_ranges(&ranges);
        }
        self.bulk_scrub.finish(job.gen(), ok);
    }
    pub(super) fn restore_bulk(&mut self, ddev: &AuroraDrmDevice<kernel::drm::Registered>) -> Result {
        if self.bulk.is_some() { return Ok(()); }
        self.bulk = Some(SksmComputeBulk::new(ddev, &self.layout())?);
        if let Err(e) = self.map_bulk_lower() { self.free_bulk(); return Err(e); }
        self.bulk_scrub.fresh();
        self.fw.sync_and_tlbi_fw();
        Ok(())
    }
    #[inline(never)]
    pub(super) fn reclaim_open_bulk_take(&mut self) -> Option<KBox<ReclaimedComputeBulk>> {
        if self.bulk.is_none() || !self.is_drained() || !self.pool_settled()
            || !self.fw.is_healthy() || self.fw.stopped() || self.fw.is_classic_recovering()
            || self.fw.is_sleep_paused_or_parked()
        {
            return None;
        }
        // The backlog worker may wait for the queue lock held here, so this must not reclaim.
        let slot = KBox::<ReclaimedComputeBulk>::new_uninit(GFP_NOWAIT).ok()?;
        let fw = self.fw.clone();
        // Hold the kick gate across `release_freelist()` so `stage_c_drain()` waits
        // for completion instead of stopping firmware mid-release and poisoning the ctx.
        let _gate = fw.try_enter_kick_gate()?;
        if fw.is_sleep_paused_or_parked() {
            return None;
        }
        if self.pool_used {
            if !self.ctx.release_freelist(self.fl_gen, self.fl_slot) {
                return None;
            }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
            self.pool_used = false;
        }
        drop(_gate);
        let bulk = self.bulk.take()?;
        let grown_pool = self.grown_pool.take();
        if !self.is_m5 {
            if let Some(ref p) = grown_pool {
                self.fw.note_vacated_pool(
                    self.mapped_asid, self.fl_slot, p.fl_gen, p.obj.gva, p.obj.bytes,
                    crate::fw::VacatedPoolKind::ComputeBulkReclaim,
                );
            }
        }
        self.g18_hwm = None;
        let lay = self.layout();
        self.fw.unmap_lower_ranges(&lay.bulk_lower_ranges());
        self.bulk_scrub.dropped();
        self.comp_last_pub_ns = 0;
        self.grown_pool_last_pub_ns = 0;
        Some(slot.write(ReclaimedComputeBulk {
            _bulk: bulk,
            client_ranges: lay.bulk_client_ranges(),
            grown_pool,
        }))
    }
    pub(super) fn install_open_bulk(&mut self, bulk: &mut Option<SksmComputeBulk>) -> Result {
        let taken = bulk.take().ok_or(EINVAL)?;
        self.bulk = Some(taken);
        if let Err(e) = self.map_bulk_lower() {
            self.fw.unmap_lower_ranges(&self.layout().bulk_lower_ranges());
            self.bulk_scrub.dropped();
            *bulk = self.bulk.take();
            return Err(e);
        }
        let pool = self.layout().pool();
        if self.is_m5 {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
        } else {
            pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fl_synced_rgen = self.fw.reset_generation();
        }
        self.bulk_scrub.fresh();
        self.bulk_scrub.mapped();
        self.needs_reconfig = true;
        self.comp_last_pub_ns = shim::coarse_now_ns();
        self.fw.sync_and_tlbi_fw();
        Ok(())
    }
    pub(crate) fn unbind_vm(&mut self, vm: &Vm) {
        vm.unmap_internal_ranges(&self.client_ranges());
        if let Some(p) = self.grown_pool.take() {
            if !self.is_m5 {
                self.fw.note_vacated_pool(
                    vm.asid(), self.fl_slot, p.fl_gen, p.obj.gva, p.obj.bytes,
                    crate::fw::VacatedPoolKind::ComputeUnbind,
                );
            }
            vm.unmap_internal_ranges(&[(p.obj.gva, p.obj.bytes)]);
        }
        if self.mapped_vm_id == vm.id {
            self.mapped_vm_id = 0;
            self.wn_since = None;
            self.room_since = None;
            self.consume_since = None;
        }
    }
    pub(crate) fn unbind_pinned_vm(&mut self) {
        if let Some(vm) = self.pinned_vm.take() {
            vm.release_quarantined_sksm_wns(self.qid);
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
        !self.pool_used || self.freelist_counters_settled()
    }

    pub(super) fn kill_cookie_seed(&self) -> u64 {
        (u64::from(self.qid) + 1) | (self.submitted.wrapping_add(1) << 16)
    }

    pub(crate) fn hold_log_info(&self) -> (u32, u32, u64, u32, u32) {
        (self.qid, self.mapped_asid, self.submitted, self.item_prod, self.read_item_done())
    }

    /// Under the quarantine lock, checks whether an unkilled `v26b123` graph needs kill
    /// escalation (either because a sibling killed the shared `SksmContext`, or because it is
    /// still undrained/unsettled after a recovery restart). If `ctx` already carries a kill
    /// cookie, attaches it immediately under the lock; otherwise reserves `seed` on
    /// `self.kill_cookie` so no concurrent sweep can recycle or re-pick the graph while
    /// `ctx.kill(seed, true, ctx.is_failed())` runs outside the quarantine lock.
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
            false,
            self.held_until_stop,
            self.quarantined_undrained,
            self.kill_cookie,
            self.ctx.killed(),
            &self.kill_acked,
            &self.kill_ack_rgen,
            self.quarantine_rgen,
            cur_rgen,
            stopped,
            self.pool_used,
            false,
            || self.is_drained(),
            || self.pool_settled(),
            || self.freelist_counters_settled(),
            was_killed,
        )
    }
    pub(super) fn scrub_client_state(&self) {
        zero_fw_obj(&self.preempt);
        zero_fw_obj(&self.usage);
        zero_fw_obj(&self.operand);
        if !self.is_m5 { zero_fw_obj(&self.kick_ring); zero_fw_obj(&self.descriptors); }
    }
    pub(super) fn bind_vm(&mut self, vm: &Vm) -> Result {
        if self.mapped_vm_id == vm.id { return Ok(()); }
        if !self.bulk_scrub.usable() { return Err(EINVAL); }
        self.scrub_client_state();
        self.bulk_scrub.mapped();
        if !self.is_m5 { self.kick_parent.clear(); }
        self.map_ranges(vm, false)?;
        let pool = self.layout().pool();
        if self.is_m5 {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
        } else {
            pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fl_synced_rgen = self.fw.reset_generation();
        }
        self.fw.sync_and_tlbi_fw();
        if self.mapped_asid != vm.asid() {
            self.needs_reconfig = true;
            self.mapped_asid = vm.asid();
        }
        self.mapped_vm_id = vm.id;
        self.comp_last_pub_ns = shim::coarse_now_ns();
        Ok(())
    }
    #[allow(clippy::too_many_arguments)]
    pub(super) fn checkout_or_create(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Arc<Firmware>, vm: &Vm,
        spec: &ChipSpec, qid: u32, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
        stamp_slot: &Arc<StampSlot>,
    ) -> Result<KBox<Self>> {
        if let Some(mut sc) = fw.take_sksm_comp_graph(qid) {
            if !sc.bulk_scrub.usable() { sc.free_bulk(); }
            if let Err(e) = sc.restore_bulk(ddev) {
                fw.return_sksm_comp_graph(sc);
                return Err(e);
            }
            if let Err(e) = sc.bind_vm(vm) {
                sc.unbind_vm(vm);
                fw.return_sksm_comp_graph(sc);
                return Err(e);
            }
            sc.set_policy(policy);
            sc.set_owner(owner_pid);
            sc.set_context(ctx);
            sc.binding_start = sc.submitted;
            sc.m5_cfg_published = false;
            if carry_stamp(stamp_slot, sc.stamp_base, &[&sc.support]) {
                sc.last_target_stamp = None;
            }
            ctx.set_asid(vm.asid());
            fw.register_slot(
                qid, stamp_slot.clone(), (sc.support.cpu as usize) + SKSM_SUPPORT_STAMP_OFF,
                vm.asid(), u32::MAX, Some(sksm_compute_watch(qid, sc.is_m5, ctx)),
            );
            return Ok(sc);
        }
        Self::create(ddev, fw.clone(), vm, spec, qid, policy, owner_pid, ctx, stamp_slot)
    }
    pub(super) fn set_policy(&mut self, policy: &SksmPolicy) {
        if self.policy == *policy { return; }
        // SAFETY: `graph.cpu` is 48 KiB coherent DMA memory, the record its first 0xc0 bytes.
        let rec = unsafe { core::slice::from_raw_parts_mut(self.graph.cpu, 0xc0) };
        cmd::put_sksm_queue_record_policy(rec, self.is_m5, policy);
        self.graph.clean_range(0, 0xc0);
        self.policy = *policy;
        self.needs_reconfig = true;
    }
    pub(super) fn set_owner(&mut self, owner_pid: u32) {
        if self.owner_pid == owner_pid { return; }
        // SAFETY: `graph.cpu` is 48 KiB coherent DMA memory, the record its first 0xc0 bytes.
        let rec = unsafe { core::slice::from_raw_parts_mut(self.graph.cpu, 0xc0) };
        cmd::put_sksm_queue_record_owner(rec, self.is_m5, owner_pid);
        self.graph.clean_range(0, 0xc0);
        self.owner_pid = owner_pid;
        self.needs_reconfig = true;
    }
    pub(super) fn set_context(&mut self, ctx: &Arc<SksmContext>) {
        ctx.note_qid(self.qid);
        if Arc::ptr_eq(self.ctx.current(), ctx) { return; }
        // SAFETY: `graph.cpu` is 48 KiB coherent DMA memory, the record its first 0xc0 bytes.
        let rec = unsafe { core::slice::from_raw_parts_mut(self.graph.cpu, 0xc0) };
        cmd::put_sksm_queue_record_new_owner(
            rec, self.is_m5, ctx.work_head_va(), ctx.scheduler_va(),
        );
        self.graph.clean_range(0, 0xc0);
        drop(self.ctx.rebind(ctx.clone()));
        self.needs_reconfig = true;
    }
    #[inline(never)]
    pub(super) fn init_buffers(
        &mut self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, policy: &SksmPolicy,
        owner_pid: u32, work_head_va: u64, scheduler_va: u64,
    ) -> Result {
        self.bulk = Some(SksmComputeBulk::new(ddev, &self.lay)?);
        // SAFETY: `support` is 16 KiB (M5) or 48 KiB (G17P).
        unsafe {
            let ss = core::slice::from_raw_parts_mut(self.support.cpu, self.support.size);
            if !self.is_m5 {
                let sva = self.support.gpu_va;
                put_u64(ss, 0x000, sva + PAGE_SIZE as u64);
                put_u64(ss, 0x100, sva + PAGE_SIZE as u64 + 4);
                put_u32(ss, 0x110, 0x50);
                put_u32(ss, PAGE_SIZE + 4, 1);
            }
        }
        self.support.clean_all();
        let gva = self.graph.gpu_va;
        // SAFETY: `graph` is 48 KiB coherent DMA memory.
        unsafe {
            let gs = core::slice::from_raw_parts_mut(self.graph.cpu, 0xc000);
            seed_pointer_blocks(gs, [0x0100, SKSM_GRAPH_CURSORS_OFF], self.is_v26b123);
            put_u64(gs, 0x0208, gva + 0x0200);
            cmd::encode_sksm_queue_record(
                &mut gs[0x0000..0x00c0], self.is_m5, gva + SKSM_GRAPH_CURSORS_OFF as u64,
                gva + SKSM_GRAPH_ITEMS_OFF as u64, work_head_va, scheduler_va, policy, owner_pid,
            );
        }
        self.graph.clean_all();
        Ok(())
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn alloc_graph_box(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: Arc<Firmware>, vm: &Vm,
        lay: SksmComputeLayout, qid: u32, policy: &SksmPolicy, owner_pid: u32,
        ctx: &Arc<SksmContext>,
    ) -> Result<KBox<Self>> {
        let is_m5 = lay.is_m5;
        let is_v26b123 = lay.is_v26b123;
        let is_hal400 = lay.is_hal400;
        let fl_slot = qid + 1;
        let sleep_epoch = fw.sleep_epoch();
        let zero_charge =
            ddev.registration_data_with(|reg| gem::MemReservation::kernel(&reg.ledger, 0));
        let mut g = KBox::try_init(
            try_init!(Self {
                kick_ring: {
                    let (gva, bytes) = lay.range(CompObj::KickRing);
                    fw.alloc_fw_obj_with_lower_wc_nosync(bytes as usize, gva)?
                },
                descriptors: {
                    let (gva, bytes) = lay.range(CompObj::Descriptors);
                    fw.alloc_fw_obj_with_lower_wc_fw_cached_nosync(bytes as usize, gva, !is_m5)?
                },
                graph: fw.alloc_fw_obj_wc_nosync(0xc000, false)?,
                support: fw.alloc_fw_obj_wc_nosync(if is_m5 { PAGE_SIZE } else { 0xc000 }, false)?,
                records: fw.alloc_fw_obj_wc_nosync(
                    SKSM_COMP_REC_SLOTS * SKSM_COMP_REC_STRIDE, false,
                )?,
                m5_ticks: if is_m5 {
                    Some(fw.alloc_fw_obj_wc_nosync(SKSM_COMP_REC_SLOTS * 16, true)?)
                } else { None },
                cfg_records: if is_m5 {
                    Some(fw.alloc_fw_obj_wc_fw_cached_nosync(SKSM_COMP_CFG_BYTES)?)
                } else { None },
                preempt: {
                    let (gva, bytes) = lay.range(CompObj::Preempt);
                    fw.alloc_fw_obj_with_lower_wc_nosync(bytes as usize, gva)?
                },
                usage: {
                    let (gva, bytes) = lay.range(CompObj::Usage);
                    fw.alloc_fw_obj_with_lower_wc_nosync(bytes as usize, gva)?
                },
                operand: {
                    let (gva, bytes) = lay.range(CompObj::Operand);
                    fw.alloc_fw_obj_with_lower_wc_nosync(bytes as usize, gva)?
                },
                context_high: if is_m5 {
                    None
                } else {
                    Some(fw.alloc_fw_obj_nosync(0x20000, false)?)
                },
                fl_ctrl: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, true)?,
                fl_state: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, true)?,
                bulk: None,
                fw, _retained_charge: zero_charge, qid, is_m5, is_v26b123, is_hal400, lay,
                registered: None, registered_sleep_epoch: sleep_epoch,
                mapped_vm_id: 0, mapped_asid: vm.asid(), stamp_base: 0, last_reset_gen: 0,
                needs_reconfig: false, needs_steady_cfg: false,
                kick_gva: lay.range(CompObj::KickRing).0,
                desc_gva: lay.range(CompObj::Descriptors).0,
                ctx: ContextBinding::new(ctx.clone()),
                preempt_gva: lay.range(CompObj::Preempt).0,
                usage_gva: lay.range(CompObj::Usage).0,
                operand_gva: lay.range(CompObj::Operand).0,
                bulk_scrub: BulkScrub::default(),
                pool_bytes: lay.pool().total,
                grown_pool: None, g18_hwm: None,
                comp_last_pub_ns: shim::coarse_now_ns(), grown_pool_last_pub_ns: 0,
                fl_slot, fl_gen: 1, fl_synced_rgen: 0, pool_used: false, item_prod: 0,
                desc_slots: lay.desc_slots(),
                rec_item_end <- pin_init::init_array_from_fn(|_| None),
                desc_item_end <- pin_init::init_array_from_fn(|_| None),
                last_target_stamp: None, submitted: 0, binding_start: 0, wn_since: None,
                room_since: None, m5_installed: false, m5_cfg_published: false,
                m5_install_end: None, consume_since: None, policy: *policy,
                owner_pid, started: 0, kick_parent: KickParent::none(), kill_cookie: 0,
                kill_acked: AtomicBool::new(false), kill_ack_rgen: AtomicU64::new(0),
                quarantine_rgen: 0, quarantined_undrained: false, pinned_vm: None,
                quarantine_claim: None, held_until_stop: false,
            }? Error),
            GFP_KERNEL,
        )?;
        g._retained_charge = charge_retained(
            ddev,
            &[
                &g.kick_ring, &g.descriptors, &g.graph, &g.support, &g.records,
                &g.preempt, &g.usage, &g.operand, &g.fl_ctrl, &g.fl_state,
            ],
            &[g.context_high.as_ref(), g.cfg_records.as_ref(), g.m5_ticks.as_ref()],
        );
        Ok(g)
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn create(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: Arc<Firmware>, vm: &Vm,
        spec: &ChipSpec, qid: u32, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
        stamp_slot: &Arc<StampSlot>,
    ) -> Result<KBox<Self>> {
        let is_m5 = spec.is_m5_family();
        let is_v26b123 = spec.is_sksm_v26b123();
        let is_hal400 = spec.is_hal400();
        let (clusters, uscs) = ddev.registration_data_with(|reg| {
            (reg.topo.num_clusters_total, reg.topo.num_cores_total)
        });
        let lay = SksmComputeLayout::new_for_spec(
            is_m5, is_v26b123, is_hal400, clusters, uscs, fw.g18_dir_lanes(), qid,
        )?;
        let pool = lay.pool();
        let fl_slot = qid + 1;
        let scheduler_va = ctx.scheduler_va();
        let work_head_va = ctx.work_head_va();
        let mut g = Self::alloc_graph_box(ddev, fw, vm, lay, qid, policy, owner_pid, ctx)?;
        g.init_buffers(ddev, policy, owner_pid, work_head_va, scheduler_va)?;
        if let Err(e) = g.map_ranges(vm, true) { g.unbind_vm(vm); return Err(e); }
        g.mapped_vm_id = vm.id;
        // Only a prepared graph can name this context in firmware.
        ctx.note_qid(qid);
        pool.install(&g.fw, fl_slot, &g.fl_ctrl, &g.fl_state);
        g.fw.sync_and_tlbi_fw();
        carry_stamp(stamp_slot, g.stamp_base, &[&g.support]);
        ctx.set_asid(vm.asid());
        g.fw.register_slot(
            qid, stamp_slot.clone(), (g.support.cpu as usize) + SKSM_SUPPORT_STAMP_OFF, vm.asid(),
            u32::MAX, Some(sksm_compute_watch(qid, g.is_m5, &g.ctx)),
        );
        g.fw.register_sksm_queue(
            qid, g.graph.gpu_va, (g.graph.cpu as usize) + SKSM_GRAPH_CURSORS_OFF,
        );
        g.last_reset_gen = g.fw.reset_generation();
        g.fl_synced_rgen = g.last_reset_gen;
        Ok(g)
    }
    pub(super) fn append_item(&mut self, item_va: u64) {
        let idx = (self.item_prod % SKSM_ITEM_RING_ENTRIES) as usize;
        let off = SKSM_GRAPH_ITEMS_OFF + idx * 8;
        // SAFETY: `off + 8 <= 0x8000` inside `graph`.
        unsafe {
            core::ptr::write_volatile(self.graph.cpu.add(off).cast::<u64>(), item_va.to_le());
        }
        self.item_prod = (self.item_prod + 1) % SKSM_ITEM_RING_ENTRIES;
    }
    /// Publish the compute item-ring producer pointer after ordering all prior descriptor,
    /// record, and item-ring stores in the full-system domain. Callers immediately follow with
    /// `submit_sksm_work_slot`, which orders this producer store before work-ring publication
    /// and doorbell ringing.
    pub(super) fn publish_item_prod(&self) {
        shim::dsb_st();
        let prod_off = SKSM_GRAPH_CURSORS_OFF + cmd::sksm_pointer_prod_off(self.is_v26b123);
        // SAFETY: `prod_off + 4 <= 0xc000` inside `graph`.
        unsafe {
            core::ptr::write_volatile(
                self.graph.cpu.add(prod_off).cast::<u32>(), self.item_prod.to_le(),
            );
        }
    }
    pub(super) fn read_item_done(&self) -> u32 {
        // SAFETY: `SKSM_GRAPH_CURSORS_OFF` is inside `graph`.
        unsafe {
            u32::from_le(core::ptr::read_volatile(
                self.graph.cpu.add(SKSM_GRAPH_CURSORS_OFF).cast::<u32>(),
            ))
        }
    }
    pub(super) fn slot_consumed(&self, dslot: usize, rslot: usize) -> bool {
        let done = self.read_item_done();
        let ok = |need: Option<u32>| {
            need.is_none_or(|end| sksm_item_consumed(self.item_prod, done, end))
        };
        ok(self.desc_item_end[dslot]) && ok(self.rec_item_end[rslot])
    }
    pub(super) fn ticks(&self, rslot: usize) -> (*mut u8, u64) {
        match &self.m5_ticks {
            // SAFETY: `rslot < SKSM_COMP_REC_SLOTS`, so `rslot * 16 + 16 <= m5_ticks.size`.
            Some(t) => (unsafe { t.cpu.add(rslot * 16) }, t.gpu_va + (rslot * 16) as u64),
            None => {
                let at = rslot * SKSM_COMP_REC_STRIDE + SKSM_REC_TS_OFF;
                // SAFETY: `rslot < SKSM_COMP_REC_SLOTS`, so `at + 0x10 <= records.size`.
                (unsafe { self.records.cpu.add(at) }, self.records.gpu_va + at as u64)
            }
        }
    }
    pub(super) fn cfg_record(&self, rslot: usize) -> (*mut u8, u64) {
        let (obj, off) = match (sksm_comp_cfg_at(self.is_m5, rslot), &self.cfg_records) {
            (CompCfgAt::Cached(off), Some(cfg)) => (cfg, off),
            (CompCfgAt::Records(off), _) => (&self.records, off),
            (CompCfgAt::Cached(_), None) => (&self.records, rslot * SKSM_COMP_REC_STRIDE),
        };
        // SAFETY: `rslot < SKSM_COMP_REC_SLOTS`, so `off + SKSM_QUEUE_CONFIG_BYTES <= obj.size`.
        (unsafe { obj.cpu.add(off) }, obj.gpu_va + off as u64)
    }
    pub(super) fn pool_blocks(&self) -> usize {
        self.grown_pool.as_ref().map_or(self.layout().pool().blocks, |p| p.blocks)
    }
    pub(super) fn current_pool_gva(&self) -> u64 {
        self.grown_pool.as_ref().map_or(self.layout().pool().gva, |p| p.obj.gva)
    }
    pub(super) fn pool_covers_compute(&self, cmd: &DecodedCmd, need: usize) -> bool {
        compute_pool_covers(self.is_hal400, self.pool_blocks(), self.g18_hwm, cmd, need)
    }
    pub(super) fn install_g18_pool_unlocked(
        &mut self, vm_id: u32, asid: u32, obj: &mut Option<GrownObj>,
        hwm: hal400::ComputePoolHwm, pool: SksmPoolLayout,
    ) -> Result<Option<GrownPool>> {
        if self.mapped_vm_id != vm_id || !self.is_hal400 { return Err(EINVAL); }
        if self.g18_hwm.is_some_and(|cur| cur.covers(&hwm) && self.pool_blocks() >= cur.blocks) {
            return Ok(None);
        }
        if !self.is_drained() || !self.pool_settled() { return Err(EAGAIN); }
        if self.pool_used {
            if !self.ctx.release_freelist(self.fl_gen, self.fl_slot) { return Err(EIO); }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.pool_used = false;
        }
        let replaced = if let Some(new_obj) = obj.take() {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fw.sync_and_tlbi_fw();
            self.fw.log_m5_compute_pool_grown(self.qid, asid, pool.blocks, new_obj.gva);
            self.grown_pool_last_pub_ns = shim::coarse_now_ns();
            self.grown_pool.replace(GrownPool::new(new_obj, pool.blocks, self.fl_gen))
        } else {
            if self.pool_blocks() < hwm.blocks { return Err(EINVAL); }
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fw.sync_and_tlbi_fw();
            None
        };
        let mut stored = hwm;
        stored.blocks = self.pool_blocks();
        self.g18_hwm = Some(stored);
        Ok(replaced)
    }
    pub(super) fn install_pool_unlocked(
        &mut self, vm_id: u32, asid: u32, obj: &mut Option<GrownObj>, blocks: usize,
        pool: SksmPoolLayout,
    ) -> Result<Option<GrownPool>> {
        if self.mapped_vm_id != vm_id { return Err(EINVAL); }
        if self.pool_blocks() >= blocks { return Ok(None); }
        if !self.is_drained() || !self.pool_settled() { return Err(EAGAIN); }
        if self.pool_used {
            if !self.ctx.release_freelist(self.fl_gen, self.fl_slot) { return Err(EIO); }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig |= !self.is_m5;
            self.pool_used = false;
        }
        let obj = obj.take().ok_or(EINVAL)?;
        if self.is_m5 {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fw.sync_and_tlbi_fw();
            self.fw.log_m5_compute_pool_grown(self.qid, asid, blocks, obj.gva);
        } else {
            pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fl_synced_rgen = self.fw.reset_generation();
            self.fw.sync_and_tlbi_fw();
        }
        self.grown_pool_last_pub_ns = shim::coarse_now_ns();
        let old = self.grown_pool.replace(GrownPool::new(obj, blocks, self.fl_gen));
        if !self.is_m5 {
            if let Some(ref prev) = old {
                self.fw.note_vacated_pool(
                    asid, self.fl_slot, prev.fl_gen, prev.obj.gva, prev.obj.bytes,
                    crate::fw::VacatedPoolKind::ComputeReplace,
                );
            }
        }
        Ok(old)
    }
    pub(super) fn vacate_grown_pool(&mut self) -> Option<GrownPool> {
        if self.grown_pool.is_none() || self.bulk.is_none() { return None; }
        if !self.is_drained() || !self.pool_settled() || self.m5_install_end.is_some() {
            return None;
        }
        if self.pool_used {
            if !self.ctx.release_freelist(self.fl_gen, self.fl_slot) { return None; }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
            self.pool_used = false;
        }
        self.restore_default_pool();
        let old = self.grown_pool.take();
        self.grown_pool_last_pub_ns = 0;
        if !self.is_m5 {
            if let Some(ref p) = old {
                self.fw.note_vacated_pool(
                    self.mapped_asid, self.fl_slot, p.fl_gen, p.obj.gva, p.obj.bytes,
                    crate::fw::VacatedPoolKind::ComputeVacate,
                );
            }
        }
        old
    }
    /// As [`SksmRenderGraph::settle_for_park`], for a compute graph.
    pub(super) fn settle_for_park(&mut self) -> bool {
        if !self.is_drained() || !self.pool_settled() || self.m5_install_end.is_some() {
            return false;
        }
        if self.pool_used {
            if !self.ctx.release_freelist(self.fl_gen, self.fl_slot) { return false; }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
            self.pool_used = false;
        }
        true
    }
    pub(super) fn restore_default_pool(&mut self) {
        if self.grown_pool.is_none() && self.g18_hwm.is_none() { return; }
        self.g18_hwm = None;
        let pool = self.layout().pool();
        if self.is_m5 {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
        } else {
            pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fl_synced_rgen = self.fw.reset_generation();
        }
        self.fw.sync_and_tlbi_fw();
    }
    pub(super) fn reset_for_pool(&mut self) {
        self.fl_gen = next_freelist_gen(self.fl_gen);
        self.pool_used = false;
        self.rec_item_end = [None; SKSM_COMP_REC_SLOTS];
        self.desc_item_end = [None; SKSM_COMP_DESC_SLOTS];
        self.last_target_stamp = None;
        self.m5_cfg_published = false;
        if self.m5_install_end.take().is_some_and(|(_, at, _)| at == self.fw.reset_generation()) {
            self.m5_installed = true;
        }
        self.needs_reconfig = true;
        self.restore_default_pool();
    }
    pub(crate) fn leave_quarantine(mut g: KBox<Self>, fw: &Firmware, stopped: bool) {
        let qid = g.qid;
        match quarantine_exit(stopped, || g.items_consumed() || g.retract_unread(fw)) {
            QuarantineExit::Free => {
                fw.finish_slot(qid);
                g.unbind_pinned_vm();
                g.ctx.qids.give_back(qid);
                drop(g);
                fw.free_qid(qid);
            }
            QuarantineExit::Keep => fw.quarantine_sksm_comp_graph(g),
            QuarantineExit::Recycle => {
                let published = g.owner_published();
                if published && g.pool_used && !g.ctx.release_freelist(g.fl_gen, g.fl_slot) {
                    if !g.held_until_stop {
                        g.held_until_stop = true;
                        fw.note_quarantine_held(false);
                    }
                    fw.quarantine_sksm_comp_graph(g);
                    return;
                }
                fw.finish_slot(qid);
                g.reset_for_pool();
                g.unbind_pinned_vm();
                g.last_target_stamp = None;
                g.kill_cookie = 0;
                g.quarantined_undrained = false;
                g.kill_acked.store(false, Ordering::Release);
                g.kill_ack_rgen.store(0, Ordering::Release);
                drop(g.quarantine_claim.take());
                if published {
                    drop(g.ctx.consumed());
                }
                g.ctx.qids.give_back(qid);
                fw.return_sksm_comp_graph(g);
                if published {
                    fw.release_killed_sched_page(qid);
                }
                fw.free_qid(qid);
            }
        }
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
        target_stamp_drained(self.stored_stamp(), Some(target), self.is_m5)
    }
    pub(super) fn freelist_counters_settled(&self) -> bool {
        sksm_freelist_counters_settled(
            self.is_hal400, self.is_m5 && !self.fw.spec().is_j813_forms(), &self.fl_ctrl,
            &self.fl_state,
        )
    }
    pub(super) fn pool_settled(&self) -> bool {
        sksm_pool_settled(
            self.is_m5, self.pool_used, self.fw.reset_generation(), self.fl_synced_rgen,
            || self.freelist_counters_settled(),
        )
    }
    fn retract_unread(&mut self, fw: &Firmware) -> bool {
        if !self.m5_installed || self.m5_install_end.is_some() || self.ctx.bound.is_some()
            || self.kill_cookie == 0
        {
            return false;
        }
        let Some(_gate) = fw.killed_queue_gate(&[self.qid], self.quarantine_rgen) else {
            return false;
        };
        let old = [self.item_prod];
        let (d, r, _) = self.item_cursors();
        let (done, read) = ([d], [r]);
        let Some(tail) = killed_item_tail(
            self.kill_acked.load(Ordering::Acquire), !fw.is_classic_recovering(), old, done, read,
        ) else { return false };
        [self.item_prod] = tail;
        self.publish_item_prod();
        self.kick_parent.clear();
        shim::dsb_sy();
        self.started = 0;
        self.registered = None;
        self.consume_since = None;
        fw.log_sksm_retracted(self.qid, &old, &tail);
        true
    }

    pub(super) fn item_cursors(&self) -> (u32, u32, u32) {
        self.graph.sync_for_cpu(SKSM_GRAPH_CURSORS_OFF, 0x80);
        // SAFETY: `SKSM_GRAPH_CURSORS_OFF + 0x80 <= 0xc000`.
        unsafe {
            let done = u32::from_le(core::ptr::read_volatile(
                self.graph.cpu.add(SKSM_GRAPH_CURSORS_OFF).cast::<u32>(),
            ));
            let read = u32::from_le(core::ptr::read_volatile(
                self.graph.cpu.add(SKSM_GRAPH_CURSORS_OFF + 0x30).cast::<u32>(),
            ));
            (done, read, self.item_prod)
        }
    }
    pub(super) fn items_consumed(&self) -> bool {
        let (done, read, prod) = self.item_cursors();
        done == prod && read == prod
    }
    pub(super) fn stored_stamp(&self) -> u32 {
        self.support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
        // SAFETY: `SKSM_SUPPORT_STAMP_OFF + 4 <= PAGE_SIZE`.
        unsafe {
            u32::from_le(core::ptr::read_volatile(
                self.support.cpu.add(SKSM_SUPPORT_STAMP_OFF).cast::<u32>(),
            ))
        }
    }
    pub(super) fn fault_pending(&self, fault: Option<u32>) -> bool {
        let Some(target) = self.last_target_stamp else { return false; };
        fault.is_some() && self.submitted != 0
            && compute_fault_pending(fault, self.items_consumed(), self.stored_stamp(), target)
    }
}

pub(crate) fn target_stamp_drained(cur: u32, target: Option<u32>, is_m5: bool) -> bool {
    target.is_none_or(|t| crate::target::stamp_passed(cur, t, is_m5))
}

pub(crate) const fn compute_fault_pending(
    fault: Option<u32>, consumed: bool, stored: u32, target: u32,
) -> bool {
    let Some(fault) = fault else { return false; };
    let witness = if crate::fence::stamp_newer(fault, stored) { fault } else { stored };
    !(consumed && (target == 0 || witness.wrapping_sub(target) < 0x8000_0000))
}

impl SksmComputeGraph {
    pub(super) fn reclaimable_scratch_bytes(&self) -> u64 {
        let mut bytes = self.bulk.as_ref().map_or(0, |b| b._charge.bytes());
        if let Some(ref p) = self.grown_pool {
            bytes = bytes.saturating_add(p.obj.mem().size() as u64);
        }
        bytes
    }
}

impl PooledGraph for SksmComputeGraph {
    fn warm(&self) -> bool { self.bulk.is_some() }
    fn warm_bytes(&self) -> u64 { self.bulk.as_ref().map_or(0, |b| b._charge.bytes()) }
    fn named_asid(&self) -> u32 { self.mapped_asid }
    fn firmware_done(&self) -> bool { self.is_drained() }
    fn shrink(&mut self) { self.free_bulk(); }
    fn scrub_pending(&self) -> bool { self.bulk.is_some() && self.bulk_scrub.pending() }
}

impl Drop for SksmComputeGraph {
    fn drop(&mut self) {
        self.fw.finish_slot(self.qid);
        self.unbind_pinned_vm();
        self.fw.unregister_sksm_queue(self.qid);
        self.fw.unmap_lower_ranges(&self.layout().lower_ranges());
    }
}
