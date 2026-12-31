// SPDX-License-Identifier: GPL-2.0-only

//! Submit ring reservation, Classic TX coalescing, work/doorbell kicks, and devctl.

use super::*;

/// Encodes a 0x20-byte G17P `page_pool_desc` row.
///
/// For render pools (`preserve_word3 = true`), writes only words 0..2 so firmware-owned word 3
/// (`+0x18`) survives every reload across all G17P chips (T8140, T6040, T6041; matching stock
/// `asahi/g17/runtime/render/pools.rs` and `sksm_install_page_pool_m5()` on G17P silicon).
/// For compute pools (`preserve_word3 = false`), zeroes word 3 as stock compute pool init does.
#[inline]
pub(crate) fn encode_g17p_page_pool_desc(
    row: &mut [u8], page_list_gva: u64, blocks: usize, preserve_word3: bool,
) {
    let pages = (blocks as u64) * 0x100;
    put_u64(row, 0x00, (0x4_0000u64 << 41) | (page_list_gva >> 7));
    put_u64(row, 0x08, pages << 33);
    put_u64(row, 0x10, pages);
    if !preserve_word3 {
        put_u64(row, 0x18, 0);
    }
}

#[derive(Copy, Clone, PartialEq, Eq)]
pub(crate) enum SubmitRing {
    Classic(usize),
    Sksm(usize),
}

pub(crate) struct RingRoom<'a> {
    fw: &'a Firmware,
    ring: SubmitRing,
    n: u32,
}

impl RingRoom<'_> {
    pub(super) fn take(&mut self, reserved: &mut [u32; 12]) -> usize {
        let ch = match self.ring { SubmitRing::Classic(ch) | SubmitRing::Sksm(ch) => ch, };
        if self.n > 0 {
            self.n -= 1;
            reserved[ch] = reserved[ch].saturating_sub(1);
        }
        ch
    }
}

impl Drop for RingRoom<'_> {
    fn drop(&mut self) {
        if self.n == 0 { return; }
        match self.ring {
            SubmitRing::Classic(ch) => {
                let mut tx = self.fw.classic_tx.lock();
                tx.reserved[ch] = tx.reserved[ch].saturating_sub(self.n);
            }
            SubmitRing::Sksm(ch) => {
                let mut tx = self.fw.sksm_tx.lock();
                tx.work_reserved[ch] = tx.work_reserved[ch].saturating_sub(self.n);
            }
        }
    }
}

/// Classic TX doorbell ring order: FS (1) before TA (0) so FS barriers are armed before TA
/// starts, then Compute (2).
pub(crate) const CLASSIC_TX_RING_ORDER: [u32; 3] = [1, 0, 2];

const CLASSIC_TX_COMPUTE: usize = 2;

/// Mask of channels in `mask` at and after `failed_ch` in [`CLASSIC_TX_RING_ORDER`].
pub(crate) fn classic_tx_remaining_mask(mask: u32, failed_ch: u32) -> u32 {
    let mut rem = 0u32;
    let mut keep = false;
    for ch in CLASSIC_TX_RING_ORDER {
        if ch == failed_ch {
            keep = true;
        }
        if keep {
            rem |= mask & (1u32 << ch);
        }
    }
    rem
}

pub(crate) struct ClassicRenderTxMarks {
    enqueued: [[(u64, u64); CLASSIC_RENDER_MAX_PAIRS]; 2],
}

impl ClassicRenderTxMarks {
    pub(crate) const fn new() -> Self {
        Self { enqueued: [[(0, 0); CLASSIC_RENDER_MAX_PAIRS]; 2] }
    }

    /// Admit a Classic render TX record for `(ch, pair_id)` only when it advances the channel's
    /// monotonic submission sequence for `qinfo_va` (or opens a new queue). Returns `false` if a
    /// newer or equal sequence was already enqueued by another queue sharing the same VM render
    /// pipe, preventing an older `head` from being submitted out of order.
    pub(crate) fn admit(
        &mut self, ch: usize, pair_id: usize, qinfo_va: u64, seq: u64, new_queue: bool,
    ) -> bool {
        let Some(slot) = self.enqueued.get_mut(ch).and_then(|c| c.get_mut(pair_id)) else {
            return true;
        };
        if !new_queue && slot.0 == qinfo_va && slot.1 >= seq {
            return false;
        }
        *slot = (qinfo_va, seq);
        true
    }
}

impl Default for ClassicRenderTxMarks {
    fn default() -> Self {
        Self::new()
    }
}

/// The newest submission on each Classic compute pipe that has a TX record. Queues that share a
/// pipe can hold their records back past the pipe's lock (`DoorbellBatch`).
pub(crate) struct ClassicComputeTxMarks {
    enqueued: [u64; CLASSIC_COMP_MAX_PIPES],
}

impl ClassicComputeTxMarks {
    pub(crate) const fn new() -> Self {
        Self { enqueued: [0; CLASSIC_COMP_MAX_PIPES] }
    }

    /// Admit the TX record of submission `seq` on pipe `qid` unless a newer one, whose head
    /// covers it, is already enqueued: an older head must not follow it.
    pub(crate) fn admit(&mut self, qid: usize, seq: u64, new_queue: bool) -> bool {
        let Some(newest) = self.enqueued.get_mut(qid) else { return true; };
        if !new_queue && *newest >= seq { return false; }
        *newest = seq;
        true
    }
}

impl Default for ClassicComputeTxMarks {
    fn default() -> Self {
        Self::new()
    }
}

pub(crate) const CLASSIC_COALESCE_WINDOW_US: u64 = 28;

pub(crate) const CLASSIC_COALESCE_MAX_CMDS: u32 = 16;

pub(crate) const CLASSIC_COALESCE_MAX_ENTRIES: u32 = 240;

#[inline]
pub(crate) const fn classic_ioctl_coalesce_eligible(
    in_flight: usize,
    is_first: bool,
    init_buffer: bool,
    rt: bool,
    has_prior_barrier: bool,
    has_cross_wait: bool,
    drained: bool,
    waiter_count: u32,
) -> bool {
    in_flight >= 2
        && !is_first
        && !init_buffer
        && !rt
        && !has_prior_barrier
        && !has_cross_wait
        && !drained
        && waiter_count == 0
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum PendingClassicTx {
    Compute {
        ch: usize,
        qinfo_va: u64,
        head: u16,
        event_id: u8,
        entries: u32,
        cmds: u32,
    },
    Render {
        fs_ch: usize,
        ta_ch: usize,
        fs_qinfo_va: u64,
        fs_head: u16,
        fs_event_id: u8,
        ta_qinfo_va: u64,
        ta_head: u16,
        ta_event_id: u8,
        ta_entries: u32,
        fs_entries: u32,
        pair_id: u32,
        seq: u64,
        fs_dirty: bool,
        ta_dirty: bool,
        cmds: u32,
    },
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ClassicTxCoalesceOutcome {
    Enqueued(u32),
    EnqueuedPair(u32, u32),
    Deferred,
}

pub(crate) struct ClassicTxCoalescer {
    pub(crate) pending: Option<PendingClassicTx>,
}

impl ClassicTxCoalescer {
    pub(crate) const fn new() -> Self {
        Self { pending: None }
    }

    pub(crate) const fn should_drain_ahead(&self, ev: u32, left: usize) -> bool {
        match self.pending {
            Some(PendingClassicTx::Compute { event_id, cmds, .. }) => {
                event_id as u32 == ev && left <= (cmds as usize).saturating_add(1)
            }
            Some(PendingClassicTx::Render { fs_event_id, ta_event_id, cmds, .. }) => {
                (fs_event_id as u32 == ev || ta_event_id as u32 == ev)
                    && left <= (cmds as usize).saturating_add(1)
            }
            None => false,
        }
    }

    pub(crate) const fn can_merge_compute(
        &self, ch: usize, qinfo_va: u64, event_id: u8, entries: u32,
    ) -> bool {
        matches!(
            self.pending,
            Some(PendingClassicTx::Compute {
                ch: pch, qinfo_va: pq, event_id: pev, entries: pe, cmds, ..
            }) if pch == ch && pq == qinfo_va && pev == event_id
                && cmds < CLASSIC_COALESCE_MAX_CMDS
                && pe.saturating_add(entries) <= CLASSIC_COALESCE_MAX_ENTRIES
        )
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) const fn can_merge_render(
        &self,
        fs_ch: usize,
        ta_ch: usize,
        fs_qinfo_va: u64,
        ta_qinfo_va: u64,
        fs_event_id: u8,
        ta_event_id: u8,
        pair_id: u32,
        ta_entries: u32,
        fs_entries: u32,
    ) -> bool {
        matches!(
            self.pending,
            Some(PendingClassicTx::Render {
                fs_ch: pfc, ta_ch: ptc, fs_qinfo_va: pfq, ta_qinfo_va: ptq,
                fs_event_id: pfe, ta_event_id: pte, pair_id: pp,
                ta_entries: ptae, fs_entries: pfse, cmds, ..
            }) if pfc == fs_ch && ptc == ta_ch && pfq == fs_qinfo_va && ptq == ta_qinfo_va
                && pfe == fs_event_id && pte == ta_event_id && pp == pair_id
                && cmds < CLASSIC_COALESCE_MAX_CMDS
                && ptae.saturating_add(ta_entries) <= CLASSIC_COALESCE_MAX_ENTRIES
                && pfse.saturating_add(fs_entries) <= CLASSIC_COALESCE_MAX_ENTRIES
        )
    }

    pub(crate) fn discard_unreserve(&mut self, reserved: &mut [u32; 12]) {
        if let Some(p) = self.pending.take() {
            Self::unreserve_item(p, reserved);
        }
    }

    fn unreserve_item(p: PendingClassicTx, reserved: &mut [u32; 12]) {
        match p {
            PendingClassicTx::Compute { ch, .. } => {
                reserved[ch] = reserved[ch].saturating_sub(1);
            }
            PendingClassicTx::Render { fs_ch, ta_ch, .. } => {
                reserved[fs_ch] = reserved[fs_ch].saturating_sub(1);
                reserved[ta_ch] = reserved[ta_ch].saturating_sub(1);
            }
        }
    }
}

pub(super) struct ClassicTxState {
    pub(super) prod: [u32; 12],
    pub(super) reserved: [u32; 12],
    coalesce: ClassicTxCoalescer,
    render_tx: ClassicRenderTxMarks,
    compute_tx: ClassicComputeTxMarks,
}

#[inline(never)]
pub(super) fn alloc_classic_tx() -> Result<KBox<ClassicTxState>> {
    KBox::init(
        init!(ClassicTxState {
            prod: [0; 12],
            reserved: [0; 12],
            coalesce: ClassicTxCoalescer::new(),
            render_tx <- init!(ClassicRenderTxMarks {
                enqueued <- pin_init::init_array_from_fn(|_| [(0u64, 0u64); CLASSIC_RENDER_MAX_PAIRS]),
            }),
            compute_tx: ClassicComputeTxMarks::new(),
        }),
        GFP_KERNEL,
    )
    .map_err(Into::into)
}

pub(super) struct SksmTxState {
    pub(super) work_prod: [u32; 12],
    pub(super) work_reserved: [u32; 12],
    pub(super) work_states: [*mut FwRingState; 12],
    pub(super) work_rings: [*mut SksmWorkSlot; 12],
    pub(super) devctl_prod: u32,
    pub(super) devctl_posted: u64,
    pub(super) control_released: u64,
}

pub(crate) fn devctl_try_advance(prod: u32, cons: u32, posted: u64) -> Result<(u32, u64)> {
    let next = prod.wrapping_add(1) & 0xff;
    if next == cons & 0xff { return Err(EBUSY); }
    Ok((next, posted + 1))
}

pub(crate) fn devctl_witnessed(prod: u32, cons: u32, posted: u64) -> u64 {
    let pending = u64::from(prod.wrapping_sub(cons) & 0xff);
    posted.saturating_sub(pending)
}

pub(crate) fn devctl_fence(posted: u64) -> u64 { posted + 1 }

impl Firmware {
    pub(super) fn sksm_devctl_post(&self, asserts_power: bool, fill: impl FnOnce(&mut [u8])) -> Result<u32> {
        self.sksm_devctl_post_seq(asserts_power, fill).map(|(next, _)| next)
    }

    pub(super) fn sksm_devctl_post_seq(
        &self, asserts_power: bool, fill: impl FnOnce(&mut [u8]),
    ) -> Result<(u32, u64)> {
        self.sksm_devctl_try_post(asserts_power, |r| {
            fill(r);
            Ok(())
        })
    }

    pub(super) fn sksm_devctl_publish_ring(
        &self, asserts_power: bool, fill: impl FnOnce(&mut [u8]) -> Result,
    ) -> Result<(u32, u64, RtkGuard<'_>)> {
        if !self.is_healthy() { return Err(EIO); }
        if self.sksm_parked.load(Ordering::Acquire) { return Err(EAGAIN); }
        let Some(rtk) = self.acquire_rtk_pri() else { return Err(ENODEV); };
        let (ctrl_st, ring) = {
            let store = self.init_store.lock();
            let owned = store.as_ref().ok_or(ENODEV)?;
            (owned.data.pri_ctrl_state, owned.data.pri_devctl_ring)
        };
        if ctrl_st.is_null() || ring.is_null() { return Err(ENODEV); }
        let (next, posted) = {
            let mut tx = self.sksm_tx.lock();
            if self.sksm_parked.load(Ordering::Acquire) { return Err(EAGAIN); }
            let prod = tx.devctl_prod & 0xff;
            shim::flush_inval_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
            // SAFETY: `ctrl_st` is a valid device-lifetime `FwRingState`.
            let cons =
                unsafe { u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).consumer)) };
            let (next, posted) = devctl_try_advance(prod, cons, tx.devctl_posted)?;
            // SAFETY: `ring` has 256 0x40-byte `FwDevctlRec` slots; `prod < 256`.
            unsafe {
                let rec = ring.add(prod as usize).cast::<u8>();
                let slice =
                    core::slice::from_raw_parts_mut(rec, core::mem::size_of::<FwDevctlRec>());
                slice.fill(0);
                fill(slice)?;
                shim::clean_range(rec, core::mem::size_of::<FwDevctlRec>());
                if asserts_power { self.inc_sksm_power_assert_tally(); }
                shim::dsb_sy();
                tx.devctl_prod = next;
                tx.devctl_posted = posted;
                core::ptr::write_volatile(&raw mut (*ctrl_st).producer, next.to_le());
                shim::clean_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
            }
            (next, posted)
        };
        Ok((next, posted, rtk))
    }

    pub(super) fn sksm_devctl_try_post(
        &self, asserts_power: bool, fill: impl FnOnce(&mut [u8]) -> Result,
    ) -> Result<(u32, u64)> {
        let (next, posted, rtk) = self.sksm_devctl_publish_ring(asserts_power, fill)?;
        // SAFETY: `rtk.ptr` is kept live by `RtkGuard` until after this call returns.
        unsafe { rtkit_send(rtk.ptr, regs::EP_DOORBELL, CLASSIC_DEVCTL_DB) }?;
        Ok((next, posted))
    }

    pub(super) fn sksm_devctl_post_waiting(
        &self, asserts_power: bool, fill: impl Fn(&mut [u8]),
    ) -> Result<u32> {
        let mut polls = 0u32;
        loop {
            match self.sksm_devctl_post(asserts_power, &fill) {
                Err(e) if e == EBUSY && polls < 4000 => {
                    polls += 1;
                    fsleep(Delta::from_micros(50));
                }
                r => return r,
            }
        }
    }

    pub(crate) fn sksm_control_witnessed(&self) -> u64 { self.control_progress().0 }

    pub(super) fn control_progress(&self) -> (u64, u64) {
        let ctrl_st = self.pri_ctrl_state();
        if ctrl_st.is_null() { return (0, 0); }
        let tx = self.sksm_tx.lock();
        shim::flush_inval_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
        // SAFETY: `ctrl_st` is a valid device-lifetime `FwRingState`.
        let cons = unsafe {
            u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).consumer))
        };
        (devctl_witnessed(tx.devctl_prod, cons, tx.devctl_posted), tx.control_released)
    }

    pub(crate) fn sksm_qos_acquire_id(&self) -> Option<u8> {
        self.sksm_qos.acquire_id(self.sksm_control_witnessed())
    }

    pub(crate) fn control_fence(&self) -> u64 { devctl_fence(self.sksm_tx.lock().devctl_posted) }

    pub(crate) fn asid_pick_state(&self) -> (u64, u64) {
        let comp = {
            let pool = self.sksm_comp_graphs.lock();
            let a = self.sksm_comp_scrub_asid.load(Ordering::Acquire);
            let scrub_bit = if a != 0 && a < u64::BITS { 1u64 << a } else { 0 };
            pool.named_asids() | scrub_bit
        };
        let names = comp | self.sksm_render_graphs.lock().graphs.named_asids();
        (self.sksm_control_witnessed(), names)
    }

    pub(crate) fn sksm_qos_release_id(&self, id: u8, seen: bool) {
        self.sksm_qos.release_id(id, if seen { self.control_fence() } else { 0 });
    }

    pub(super) fn sksm_devctl_consumed(&self, next: u32) -> bool {
        let ctrl_st = self.pri_ctrl_state();
        if ctrl_st.is_null() { return false; }
        shim::flush_inval_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
        // SAFETY: `ctrl_st` is a valid device-lifetime `FwRingState`.
        let cons = unsafe {
            u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).consumer))
        };
        (cons.wrapping_sub(next) & 0xff) < 128
    }

    const CLASSIC_AHEAD_RECORDS: u32 = 128;

    pub(crate) fn reserve_room(&self, ring: SubmitRing, n: u32) -> Result<RingRoom<'_>> {
        for _ in 0..40 {
            if self.crashed.load(Ordering::Acquire) != 0 { return Err(EIO); }
            if self.try_reserve(ring, n)? {
                return Ok(RingRoom { fw: self, ring, n });
            }
            fsleep(Delta::from_micros(250));
        }
        Err(EAGAIN)
    }

    pub(crate) fn try_reserve_room(
        &self, ring: SubmitRing, n: u32,
    ) -> Result<Option<RingRoom<'_>>> {
        if self.crashed.load(Ordering::Acquire) != 0 { return Err(EIO); }
        Ok(self.try_reserve(ring, n)?.then_some(RingRoom { fw: self, ring, n }))
    }

    fn try_reserve(&self, ring: SubmitRing, n: u32) -> Result<bool> {
        match ring {
            SubmitRing::Classic(ch) => {
                let priv_cpu = load_ptr::<u8>(&self.priv_cpu_ptr);
                if ch >= 3 || priv_cpu.is_null() { return Err(ENODEV); }
                let mut tx = self.classic_tx.lock();
                // SAFETY: `0x400 + ch * 0x40` lies inside `priv_cluster`
                // (`CLASSIC_PRIV_CLUSTER_SIZE`, write-combined).
                let cons = unsafe {
                    let rp = priv_cpu.add(0x400 + ch * 0x40);
                    u32::from_le(core::ptr::read_volatile(rp.cast::<u32>())) & 0xff
                };
                let outstanding = tx.prod[ch].wrapping_sub(cons) & 0xff;
                if outstanding + tx.reserved[ch] + n > Self::CLASSIC_AHEAD_RECORDS {
                    return Ok(false);
                }
                tx.reserved[ch] += n;
                Ok(true)
            }
            SubmitRing::Sksm(ch) => {
                let mut tx = self.sksm_tx.lock();
                let st = tx.work_states.get(ch).copied().ok_or(EINVAL)?;
                if st.is_null() || tx.work_rings[ch].is_null() { return Err(ENODEV); }
                // SAFETY: `st` is a valid device-lifetime `FwRingState`, write-combined.
                let (cons, cons_b) = unsafe {
                    (
                        u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer)),
                        u32::from_le(core::ptr::read_volatile(&raw const (*st).completion)),
                    )
                };
                let prod = tx.work_prod[ch] & 0xff;
                let free = |c: u32| c.wrapping_sub(prod).wrapping_sub(1) & 0xff;
                if free(cons).min(free(cons_b)) < tx.work_reserved[ch] + n { return Ok(false); }
                tx.work_reserved[ch] += n;
                Ok(true)
            }
        }
    }

    pub(crate) fn enqueue_classic_work(
        &self, room: &mut RingRoom<'_>, qinfo_va: u64, head: u16, event_slot: u8, new_queue: bool,
    ) -> Result<u32> {
        self.enqueue_classic_work_ordered(room, qinfo_va, head, event_slot, new_queue, None)
    }

    /// Write a Classic 24-byte TX SubmitRecord without advancing the producer index.
    ///
    /// # Safety
    /// Caller guarantees `priv_cpu` covers `CLASSIC_PRIV_CLUSTER_SIZE`, `ch < 3`, and
    /// `prod < 256`.
    #[inline]
    unsafe fn write_classic_tx_rec(
        priv_cpu: *mut u8, ring_hdr: usize, ch: usize, prod: u32,
        qinfo_va: u64, head: u16, event_slot: u8, new_queue: bool,
    ) {
        let rg_off = 0x31000 + ch * 0x2000;
        let rec_off = rg_off + ring_hdr + (prod as usize) * 0x18;
        // SAFETY: offsets are inside `priv_cluster` (`CLASSIC_PRIV_CLUSTER_SIZE` bytes).
        unsafe {
            let p = priv_cpu.add(rec_off);
            let slice = core::slice::from_raw_parts_mut(p, 0x18);
            slice.fill(0);
            put_u64(slice, 0x00, shim::timer_counter());
            put_u64(slice, 0x08, qinfo_va);
            put_u32(slice, 0x10, ch as u32);
            slice[0x14..0x16].copy_from_slice(&head.to_le_bytes());
            slice[0x16] = event_slot;
            slice[0x17] = u8::from(new_queue);
        }
    }

    /// Advance a Classic TX ring producer index.
    ///
    /// # Safety
    /// Caller guarantees `priv_cpu` covers `CLASSIC_PRIV_CLUSTER_SIZE` and `ch < 3`.
    #[inline]
    unsafe fn write_classic_tx_prod(
        priv_cpu: *mut u8, ring_hdr: usize, ch: usize, next_prod: u32,
    ) {
        let st_off = 0x400 + ch * 0x40;
        let rg_off = 0x31000 + ch * 0x2000;
        // SAFETY: offsets are inside `priv_cluster` (`CLASSIC_PRIV_CLUSTER_SIZE` bytes).
        unsafe {
            let wp = if ring_hdr != 0 {
                priv_cpu.add(rg_off).cast::<u32>()
            } else {
                priv_cpu.add(st_off + 0x20).cast::<u32>()
            };
            core::ptr::write_volatile(wp, next_prod.to_le());
        }
    }

    /// Write and publish any pending coalesced Classic TX record under `classic_tx` lock.
    /// Returns the bitmask of channels whose doorbells must be rung after dropping `tx`.
    fn flush_pending_tx_locked(&self, tx: &mut ClassicTxState, priv_cpu: *mut u8, ring_hdr: usize) -> u32 {
        let Some(pending) = tx.coalesce.pending.take() else {
            return 0;
        };
        ClassicTxCoalescer::unreserve_item(pending, &mut tx.reserved);
        if priv_cpu.is_null() || !self.is_healthy() {
            return 0;
        }
        match pending {
            PendingClassicTx::Compute { ch, qinfo_va, head, event_id, .. } => {
                let prod = tx.prod[ch] & 0xff;
                let next_prod = (prod + 1) & 0xff;
                // SAFETY: offsets are inside `priv_cluster` (`CLASSIC_PRIV_CLUSTER_SIZE` bytes).
                unsafe {
                    Self::write_classic_tx_rec(
                        priv_cpu, ring_hdr, ch, prod, qinfo_va, head, event_id, false,
                    );
                    shim::dsb_sy();
                    tx.prod[ch] = next_prod;
                    Self::write_classic_tx_prod(priv_cpu, ring_hdr, ch, next_prod);
                    shim::dsb_sy();
                }
                1u32 << ch
            }
            PendingClassicTx::Render {
                fs_ch, ta_ch, fs_qinfo_va, fs_head, fs_event_id,
                ta_qinfo_va, ta_head, ta_event_id, fs_dirty, ta_dirty, ..
            } => {
                if !fs_dirty && !ta_dirty {
                    return 0;
                }
                let fs_prod = tx.prod[fs_ch] & 0xff;
                let ta_prod = tx.prod[ta_ch] & 0xff;
                let mut mask = 0u32;
                // SAFETY: offsets are inside `priv_cluster` (`CLASSIC_PRIV_CLUSTER_SIZE` bytes).
                unsafe {
                    if fs_dirty {
                        Self::write_classic_tx_rec(
                            priv_cpu, ring_hdr, fs_ch, fs_prod, fs_qinfo_va, fs_head, fs_event_id,
                            false,
                        );
                    }
                    if ta_dirty {
                        Self::write_classic_tx_rec(
                            priv_cpu, ring_hdr, ta_ch, ta_prod, ta_qinfo_va, ta_head, ta_event_id,
                            false,
                        );
                    }
                    shim::dsb_sy();
                    if fs_dirty {
                        let next_fs = (fs_prod + 1) & 0xff;
                        tx.prod[fs_ch] = next_fs;
                        Self::write_classic_tx_prod(priv_cpu, ring_hdr, fs_ch, next_fs);
                        mask |= 1u32 << fs_ch;
                    }
                    if fs_dirty && ta_dirty {
                        shim::dsb_st();
                    }
                    if ta_dirty {
                        let next_ta = (ta_prod + 1) & 0xff;
                        tx.prod[ta_ch] = next_ta;
                        Self::write_classic_tx_prod(priv_cpu, ring_hdr, ta_ch, next_ta);
                        mask |= 1u32 << ta_ch;
                    }
                    shim::dsb_sy();
                }
                mask
            }
        }
    }

    pub(super) fn dump_classic_tx_state(&self, dev: &kernel::device::Device, event_id: u32) {
        let priv_cpu = load_ptr::<u8>(&self.priv_cpu_ptr);
        let ring_hdr: usize = if self.spec.has_classic_ring_header_tx() { 8 } else { 0 };
        let qid = event_id.saturating_sub(15) as usize;
        let (prod, res, pend, comp_seq, cons, recs) = {
            let tx = self.classic_tx.lock();
            let prod = [tx.prod[0], tx.prod[1], tx.prod[2]];
            let res = [tx.reserved[0], tx.reserved[1], tx.reserved[2]];
            let pend = match tx.coalesce.pending {
                None => (0u8, 0u16, 0u8),
                Some(PendingClassicTx::Compute { head, event_id: ev, .. }) => (1u8, head, ev),
                Some(PendingClassicTx::Render { ta_head, ta_event_id: ev, .. }) => (2u8, ta_head, ev),
            };
            let comp_seq = tx.compute_tx.enqueued.get(qid).copied().unwrap_or(0);
            let mut cons = [0u32; 3];
            let mut recs = [(0u32, 0u64, 0u16, 0u8, 0u8); 6];
            if !priv_cpu.is_null() {
                for ch in 0..3usize {
                    // SAFETY: `0x400 + ch * 0x40` lies inside `priv_cluster`.
                    cons[ch] = unsafe {
                        u32::from_le(core::ptr::read_volatile(priv_cpu.add(0x400 + ch * 0x40).cast::<u32>())) & 0xff
                    };
                }
                let rg_off = 0x31000 + CLASSIC_TX_COMPUTE * 0x2000;
                for i in 0..6usize {
                    let idx = prod[CLASSIC_TX_COMPUTE].wrapping_sub((6 - i) as u32) & 0xff;
                    let rec_off = rg_off + ring_hdr + (idx as usize) * 0x18;
                    // SAFETY: offsets lie inside `priv_cluster`.
                    unsafe {
                        let p = priv_cpu.add(rec_off);
                        let qlo = u32::from_le(core::ptr::read_volatile(p.add(0x08).cast::<u32>()));
                        let qhi = u32::from_le(core::ptr::read_volatile(p.add(0x0c).cast::<u32>()));
                        let head = u16::from_le(core::ptr::read_volatile(p.add(0x14).cast::<u16>()));
                        let ev = core::ptr::read_volatile(p.add(0x16));
                        let flags = core::ptr::read_volatile(p.add(0x17));
                        recs[i] = (idx, u64::from(qlo) | (u64::from(qhi) << 32), head, ev, flags);
                    }
                }
            }
            (prod, res, pend, comp_seq, cons, recs)
        };
        dev_warn!(
            dev,
            "classic diag tx: prod=({},{},{}) cons=({},{},{}) res=({},{},{}) pend=(k={},h={},ev={}) comp_seq[{}]={} waiters={} retry={:#x}\n",
            prod[0], prod[1], prod[2], cons[0], cons[1], cons[2], res[0], res[1], res[2],
            pend.0, pend.1, pend.2, qid, comp_seq,
            self.classic_waiter_count.load(Ordering::Acquire),
            self.classic_doorbell_retry_mask.load(Ordering::Acquire),
        );
        for (idx, qva, head, ev, fl) in recs {
            dev_warn!(
                dev,
                "classic diag tx2[{}]: qinfo={:#x} head={} ev={} fl={:#x}\n",
                idx, qva, head, ev, fl,
            );
        }
    }

    pub(super) fn discard_classic_tx_coalesced(&self) {
        let mut tx = self.classic_tx.lock();
        let tx = &mut **tx;
        tx.coalesce.discard_unreserve(&mut tx.reserved);
        self.classic_doorbell_retry_mask.store(0, Ordering::Release);
    }

    fn ring_classic_tx_mask_sleeping(&self, mask: u32) -> Result {
        if mask == 0 {
            return Ok(());
        }
        let Some(rtk) = self.acquire_rtk_pri() else {
            return Err(ENODEV);
        };
        // Ring FS (1) before TA (0) so FS barriers are armed before TA starts, then Compute (2).
        for ch in CLASSIC_TX_RING_ORDER {
            if (mask & (1u32 << ch)) != 0 {
                let db_msg = CLASSIC_DOORBELL_PREFIX | u64::from(ch);
                self.send_traced_doorbell(rtk.ptr, db_msg, ch, 0)?;
            }
        }
        Ok(())
    }

    pub(super) fn run_classic_doorbell_retry(&self) {
        self.classic_doorbell_retry_active.store(true, Ordering::Release);
        loop {
            if !self.is_healthy() {
                self.classic_doorbell_retry_mask.store(0, Ordering::Release);
                self.classic_doorbell_retry_active.store(false, Ordering::Release);
                return;
            }
            let res = {
                let _guard = self.classic_doorbell_lock.lock();
                let mask = self.classic_doorbell_retry_mask.swap(0, Ordering::AcqRel);
                if mask == 0 {
                    self.classic_doorbell_retry_active.store(false, Ordering::Release);
                    None
                } else {
                    Some(self.ring_classic_tx_mask_sleeping(mask))
                }
            };
            match res {
                None => {
                    if self.classic_doorbell_retry_mask.load(Ordering::Acquire) != 0
                        && self.is_healthy()
                    {
                        self.classic_doorbell_retry_active.store(true, Ordering::Release);
                        continue;
                    }
                    return;
                }
                Some(Ok(())) => {}
                Some(Err(e)) => {
                    self.classic_doorbell_retry_active.store(false, Ordering::Release);
                    if self.is_healthy() {
                        let _ = self.classic_coalesce_err.compare_exchange(
                            0, e.to_errno(), Ordering::AcqRel, Ordering::Acquire,
                        );
                        self.fail_stop_with(e, "coalesced classic doorbell refused");
                    }
                    return;
                }
            }
        }
    }

    fn ring_classic_tx_mask(&self, mask: u32, atomic_ctx: bool) -> Result {
        if !atomic_ctx {
            if self.classic_doorbell_retry_mask.load(Ordering::Acquire) != 0
                || self.classic_doorbell_retry_active.load(Ordering::Acquire)
            {
                let _guard = self.classic_doorbell_lock.lock();
                let pending = self.classic_doorbell_retry_mask.swap(0, Ordering::AcqRel);
                return self.ring_classic_tx_mask_sleeping(mask | pending);
            }
            return self.ring_classic_tx_mask_sleeping(mask);
        }
        if mask == 0 {
            return Ok(());
        }
        if self.classic_doorbell_retry_mask.load(Ordering::Acquire) != 0
            || self.classic_doorbell_retry_active.load(Ordering::Acquire)
        {
            if self.is_healthy() {
                self.classic_doorbell_retry_mask.fetch_or(mask, Ordering::AcqRel);
                queue_work(&self.classic_doorbell_work);
            }
            return Ok(());
        }
        let Some(rtk) = self.acquire_rtk_pri() else {
            return Err(ENODEV);
        };
        // Ring FS (1) before TA (0) so FS barriers are armed before TA starts, then Compute (2).
        for ch in CLASSIC_TX_RING_ORDER {
            if (mask & (1u32 << ch)) != 0 {
                let db_msg = CLASSIC_DOORBELL_PREFIX | u64::from(ch);
                if let Err(e) = self.send_traced_doorbell_atomic(rtk.ptr, db_msg, ch, 0) {
                    if self.is_healthy() {
                        let rem = classic_tx_remaining_mask(mask, ch);
                        self.classic_doorbell_retry_mask.fetch_or(rem, Ordering::AcqRel);
                        queue_work(&self.classic_doorbell_work);
                    }
                    return Err(e);
                }
            }
        }
        Ok(())
    }

    fn take_classic_coalesce_err(&self) -> Result {
        let err = self.classic_coalesce_err.swap(0, Ordering::AcqRel);
        if err != 0 { Err(Error::from_errno(err)) } else { Ok(()) }
    }

    pub(super) fn flush_classic_tx_coalesced_ctx(&self, atomic_ctx: bool) {
        let ring_hdr: usize = if self.spec.has_classic_ring_header_tx() { 8 } else { 0 };
        let priv_cpu = load_ptr::<u8>(&self.priv_cpu_ptr);
        let mask = {
            let mut tx = self.classic_tx.lock();
            self.flush_pending_tx_locked(&mut tx, priv_cpu, ring_hdr)
        };
        let res = self.ring_classic_tx_mask(mask, atomic_ctx);
        if !atomic_ctx && res.is_err() && self.is_healthy() {
            self.published_or_lost(res, "coalesced classic doorbell refused");
        }
    }

    pub(crate) fn flush_classic_tx_coalesced(&self) {
        self.flush_classic_tx_coalesced_ctx(false);
    }

    pub(super) fn flush_classic_tx_if_event(&self, ev: u32, left: usize) {
        let ring_hdr: usize = if self.spec.has_classic_ring_header_tx() { 8 } else { 0 };
        let priv_cpu = load_ptr::<u8>(&self.priv_cpu_ptr);
        let mask = {
            let mut tx = self.classic_tx.lock();
            if !tx.coalesce.should_drain_ahead(ev, left) {
                return;
            }
            self.flush_pending_tx_locked(&mut tx, priv_cpu, ring_hdr)
        };
        let _ = self.ring_classic_tx_mask(mask, true);
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn enqueue_classic_compute_coalesce(
        &self, room: &mut RingRoom<'_>, qinfo_va: u64, head: u16, event_slot: u8, entries: u32,
        qid: u32, seq: u64,
    ) -> Result<ClassicTxCoalesceOutcome> {
        self.take_classic_coalesce_err()?;
        let ring_hdr: usize = if self.spec.has_classic_ring_header_tx() { 8 } else { 0 };
        let timer = load_ptr::<shim::HrtimerCtx>(&self.classic_coalesce_timer);
        if timer.is_null() {
            return self.enqueue_classic_work_ordered(
                room, qinfo_va, head, event_slot, false, Some((qid, seq)),
            ).map(ClassicTxCoalesceOutcome::Enqueued);
        }
        let Some(_rtk) = self.acquire_rtk_pri() else { return Err(ENODEV); };
        let priv_cpu = load_ptr::<u8>(&self.priv_cpu_ptr);
        if priv_cpu.is_null() { return Err(ENODEV); }
        self.classic_power_service(true);
        let mut flush_mask = 0u32;
        let mut need_arm = false;
        let outcome = {
            let mut tx = self.classic_tx.lock();
            let ch = room.take(&mut tx.reserved);
            if !tx.compute_tx.admit(qid as usize, seq, false) {
                flush_mask = self.flush_pending_tx_locked(&mut tx, priv_cpu, ring_hdr);
                ClassicTxCoalesceOutcome::Enqueued(ch as u32)
            } else if tx.coalesce.can_merge_compute(ch, qinfo_va, event_slot, entries) {
                if let Some(PendingClassicTx::Compute {
                    head: ph, entries: pe, cmds, ..
                }) = tx.coalesce.pending.as_mut()
                {
                    *ph = head;
                    *pe = pe.saturating_add(entries);
                    *cmds += 1;
                    if *cmds >= CLASSIC_COALESCE_MAX_CMDS
                        || self.classic_waiter_count.load(Ordering::Acquire) != 0
                    {
                        flush_mask = self.flush_pending_tx_locked(&mut tx, priv_cpu, ring_hdr);
                        ClassicTxCoalesceOutcome::Enqueued(ch as u32)
                    } else {
                        ClassicTxCoalesceOutcome::Deferred
                    }
                } else {
                    ClassicTxCoalesceOutcome::Enqueued(ch as u32)
                }
            } else {
                flush_mask = self.flush_pending_tx_locked(&mut tx, priv_cpu, ring_hdr);
                if self.is_healthy()
                    && self.classic_waiter_count.load(Ordering::Acquire) == 0
                    && entries <= CLASSIC_COALESCE_MAX_ENTRIES
                {
                    tx.reserved[ch] = tx.reserved[ch].saturating_add(1);
                    tx.coalesce.pending = Some(PendingClassicTx::Compute {
                        ch, qinfo_va, head, event_id: event_slot, entries, cmds: 1,
                    });
                    core::sync::atomic::fence(Ordering::SeqCst);
                    if self.classic_waiter_count.load(Ordering::Acquire) != 0 {
                        flush_mask |= self.flush_pending_tx_locked(&mut tx, priv_cpu, ring_hdr);
                        ClassicTxCoalesceOutcome::Enqueued(ch as u32)
                    } else {
                        need_arm = true;
                        ClassicTxCoalesceOutcome::Deferred
                    }
                } else {
                    let prod = tx.prod[ch] & 0xff;
                    let next_prod = (prod + 1) & 0xff;
                    // SAFETY: offsets are inside `priv_cluster` (`CLASSIC_PRIV_CLUSTER_SIZE`).
                    unsafe {
                        Self::write_classic_tx_rec(
                            priv_cpu, ring_hdr, ch, prod, qinfo_va, head, event_slot, false,
                        );
                        shim::dsb_sy();
                        tx.prod[ch] = next_prod;
                        Self::write_classic_tx_prod(priv_cpu, ring_hdr, ch, next_prod);
                        shim::dsb_sy();
                    }
                    ClassicTxCoalesceOutcome::Enqueued(ch as u32)
                }
            }
        };
        if flush_mask != 0 {
            let clear_bit = match outcome {
                ClassicTxCoalesceOutcome::Enqueued(ch) => 1u32 << ch,
                _ => 0,
            };
            self.ring_classic_tx_mask(flush_mask & !clear_bit, false)?;
        }
        if need_arm && !shim::hrtimer_arm(timer, CLASSIC_COALESCE_WINDOW_US * 1_000) {
            self.flush_classic_tx_coalesced();
        }
        Ok(outcome)
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn enqueue_classic_render_coalesce(
        &self, fs_room: &mut RingRoom<'_>, ta_room: &mut RingRoom<'_>,
        fs_qinfo_va: u64, fs_head: u16, fs_event_slot: u8,
        ta_qinfo_va: u64, ta_head: u16, ta_event_slot: u8,
        pair_id: u32, seq: u64, ta_entries: u32, fs_entries: u32,
    ) -> Result<ClassicTxCoalesceOutcome> {
        self.take_classic_coalesce_err()?;
        let ring_hdr: usize = if self.spec.has_classic_ring_header_tx() { 8 } else { 0 };
        let timer = load_ptr::<shim::HrtimerCtx>(&self.classic_coalesce_timer);
        if timer.is_null() {
            return self.enqueue_classic_render_pair(
                fs_room, ta_room, fs_qinfo_va, fs_head, fs_event_slot,
                ta_qinfo_va, ta_head, ta_event_slot, false, pair_id, seq,
            ).map(|(f, t)| ClassicTxCoalesceOutcome::EnqueuedPair(f, t));
        }
        let Some(_rtk) = self.acquire_rtk_pri() else { return Err(ENODEV); };
        let priv_cpu = load_ptr::<u8>(&self.priv_cpu_ptr);
        if priv_cpu.is_null() { return Err(ENODEV); }
        self.classic_power_service(true);
        let mut flush_mask = 0u32;
        let mut need_arm = false;
        let outcome = {
            let mut tx = self.classic_tx.lock();
            let fs_ch = fs_room.take(&mut tx.reserved);
            let ta_ch = ta_room.take(&mut tx.reserved);
            let fs_ok = tx.render_tx.admit(fs_ch, pair_id as usize, fs_qinfo_va, seq, false);
            let ta_ok = tx.render_tx.admit(ta_ch, pair_id as usize, ta_qinfo_va, seq, false);
            if !fs_ok && !ta_ok {
                flush_mask = self.flush_pending_tx_locked(&mut tx, priv_cpu, ring_hdr);
                ClassicTxCoalesceOutcome::EnqueuedPair(fs_ch as u32, ta_ch as u32)
            } else if tx.coalesce.can_merge_render(
                fs_ch, ta_ch, fs_qinfo_va, ta_qinfo_va, fs_event_slot, ta_event_slot,
                pair_id, ta_entries, fs_entries,
            ) {
                if let Some(PendingClassicTx::Render {
                    fs_head: pfh, ta_head: pth, seq: pseq,
                    ta_entries: ptae, fs_entries: pfse,
                    fs_dirty, ta_dirty, cmds, ..
                }) = tx.coalesce.pending.as_mut()
                {
                    *pfh = fs_head;
                    *pth = ta_head;
                    *pseq = seq;
                    *ptae = ptae.saturating_add(ta_entries);
                    *pfse = pfse.saturating_add(fs_entries);
                    *fs_dirty |= fs_ok;
                    *ta_dirty |= ta_ok;
                    *cmds += 1;
                    if *cmds >= CLASSIC_COALESCE_MAX_CMDS
                        || self.classic_waiter_count.load(Ordering::Acquire) != 0
                    {
                        flush_mask = self.flush_pending_tx_locked(&mut tx, priv_cpu, ring_hdr);
                        ClassicTxCoalesceOutcome::EnqueuedPair(fs_ch as u32, ta_ch as u32)
                    } else {
                        ClassicTxCoalesceOutcome::Deferred
                    }
                } else {
                    ClassicTxCoalesceOutcome::EnqueuedPair(fs_ch as u32, ta_ch as u32)
                }
            } else {
                flush_mask = self.flush_pending_tx_locked(&mut tx, priv_cpu, ring_hdr);
                if self.is_healthy()
                    && self.classic_waiter_count.load(Ordering::Acquire) == 0
                    && ta_entries <= CLASSIC_COALESCE_MAX_ENTRIES
                    && fs_entries <= CLASSIC_COALESCE_MAX_ENTRIES
                {
                    tx.reserved[fs_ch] = tx.reserved[fs_ch].saturating_add(1);
                    tx.reserved[ta_ch] = tx.reserved[ta_ch].saturating_add(1);
                    tx.coalesce.pending = Some(PendingClassicTx::Render {
                        fs_ch, ta_ch, fs_qinfo_va, fs_head, fs_event_id: fs_event_slot,
                        ta_qinfo_va, ta_head, ta_event_id: ta_event_slot,
                        ta_entries, fs_entries, pair_id, seq,
                        fs_dirty: fs_ok, ta_dirty: ta_ok, cmds: 1,
                    });
                    core::sync::atomic::fence(Ordering::SeqCst);
                    if self.classic_waiter_count.load(Ordering::Acquire) != 0 {
                        flush_mask |= self.flush_pending_tx_locked(&mut tx, priv_cpu, ring_hdr);
                        ClassicTxCoalesceOutcome::EnqueuedPair(fs_ch as u32, ta_ch as u32)
                    } else {
                        need_arm = true;
                        ClassicTxCoalesceOutcome::Deferred
                    }
                } else {
                    let fs_prod = tx.prod[fs_ch] & 0xff;
                    let ta_prod = tx.prod[ta_ch] & 0xff;
                    // SAFETY: offsets are inside `priv_cluster` (`CLASSIC_PRIV_CLUSTER_SIZE`).
                    unsafe {
                        if fs_ok {
                            Self::write_classic_tx_rec(
                                priv_cpu, ring_hdr, fs_ch, fs_prod, fs_qinfo_va, fs_head,
                                fs_event_slot, false,
                            );
                        }
                        if ta_ok {
                            Self::write_classic_tx_rec(
                                priv_cpu, ring_hdr, ta_ch, ta_prod, ta_qinfo_va, ta_head,
                                ta_event_slot, false,
                            );
                        }
                        shim::dsb_sy();
                        if fs_ok {
                            let next_fs = (fs_prod + 1) & 0xff;
                            tx.prod[fs_ch] = next_fs;
                            Self::write_classic_tx_prod(priv_cpu, ring_hdr, fs_ch, next_fs);
                        }
                        if fs_ok && ta_ok {
                            shim::dsb_st();
                        }
                        if ta_ok {
                            let next_ta = (ta_prod + 1) & 0xff;
                            tx.prod[ta_ch] = next_ta;
                            Self::write_classic_tx_prod(priv_cpu, ring_hdr, ta_ch, next_ta);
                        }
                        shim::dsb_sy();
                    }
                    ClassicTxCoalesceOutcome::EnqueuedPair(fs_ch as u32, ta_ch as u32)
                }
            }
        };
        if flush_mask != 0 {
            let clear_mask = match outcome {
                ClassicTxCoalesceOutcome::EnqueuedPair(f, t) => (1u32 << f) | (1u32 << t),
                _ => 0,
            };
            self.ring_classic_tx_mask(flush_mask & !clear_mask, false)?;
        }
        if need_arm && !shim::hrtimer_arm(timer, CLASSIC_COALESCE_WINDOW_US * 1_000) {
            self.flush_classic_tx_coalesced();
        }
        Ok(outcome)
    }

    /// `order` is the render pair, or on the compute channel the pipe, and its submission count.
    pub(crate) fn enqueue_classic_work_ordered(
        &self, room: &mut RingRoom<'_>, qinfo_va: u64, head: u16, event_slot: u8, new_queue: bool,
        order: Option<(u32, u64)>,
    ) -> Result<u32> {
        self.take_classic_coalesce_err()?;
        let ring_hdr: usize = if self.spec.has_classic_ring_header_tx() { 8 } else { 0 };
        let Some(_rtk) = self.acquire_rtk_pri() else { return Err(ENODEV); };
        let priv_cpu = load_ptr::<u8>(&self.priv_cpu_ptr);
        if priv_cpu.is_null() { return Err(ENODEV); }
        self.classic_power_service(true);
        let (ch, flush_mask) = {
            let mut tx = self.classic_tx.lock();
            let flush_mask = self.flush_pending_tx_locked(&mut tx, priv_cpu, ring_hdr);
            let ch = room.take(&mut tx.reserved);
            if let Some((unit, seq)) = order {
                let newest = if ch == CLASSIC_TX_COMPUTE {
                    tx.compute_tx.admit(unit as usize, seq, new_queue)
                } else {
                    tx.render_tx.admit(ch, unit as usize, qinfo_va, seq, new_queue)
                };
                if !newest {
                    drop(tx);
                    self.ring_classic_tx_mask(flush_mask, false)?;
                    return Ok(ch as u32);
                }
            }
            let prod = tx.prod[ch] & 0xff;
            let next_prod = (prod + 1) & 0xff;
            // SAFETY: offsets are inside `priv_cluster` (`CLASSIC_PRIV_CLUSTER_SIZE` bytes).
            unsafe {
                Self::write_classic_tx_rec(
                    priv_cpu, ring_hdr, ch, prod, qinfo_va, head, event_slot, new_queue,
                );
                // Full-system barrier orders prior QSTATE writes and the TX SubmitRecord before prod.
                shim::dsb_sy();
                tx.prod[ch] = next_prod;
                Self::write_classic_tx_prod(priv_cpu, ring_hdr, ch, next_prod);
                shim::dsb_sy();
            }
            (ch as u32, flush_mask)
        };
        let extra = flush_mask & !(1u32 << ch);
        self.ring_classic_tx_mask(extra, false)?;
        Ok(ch)
    }

    /// Enqueue a Classic render FS+TA pair under one RTKit guard, one power-service check, and
    /// one `classic_tx` lock while preserving strict FS-before-TA ordering and monotonic TX
    /// SubmitRecords.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn enqueue_classic_render_pair(
        &self, fs_room: &mut RingRoom<'_>, ta_room: &mut RingRoom<'_>,
        fs_qinfo_va: u64, fs_head: u16, fs_event_slot: u8,
        ta_qinfo_va: u64, ta_head: u16, ta_event_slot: u8,
        new_queue: bool, pair_id: u32, seq: u64,
    ) -> Result<(u32, u32)> {
        self.take_classic_coalesce_err()?;
        let ring_hdr: usize = if self.spec.has_classic_ring_header_tx() { 8 } else { 0 };
        let Some(_rtk) = self.acquire_rtk_pri() else { return Err(ENODEV); };
        let priv_cpu = load_ptr::<u8>(&self.priv_cpu_ptr);
        if priv_cpu.is_null() { return Err(ENODEV); }
        self.classic_power_service(true);
        let (fs_ch, ta_ch, flush_mask) = {
            let mut tx = self.classic_tx.lock();
            let flush_mask = self.flush_pending_tx_locked(&mut tx, priv_cpu, ring_hdr);
            let fs_ch = fs_room.take(&mut tx.reserved);
            let ta_ch = ta_room.take(&mut tx.reserved);
            let fs_ok = tx.render_tx.admit(fs_ch, pair_id as usize, fs_qinfo_va, seq, new_queue);
            let ta_ok = tx.render_tx.admit(ta_ch, pair_id as usize, ta_qinfo_va, seq, new_queue);
            if !fs_ok && !ta_ok {
                drop(tx);
                self.ring_classic_tx_mask(flush_mask, false)?;
                return Ok((fs_ch as u32, ta_ch as u32));
            }
            let fs_prod = tx.prod[fs_ch] & 0xff;
            let ta_prod = tx.prod[ta_ch] & 0xff;
            // SAFETY: offsets are inside `priv_cluster` (`CLASSIC_PRIV_CLUSTER_SIZE` bytes).
            unsafe {
                if fs_ok {
                    Self::write_classic_tx_rec(
                        priv_cpu, ring_hdr, fs_ch, fs_prod, fs_qinfo_va, fs_head, fs_event_slot,
                        new_queue,
                    );
                }
                if ta_ok {
                    Self::write_classic_tx_rec(
                        priv_cpu, ring_hdr, ta_ch, ta_prod, ta_qinfo_va, ta_head, ta_event_slot,
                        new_queue,
                    );
                }
                // Full-system barrier orders prior QSTATE stores and both SubmitRecords before prod.
                shim::dsb_sy();
                if fs_ok {
                    let next_fs = (fs_prod + 1) & 0xff;
                    tx.prod[fs_ch] = next_fs;
                    Self::write_classic_tx_prod(priv_cpu, ring_hdr, fs_ch, next_fs);
                }
                if fs_ok && ta_ok {
                    // Pure WC store-to-store ordering keeps FS visible strictly before TA.
                    shim::dsb_st();
                }
                if ta_ok {
                    let next_ta = (ta_prod + 1) & 0xff;
                    tx.prod[ta_ch] = next_ta;
                    Self::write_classic_tx_prod(priv_cpu, ring_hdr, ta_ch, next_ta);
                }
                shim::dsb_sy();
            }
            (fs_ch as u32, ta_ch as u32, flush_mask)
        };
        let extra = flush_mask & !((1u32 << fs_ch) | (1u32 << ta_ch));
        self.ring_classic_tx_mask(extra, false)?;
        Ok((fs_ch, ta_ch))
    }

    pub(crate) fn ring_classic_doorbell(&self, ch: u32) -> Result {
        if self.classic_doorbell_retry_mask.load(Ordering::Acquire) != 0
            || self.classic_doorbell_retry_active.load(Ordering::Acquire)
        {
            return self.ring_classic_tx_mask(1u32 << ch, false);
        }
        let Some(rtk) = self.acquire_rtk_pri() else { return Err(ENODEV); };
        let db_msg = CLASSIC_DOORBELL_PREFIX | u64::from(ch);
        self.send_traced_doorbell(rtk.ptr, db_msg, ch, 0)
    }

    pub(crate) fn submit_classic_work(
        &self, room: &mut RingRoom<'_>, qinfo_va: u64, head: u16, event_slot: u8, new_queue: bool,
    ) -> Result {
        let ch = self.enqueue_classic_work(room, qinfo_va, head, event_slot, new_queue)?;
        self.ring_classic_doorbell(ch)
    }

    fn send_traced_doorbell(
        &self, rtk: *mut bindings::apple_rtkit, msg: u64, dm: u32, prio: u8,
    ) -> Result {
        shim::trace_doorbell(0, dm, prio, 0);
        // SAFETY: `rtk` is kept live by caller's `RtkGuard`.
        let rc = unsafe { rtkit_send_raw(rtk, regs::EP_DOORBELL, msg) };
        shim::trace_doorbell(1, dm, prio, rc);
        to_result(rc)
    }

    fn send_traced_doorbell_atomic(
        &self, rtk: *mut bindings::apple_rtkit, msg: u64, dm: u32, prio: u8,
    ) -> Result {
        shim::trace_doorbell(0, dm, prio, 0);
        // SAFETY: `rtk` is kept live by caller's `RtkGuard`.
        let rc = unsafe { rtkit_send_raw_atomic(rtk, regs::EP_DOORBELL, msg) };
        shim::trace_doorbell(1, dm, prio, rc);
        to_result(rc)
    }

    pub(crate) fn published_or_lost(&self, r: Result, what: &str) {
        if r.is_err() { self.fail_stop(what); }
    }

    pub(crate) fn activate_sksm_compute(&self) {
        if self.spec.is_m5_family() { return; }
        let _ = self.sksm_compute_active.swap(true, Ordering::AcqRel);
    }

    pub(crate) fn sksm_install_page_pool_g17p(
        &self, slot: u32, page_list_gva: u64, blocks: usize, preserve_word3: bool,
    ) {
        let pp_cpu = load_ptr::<u8>(&self.sksm_pp_cpu);
        let off = (slot as usize) * 0x20;
        if pp_cpu.is_null() || off + 0x20 > PAGE_SIZE { return; }
        // SAFETY: `off + 0x20 <= PAGE_SIZE` inside `page_pool_desc`.
        unsafe {
            let p = core::slice::from_raw_parts_mut(pp_cpu.add(off), 0x20);
            encode_g17p_page_pool_desc(p, page_list_gva, blocks, preserve_word3);
        }
        // SAFETY: aligned cache clean.
        unsafe { shim::clean_range(pp_cpu.add(off & !63), 64) };
    }

    pub(crate) fn read_g17p_page_pool_desc(&self, slot: u32) -> Option<[u64; 4]> {
        let pp_cpu = load_ptr::<u8>(&self.sksm_pp_cpu);
        let off = (slot as usize) * 0x20;
        if pp_cpu.is_null() || off + 0x20 > PAGE_SIZE { return None; }
        // SAFETY: `off + 0x20 <= PAGE_SIZE` inside `page_pool_desc`; aligned 64-byte invalidate.
        unsafe {
            shim::flush_inval_range(pp_cpu.add(off & !63), 64);
            let p = pp_cpu.add(off);
            Some([
                rd_u64(p), rd_u64(p.add(0x08)), rd_u64(p.add(0x10)), rd_u64(p.add(0x18)),
            ])
        }
    }

    pub(crate) fn note_vacated_pool(
        &self, asid: u32, fl_slot: u32, fl_gen: u64, gva: u64, bytes: u64, kind: VacatedPoolKind,
    ) {
        if self.spec.is_m5_family() || bytes == 0 { return; }
        let rec = VacatedPoolRecord {
            gva,
            bytes,
            fl_gen,
            at_ns: shim::timer_ns(),
            asid,
            fl_slot: fl_slot.min(u32::from(u16::MAX)) as u16,
            kind,
        };
        self.vacated_pools.lock().push(rec);
    }

    pub(crate) fn copy_vacated_pools(&self, out: &mut [VacatedPoolRecord]) -> usize {
        self.vacated_pools.lock().snapshot_newest(out)
    }

    pub(crate) fn sksm_install_page_pool_m5(&self, slot: u32, row: &[u8; 0x40]) {
        let pp_cpu = load_ptr::<u8>(&self.sksm_pp_cpu);
        let stride = if self.spec.is_j813_forms() { 0x20usize } else { 0x40usize };
        let copy_len = if self.spec.is_g17p_silicon() { 0x18usize } else { stride };
        let off = (slot as usize) * stride;
        if pp_cpu.is_null() || off + stride > PAGE_SIZE { return; }
        // SAFETY: `off + copy_len <= off + stride <= PAGE_SIZE` inside `page_pool_desc`.
        unsafe { core::ptr::copy_nonoverlapping(row.as_ptr(), pp_cpu.add(off), copy_len); }
        // SAFETY: aligned cache clean.
        unsafe { shim::clean_range(pp_cpu.add(off & !63), 64) };
    }

    pub(crate) fn sksm_install_page_pool_g18(&self, slot: u32, desc: &[u64; 16]) {
        let pp_cpu = load_ptr::<u8>(&self.sksm_pp_cpu);
        let stride = crate::hal400::UMA_DESC_BYTES;
        let off = (slot as usize) * stride;
        if pp_cpu.is_null() || off + stride > 0x8000 { return; }
        // SAFETY: `off + 0x80 <= 0x8000` inside HAL400 `page_pool_desc`.
        unsafe {
            let p = core::slice::from_raw_parts_mut(pp_cpu.add(off), stride);
            for (i, &w) in desc.iter().enumerate() {
                put_u64(p, i * 8, w);
            }
            shim::clean_range(pp_cpu.add(off), stride);
        }
    }

    #[inline]
    pub(crate) fn g18_sma_masks(&self) -> [u64; 4] { self.g18_sma_masks }

    #[inline]
    pub(crate) fn g18_dir_lanes(&self) -> u32 { self.g18_dir_lanes }

    #[inline]
    pub(crate) fn g18_cores_per_cluster(&self) -> u32 { self.g18_cores_per_cluster }

    pub(crate) fn sksm_qos_publish(
        &self, slot: &StampSlot, stamp: u64, owners: &[QosOwner], scheduler_va: u64, qos_class: u8,
        qos_share: u32,
    ) {
        if self.sksm_qos.publish(owners, scheduler_va, qos_class, qos_share)
            && !slot.set_qos(stamp, &self.sksm_qos, owners) { self.sksm_qos.complete(owners); }
    }

    /// # Safety
    /// Caller holds `sksm_tx`, `sgx_base` is non-null and `sgx_size >= SGX_G17_GATING_CTRL + 4`.
    #[inline(always)]
    unsafe fn hold_m5_gating_locked(&self, persist: bool) -> bool {
        let already = self.m5_gating_held.load(Ordering::Acquire);
        if !already {
            // SAFETY: caller guarantees SGX bounds.
            unsafe {
                let p = self.sgx_base.add(regs::SGX_G17_GATING_CTRL).cast::<u32>();
                let g0 = core::ptr::read_volatile(p);
                core::ptr::write_volatile(p, g0 | 0x4);
                let _ = core::ptr::read_volatile(p);
            }
            if persist {
                self.m5_last_busy.store(shim::timer_counter(), Ordering::Relaxed);
                self.m5_gating_held.store(true, Ordering::Release);
                self.debugfs_state.set_gating_held(true);
            }
        }
        already
    }

    /// # Safety
    /// Caller holds `sksm_tx`, `sgx_base` is non-null and covers KSM mailbox offsets (`0x4098`).
    #[inline(always)]
    unsafe fn m5_ksm_advance_locked(&self, qid: u32) {
        let tag = 0x0020_0800_0002_1008u64 | (u64::from(qid) << 44);
        // SAFETY: caller guarantees SGX bounds.
        unsafe {
            core::ptr::write_volatile(self.sgx_base.add(0x4090).cast::<u64>(), tag + 0x10);
            core::ptr::write_volatile(self.sgx_base.add(0x4098).cast::<u64>(), 1);
        }
    }

    /// Publish an M5 compute work-ring slot and its KSM host-port configure/advance under a
    /// single `sksm_tx` lock so KSM MMIO always completes before the work-ring producer pointer
    /// becomes visible to firmware or sibling queues.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn submit_sksm_m5_compute_and_work(
        &self,
        room: &mut RingRoom<'_>,
        queue_va: u64,
        qid: u32,
        items_end: u16,
        first: bool,
        ring_low_va: u64,
        prio: u8,
        configure: bool,
        advance: bool,
    ) -> Result {
        let do_ksm = !self.spec.is_j813_forms() && (configure || advance);
        if do_ksm
            && (qid >= 128
                || self.sgx_base.is_null()
                || self.sgx_size <= (regs::SGX_G17_GATING_CTRL + 4) as u64)
        {
            return Err(EINVAL);
        }
        let newly_held = {
            let mut tx = self.sksm_tx.lock();
            let ch = room.take(&mut tx.work_reserved);
            let prod = tx.work_prod[ch] & 0xff;
            let next = (prod + 1) & 0xff;
            let st = tx.work_states[ch];
            // SAFETY: `try_reserve` checked the ring; `prod < 256` and `st` is device-lifetime.
            unsafe {
                Self::write_work_slot(
                    tx.work_rings[ch], prod, queue_va, (ch % 3) as u32, qid, items_end, first,
                );
            }
            // Complete prior descriptor, item-ring, QoS, and WC work-slot stores before KSM
            // MMIO (or `work_states.producer` when KSM MMIO is skipped).
            shim::dsb_sy();
            let newly_held = if do_ksm {
                let tag = 0x0020_0800_0002_1008u64 | (u64::from(qid) << 44);
                let payload =
                    (3u64 << 60) | (ring_low_va & 0x0000_07ff_ffff_ffe0) | ksm_prio_term(prio);
                let (low, high) = qid_mask(qid);
                // SAFETY: `sgx_base`/`sgx_size` bounds checked above; `sksm_tx` is held.
                unsafe {
                    let wr64 = |off: usize, val: u64| {
                        core::ptr::write_volatile(self.sgx_base.add(off).cast::<u64>(), val);
                    };
                    let already_held = self.hold_m5_gating_locked(false);
                    if configure {
                        wr64(0x21080, high);
                        wr64(0x21078, low);
                        wr64(0x4090, tag);
                        wr64(0x4098, payload);
                        wr64(0x21070, high);
                        wr64(0x21068, low);
                    }
                    if advance {
                        self.m5_ksm_advance_locked(qid);
                        if !already_held {
                            self.m5_last_busy.store(shim::timer_counter(), Ordering::Relaxed);
                            self.m5_gating_held.store(true, Ordering::Release);
                            self.debugfs_state.set_gating_held(true);
                        }
                    }
                    shim::dsb_sy();
                    if !advance && !already_held {
                        self.sgx_rmw32(regs::SGX_G17_GATING_CTRL, 0x4, 0, true);
                        shim::dsb_sy();
                    }
                    advance && !already_held
                }
            } else {
                false
            };
            tx.work_prod[ch] = next;
            // SAFETY: `st` is the ring's valid device-lifetime `FwRingState`.
            unsafe { core::ptr::write_volatile(&raw mut (*st).producer, next.to_le()); }
            // Order the Normal-NC `producer` store before the mailbox doorbell.
            shim::dsb_st();
            newly_held
        };
        self.arm_m5_gating_idle_if_needed(newly_held);
        Ok(())
    }

    /// # Safety
    /// `ring` is a live 256-slot SKSM work ring and `prod < 256`.
    #[allow(clippy::too_many_arguments)]
    unsafe fn write_work_slot(
        ring: *mut SksmWorkSlot, prod: u32, queue_va: u64, dm: u32, qid: u32, items_end: u16,
        first: bool,
    ) {
        // SAFETY: as the caller guarantees.
        unsafe {
            let slot = ring.add(prod as usize);
            core::ptr::write_volatile(&raw mut (*slot).unk_00, 0);
            core::ptr::write_volatile(&raw mut (*slot).queue_va, queue_va.to_le());
            core::ptr::write_volatile(&raw mut (*slot).data_master, dm.to_le());
            core::ptr::write_volatile(&raw mut (*slot).items_end, items_end.to_le());
            core::ptr::write_volatile(&raw mut (*slot).qid, qid as u8);
            core::ptr::write_volatile(&raw mut (*slot).first, u8::from(first));
        }
    }

    fn publish_work_prod(tx: &mut SksmTxState, ch: usize, next: u32) {
        let st = tx.work_states[ch];
        tx.work_prod[ch] = next;
        shim::dsb_sy();
        // SAFETY: `st` is the ring's valid device-lifetime `FwRingState` (`try_reserve`).
        unsafe { core::ptr::write_volatile(&raw mut (*st).producer, next.to_le()); }
        shim::dsb_st();
    }

    pub(crate) fn submit_sksm_work_slot(
        &self, room: &mut RingRoom<'_>, queue_va: u64, qid: u32, items_end: u16, first: bool,
    ) {
        let mut tx = self.sksm_tx.lock();
        let ch = room.take(&mut tx.work_reserved);
        let prod = tx.work_prod[ch] & 0xff;
        // SAFETY: `try_reserve` checked the ring; `prod < 256`.
        unsafe {
            Self::write_work_slot(
                tx.work_rings[ch], prod, queue_va, (ch % 3) as u32, qid, items_end, first,
            );
        }
        Self::publish_work_prod(&mut tx, ch, (prod + 1) & 0xff);
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn submit_sksm_work_pair_g17p(
        &self, fs_room: &mut RingRoom<'_>, ta_room: &mut RingRoom<'_>, fs_qva: u64, fs_qid: u32,
        fs_end: u16, ta_qva: u64, ta_qid: u32, ta_end: u16, first: bool,
    ) {
        let mut tx = self.sksm_tx.lock();
        let ch_fs = fs_room.take(&mut tx.work_reserved);
        let ch_ta = ta_room.take(&mut tx.work_reserved);
        let p_fs = tx.work_prod[ch_fs] & 0xff;
        let p_ta = tx.work_prod[ch_ta] & 0xff;
        let next_fs = (p_fs + 1) & 0xff;
        let next_ta = (p_ta + 1) & 0xff;
        let st_fs = tx.work_states[ch_fs];
        let st_ta = tx.work_states[ch_ta];
        // SAFETY: `try_reserve` checked both rings; `p_fs, p_ta < 256` and `work_states` are live.
        unsafe {
            Self::write_work_slot(tx.work_rings[ch_fs], p_fs, fs_qva, 1, fs_qid, fs_end, first);
            Self::write_work_slot(tx.work_rings[ch_ta], p_ta, ta_qva, 0, ta_qid, ta_end, first);
            tx.work_prod[ch_fs] = next_fs;
            tx.work_prod[ch_ta] = next_ta;
            // Full-system store barrier orders both work slots (and prior item-ring / producer
            // stores) before either work-ring producer pointer becomes visible to ASC/AGX.
            shim::dsb_st();
            core::ptr::write_volatile(&raw mut (*st_fs).producer, next_fs.to_le());
            core::ptr::write_volatile(&raw mut (*st_ta).producer, next_ta.to_le());
            // Full-system store barrier orders both producer pointers before the mailbox doorbell.
            shim::dsb_st();
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn submit_sksm_work_pair_m5(
        &self, room: &mut RingRoom<'_>, fs_qva: u64, fs_qid: u32, fs_end: u16, ta_qva: u64,
        ta_qid: u32, ta_end: u16, first: bool,
    ) {
        let mut tx = self.sksm_tx.lock();
        let ch = room.take(&mut tx.work_reserved);
        let _ = room.take(&mut tx.work_reserved);
        let p0 = tx.work_prod[ch] & 0xff;
        let p1 = (p0 + 1) & 0xff;
        // SAFETY: `try_reserve` checked the ring; `p0, p1 < 256`.
        unsafe {
            Self::write_work_slot(tx.work_rings[ch], p0, fs_qva, 2, fs_qid, fs_end, first);
            Self::write_work_slot(tx.work_rings[ch], p1, ta_qva, 2, ta_qid, ta_end, first);
        }
        Self::publish_work_prod(&mut tx, ch, (p0 + 2) & 0xff);
    }

    pub(crate) fn sksm_register_ksm_queue_mailbox(
        &self, qid: u32, kick_gva: u64, dm: u64, prio: u8,
    ) -> Result {
        if qid >= MAX_QIDS || prio >= 4 || dm > 2 || (kick_gva & !KSM_SLOT_ADDRESS_MASK) != 0 {
            return Err(EINVAL);
        }
        if self.sgx_base.is_null() || self.sgx_size < (regs::KSM_RUN_CLEAR + 16) as u64 {
            return Err(ENODEV);
        }
        let descriptor = ksm_slot_descriptor(kick_gva, dm, prio);
        let _tx = self.sksm_tx.lock();
        // SAFETY: `sgx_base` is non-null and `sgx_size >= KSM_RUN_CLEAR + 16` covers all
        // KSM mailbox/select/running/run-set/run-clear 64-bit registers (`<= 0x21088`).
        let read64 = |off: usize| unsafe {
            u64::from_le(core::ptr::read_volatile(self.sgx_base.add(off).cast::<u64>()))
        };
        // SAFETY: same bounds check as `read64`.
        let write64 = |off: usize, val: u64| unsafe {
            core::ptr::write_volatile(self.sgx_base.add(off).cast::<u64>(), val.to_le());
        };
        if let Err(readback) = ksm_program_slot_descriptor(
            qid, descriptor, read64, write64, shim::dsb_sy, || udelay(Delta::from_micros(1)),
        ) {
            if let Some(dev) = self.dev() {
                dev_err!(
                    dev, "KSM queue {} slot descriptor {:#x} did not take (reads {:#x})\n",
                    qid, descriptor, readback,
                );
            }
            return Err(EIO);
        }
        Ok(())
    }

    pub(crate) fn ring_sksm_mailbox_doorbell(&self, dm: u32, prio: u8) -> Result {
        self.sksm_clpc_busy_publish();
        let rtk = self.acquire_rtk_pri().ok_or(ENODEV)?;
        let msg = (0x83u64 << 48) | u64::from(dm) | (u64::from(prio) << 2);
        self.send_traced_doorbell(rtk.ptr, msg, dm, prio)
    }

    #[inline]
    pub(crate) fn sgx_render_hw_ids(&self) -> (u32, u32) {
        (self.sgx_2104.load(Ordering::Relaxed), self.sgx_210c.load(Ordering::Relaxed))
    }

    /// The page count in the parameter buffer descriptor of `pb_slot`.
    pub(crate) fn sksm_pb_desc_pages(&self, pb_slot: u32) -> u32 {
        let pb_cpu = load_ptr::<u8>(&self.sksm_pb_cpu);
        let off = (pb_slot as usize) * 0x10;
        if pb_cpu.is_null() || off + 0x10 > PAGE_SIZE { return 0; }
        // SAFETY: `off + 0x10 <= PAGE_SIZE` inside `pb_desc`.
        unsafe {
            shim::flush_inval_range(pb_cpu.add(off & !63), 64);
            rd_u32(pb_cpu.add(off + 4)) & 0x003f_ffff
        }
    }

    pub(crate) fn sksm_install_pb_desc(&self, pb_slot: u32, page_list_client: u64, pages: u32) {
        let pb_cpu = load_ptr::<u8>(&self.sksm_pb_cpu);
        let off = (pb_slot as usize) * 0x10;
        if pb_cpu.is_null() || off + 0x10 > PAGE_SIZE { return; }
        // SAFETY: `off + 0x10 <= PAGE_SIZE` inside `pb_desc`.
        unsafe {
            shim::flush_inval_range(pb_cpu.add(off & !63), 64);
            let p = pb_cpu.add(off);
            let prev: [u32; 4] = core::array::from_fn(|i| rd_u32(p.add(i * 4)));
            let next = Self::sksm_pb_row(prev, page_list_client, pages);
            for (i, &w) in next.iter().enumerate() { wr_u32(p.add(i * 4), w); }
            shim::clean_range(pb_cpu.add(off & !63), 64);
        }
    }

    /// The parameter-buffer row for a page list, with the bits of `prev` that stay.
    pub(crate) const fn sksm_pb_row(
        prev: [u32; 4], page_list_client: u64, pages: u32,
    ) -> [u32; 4] {
        const COUNT: u32 = 0x003f_ffff;
        let bias = if (page_list_client & (1u64 << 42)) == 0 { 0x70_0000_0000u64 } else { 0 };
        let seg = (page_list_client.wrapping_add(bias) & 0x70_0000_0000)
            | ((page_list_client >> 3) & 0x80_0000_0000);
        [
            (((page_list_client >> 4) as u32) & !7) | (prev[0] & 6),
            (((seg >> 8) as u32) & 0xf000_0000) | (prev[1] & 0x0fc0_0000) | (pages & COUNT),
            prev[2] & !COUNT, prev[3] & !(COUNT | 0x8000_0000),
        ]
    }

    pub(crate) fn sksm_register_render_pair_g17p(
        &self, fs_qid: u32, fs_kick_gva: u64, ta_qid: u32, ta_kick_gva: u64, prio: u8,
    ) {
        if self.sgx_base.is_null() || self.sgx_size <= 0xe01004 { return; }
        let term = ksm_prio_term(prio);
        let _tx = self.sksm_tx.lock();
        for (qid, va, dm) in [(fs_qid, fs_kick_gva, 1u64), (ta_qid, ta_kick_gva, 0u64)] {
            let tag = 0x0000_0400_0002_1008u64 | (u64::from(qid) << 43);
            let payload = ((dm + 1) << 60) | (va & 0x0000_07ff_ffff_ffe0) | term;
            let (low, high) = qid_mask(qid);
            // SAFETY: bounds checked above (`sgx_size > 0xe01004`).
            unsafe {
                core::ptr::write_volatile(self.sgx_base.add(0x4090).cast::<u64>(), tag);
                core::ptr::write_volatile(self.sgx_base.add(0x4098).cast::<u64>(), payload);
                core::ptr::write_volatile(self.sgx_base.add(0x21070).cast::<u64>(), high);
                core::ptr::write_volatile(self.sgx_base.add(0x21068).cast::<u64>(), low);
            }
        }
        shim::dsb_sy();
    }

    /// Publish an M5 render work-ring pair and advance the KSM host ports under a single
    /// `sksm_tx` lock so KSM MMIO always completes before the work-ring producer pointer
    /// becomes visible to firmware or sibling queues.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn submit_sksm_m5_render_pair_and_work(
        &self,
        room: &mut RingRoom<'_>,
        fs_qva: u64,
        fs_qid: u32,
        fs_end: u16,
        fs_kick_gva: u64,
        ta_qva: u64,
        ta_qid: u32,
        ta_end: u16,
        ta_kick_gva: u64,
        prio: u8,
        configure: bool,
        invalidate: bool,
        first: bool,
    ) {
        let do_ksm = !self.spec.is_j813_forms()
            && !self.sgx_base.is_null()
            && self.sgx_size > (regs::SGX_G17_GATING_CTRL + 4) as u64;
        let term = ksm_prio_term(prio);
        let newly_held = {
            let mut tx = self.sksm_tx.lock();
            let ch = room.take(&mut tx.work_reserved);
            let _ = room.take(&mut tx.work_reserved);
            let p0 = tx.work_prod[ch] & 0xff;
            let p1 = (p0 + 1) & 0xff;
            let next = (p0 + 2) & 0xff;
            let st = tx.work_states[ch];
            // SAFETY: `try_reserve` checked the ring; `p0, p1 < 256` and `st` is device-lifetime.
            unsafe {
                Self::write_work_slot(tx.work_rings[ch], p0, fs_qva, 2, fs_qid, fs_end, first);
                Self::write_work_slot(tx.work_rings[ch], p1, ta_qva, 2, ta_qid, ta_end, first);
            }
            // Complete prior descriptor, item-ring, QoS, and WC work-slot stores before KSM
            // MMIO (or `work_states.producer` when KSM MMIO is skipped).
            shim::dsb_sy();
            let newly_held = if do_ksm {
                // SAFETY: `sgx_base` is non-null and covers `SGX_G17_GATING_CTRL + 4` above.
                unsafe {
                    let newly_held = !self.hold_m5_gating_locked(true);
                    if configure {
                        let wr64 = |off: usize, val: u64| {
                            core::ptr::write_volatile(self.sgx_base.add(off).cast::<u64>(), val);
                        };
                        let pairs = [
                            (fs_qid, fs_kick_gva, 1u64),
                            (ta_qid, ta_kick_gva, 0u64),
                        ];
                        for (qid, va, dm) in pairs {
                            let tag = 0x0020_0800_0002_1008u64 | (u64::from(qid) << 44);
                            let payload = ((dm + 1) << 60) | (va & 0x0000_07ff_ffff_ffe0) | term;
                            let (low, high) = qid_mask(qid);
                            if invalidate {
                                wr64(0x21080, high);
                                wr64(0x21078, low);
                            }
                            wr64(0x4090, tag);
                            wr64(0x4098, payload);
                            wr64(0x21070, high);
                            wr64(0x21068, low);
                        }
                    }
                    self.m5_ksm_advance_locked(fs_qid);
                    self.m5_ksm_advance_locked(ta_qid);
                    shim::dsb_sy();
                    newly_held
                }
            } else {
                false
            };
            tx.work_prod[ch] = next;
            // SAFETY: `st` is the ring's valid device-lifetime `FwRingState`.
            unsafe { core::ptr::write_volatile(&raw mut (*st).producer, next.to_le()); }
            // Order the Normal-NC `producer` store before the mailbox doorbell.
            shim::dsb_st();
            newly_held
        };
        self.arm_m5_gating_idle_if_needed(newly_held);
    }

    pub(crate) fn sksm_try_advance_m5_render_pair(
        &self, fs_qid: u32, ta_qid: u32, fs_stamp_cpu: *mut u8, ta_stamp_cpu: *mut u8,
        prev_target: u32,
    ) -> bool {
        if self.spec.is_j813_forms() { return false; }
        if self.sgx_base.is_null() || self.sgx_size <= 0xe01004 { return false; }
        let (newly_held, ok) = {
            let _tx = self.sksm_tx.lock();
            // SAFETY: bounds checked above (`sgx_size > 0xe01004`); stamp pointers are coherent DMA.
            unsafe {
                let newly_held = !self.hold_m5_gating_locked(true);
                self.m5_ksm_advance_locked(fs_qid);
                self.m5_ksm_advance_locked(ta_qid);
                shim::dsb_sy();
                let core_pwr = core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>());
                shim::dsb_ld();
                let ok = if (core_pwr & 0xf) == 0 {
                    false
                } else {
                    let (fs_st, ta_st) = (rd_u32(fs_stamp_cpu), rd_u32(ta_stamp_cpu));
                    fs_st.wrapping_sub(prev_target) >= 0x8000_0000
                        && ta_st.wrapping_sub(prev_target) >= 0x8000_0000
                };
                (newly_held, ok)
            }
        };
        self.arm_m5_gating_idle_if_needed(newly_held);
        ok
    }

    pub(super) fn wait_sksm_devctl_consumed(&self, next: u32) -> bool {
        for _ in 0..4000 {
            if !self.is_healthy() { return false; }
            if self.sksm_devctl_consumed(next) { return true; }
            fsleep(Delta::from_micros(50));
        }
        false
    }

    pub(crate) fn wait_sksm_devctl_seq_consumed(&self, posted_seq: u64) -> bool {
        /* Normal wakeup is IRQ-driven via `self.progress.notify()` from
         * `finish_event_pass_hardirq()`, `fail_stop_with()`, or `shutdown()`;
         * the 200 ms deadline and 10 ms progress slice are a hang guard only. */
        const HANG_GUARD_NS: u64 = 200_000_000;
        const PROGRESS_SLICE_NS: u64 = 10_000_000;
        if !self.is_healthy() { return false; }
        if self.sksm_control_witnessed() >= posted_seq { return true; }
        let deadline = shim::timer_ns().saturating_add(HANG_GUARD_NS);
        loop {
            let seen = self.progress.observe();
            if !self.is_healthy() { return false; }
            if self.sksm_control_witnessed() >= posted_seq { return true; }
            let left_ns = deadline.saturating_sub(shim::timer_ns());
            if left_ns == 0 { return false; }
            let slice_ns = left_ns.min(PROGRESS_SLICE_NS);
            let slice_ms = slice_ns.div_ceil(1_000_000).max(1) as u32;
            match self.progress.wait(seen, slice_ns) {
                Ok(None) => continue,
                Ok(Some(fence)) => {
                    let _ = shim::fence_wait_uninterruptible(fence.raw(), slice_ms);
                }
                Err(_) => return false,
            }
        }
    }
}
