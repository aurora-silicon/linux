// SPDX-License-Identifier: GPL-2.0-only

//! SKSM (G17/G18) TVB growth, idle freelist release, channel acks, pools, and arenas.

use super::*;

pub(crate) const VACATED_POOL_HISTORY: usize = 12;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(u8)]
pub(crate) enum VacatedPoolKind {
    #[default]
    RenderIdleVacate = 0,
    RenderPressureVacate = 1,
    RenderBulkReclaim = 2,
    RenderReplace = 3,
    RenderUnbind = 4,
    ComputeVacate = 5,
    ComputeBulkReclaim = 6,
    ComputeReplace = 7,
    ComputeUnbind = 8,
}

impl VacatedPoolKind {
    pub(crate) const fn label(self) -> &'static str {
        match self {
            Self::RenderIdleVacate => "rend_idle_vacate",
            Self::RenderPressureVacate => "rend_press_vacate",
            Self::RenderBulkReclaim => "rend_bulk_reclaim",
            Self::RenderReplace => "rend_replace",
            Self::RenderUnbind => "rend_unbind",
            Self::ComputeVacate => "comp_vacate",
            Self::ComputeBulkReclaim => "comp_bulk_reclaim",
            Self::ComputeReplace => "comp_replace",
            Self::ComputeUnbind => "comp_unbind",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct VacatedPoolRecord {
    pub(crate) gva: u64,
    pub(crate) bytes: u64,
    pub(crate) fl_gen: u64,
    pub(crate) at_ns: u64,
    pub(crate) asid: u32,
    pub(crate) fl_slot: u16,
    pub(crate) kind: VacatedPoolKind,
}

impl VacatedPoolRecord {
    #[inline]
    pub(crate) const fn contains(&self, va: u64) -> bool {
        va >= self.gva && va < self.gva.saturating_add(self.bytes)
    }
}

pub(crate) struct VacatedPoolHistory {
    entries: [VacatedPoolRecord; VACATED_POOL_HISTORY],
    head: usize,
    len: usize,
}

impl VacatedPoolHistory {
    pub(crate) const fn new() -> Self {
        Self {
            entries: [VacatedPoolRecord {
                gva: 0, bytes: 0, fl_gen: 0, at_ns: 0, asid: 0, fl_slot: 0,
                kind: VacatedPoolKind::RenderIdleVacate,
            }; VACATED_POOL_HISTORY],
            head: 0,
            len: 0,
        }
    }

    pub(crate) fn push(&mut self, rec: VacatedPoolRecord) {
        self.entries[self.head] = rec;
        self.head = (self.head + 1) % VACATED_POOL_HISTORY;
        if self.len < VACATED_POOL_HISTORY {
            self.len += 1;
        }
    }

    /// Copies up to `out.len()` recorded entries, newest first.
    pub(crate) fn snapshot_newest(&self, out: &mut [VacatedPoolRecord]) -> usize {
        let n = self.len.min(out.len());
        for (i, dst) in out.iter_mut().take(n).enumerate() {
            let idx = (self.head + VACATED_POOL_HISTORY - 1 - i) % VACATED_POOL_HISTORY;
            *dst = self.entries[idx];
        }
        n
    }
}

pub(crate) const SKSM_RENDER_GRAPH_SLOTS: usize = SKSM_COMP_GRAPH_SLOTS;

/// Open SKSM queues a G17P device takes. A queue holds a compute QID and a render graph only
/// while it uses them: an idle client's are parked (`queue::park_idle_queue`) when another
/// client needs one, so more clients than slots can stay open.
pub(crate) const SKSM_QUEUE_LIMIT: usize = 3 * SKSM_COMP_GRAPH_SLOTS;

const SKSM_LOW_RENDER_PAIRS: u32 = SKSM_COMP_QID_BASE / 2;

pub(crate) const fn sksm_render_pair_qids(pair: u32) -> (u32, u32) {
    let ta = if pair < SKSM_LOW_RENDER_PAIRS {
        2 * pair
    } else {
        SKSM_COMP_QID_BASE + SKSM_COMP_GRAPH_SLOTS as u32 + 2 * (pair - SKSM_LOW_RENDER_PAIRS)
    };
    (ta, ta + 1)
}

pub(crate) const fn sksm_render_pair_of(ta_qid: u32) -> u32 {
    if ta_qid < SKSM_COMP_QID_BASE {
        ta_qid / 2
    } else {
        SKSM_LOW_RENDER_PAIRS + (ta_qid - SKSM_COMP_QID_BASE - SKSM_COMP_GRAPH_SLOTS as u32) / 2
    }
}

const _: () = {
    assert!(SKSM_RENDER_GRAPH_SLOTS <= u32::BITS as usize);
    assert!(sksm_render_pair_qids(SKSM_RENDER_GRAPH_SLOTS as u32 - 1).1 < MAX_QIDS);
    assert!(SKSM_COMP_GRAPH_SLOTS <= 32 && SKSM_RENDER_GRAPH_SLOTS <= 32);
};

#[inline]
pub(crate) const fn sksm_idle_render_freelist_release(spec: &ChipSpec) -> bool {
    spec.is_j813_forms() && !spec.is_hal400()
}

#[inline]
pub(crate) const fn is_sksm_render_qid(qid: u32) -> bool {
    qid < SKSM_COMP_QID_BASE
        || (qid >= SKSM_COMP_QID_BASE + SKSM_COMP_GRAPH_SLOTS as u32
            && qid
                < SKSM_COMP_QID_BASE
                    + SKSM_COMP_GRAPH_SLOTS as u32
                    + 2 * (SKSM_RENDER_GRAPH_SLOTS as u32 - SKSM_LOW_RENDER_PAIRS))
}

#[inline]
pub(crate) const fn j813_fragment_token(fs_qid: u32, kick_ts: u64) -> u64 {
    ((fs_qid as u64) << 40) | (kick_ts & ((1u64 << 40) - 1))
}

#[inline]
pub(crate) const fn j813_fragment_qid(token: u64) -> Option<u32> {
    if token == 0 { None } else { Some((token >> 40) as u32) }
}

/// Clears `last` if it references a QID in `qid_mask`, returning whether it was cleared.
#[inline]
pub(crate) fn j813_clear_last_fragment_mask(last: &mut u64, qid_mask: u128) -> bool {
    if let Some(qid) = j813_fragment_qid(*last) {
        if qid < u128::BITS && (qid_mask & (1u128 << qid)) != 0 {
            *last = 0;
            return true;
        }
    }
    false
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct IdleFlEntry {
    pub(crate) ta_qid: u32,
    pub(crate) fs_qid: u32,
    pub(crate) fl_gen: u64,
    pub(crate) fl_slot: u32,
    pub(crate) ta_prod: u32,
    pub(crate) fs_prod: u32,
    pub(crate) stamp: u64,
    pub(crate) rgen: u64,
}

#[inline]
pub(crate) const fn idle_fl_entry_retired(
    retired: u64, settled_unfinished: bool, stamp: u64, cur_rgen: u64, entry_rgen: u64,
) -> bool {
    stamp != 0 && cur_rgen == entry_rgen && !settled_unfinished && retired >= stamp
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum IdleFlSlot {
    Inactive,
    Armed(IdleFlEntry),
    Queued(IdleFlEntry),
    Posting,
    Posted { posted_seq: u64 },
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum IdleFlClaim {
    StillActive,
    WaitPosting,
    Released(u64),
}

pub(crate) struct IdleFlTable {
    pub(super) slots: [IdleFlSlot; SKSM_RENDER_GRAPH_SLOTS],
}

impl IdleFlTable {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn new() -> Self {
        Self { slots: [IdleFlSlot::Inactive; SKSM_RENDER_GRAPH_SLOTS] }
    }

    pub(crate) fn arm(&mut self, slot_id: u32, entry: IdleFlEntry) {
        let idx = slot_id as usize;
        if idx < SKSM_RENDER_GRAPH_SLOTS && entry.fl_gen != 0 {
            self.slots[idx] = IdleFlSlot::Armed(entry);
        }
    }

    pub(crate) fn queue_armed_if(
        &mut self, mut is_ready: impl FnMut(&IdleFlEntry) -> bool,
    ) -> bool {
        let mut queued = false;
        for slot in &mut self.slots {
            if let IdleFlSlot::Armed(entry) = *slot {
                if is_ready(&entry) {
                    *slot = IdleFlSlot::Queued(entry);
                    queued = true;
                }
            }
        }
        queued
    }

    pub(crate) fn cancel_fs_qid(&mut self, fs_qid: u32) {
        for slot in &mut self.slots {
            match *slot {
                IdleFlSlot::Armed(entry) | IdleFlSlot::Queued(entry)
                    if entry.fs_qid == fs_qid =>
                {
                    *slot = IdleFlSlot::Inactive;
                }
                _ => {}
            }
        }
    }

    pub(crate) fn begin_next_queued(&mut self) -> Option<(u32, IdleFlEntry)> {
        for (idx, slot) in self.slots.iter_mut().enumerate() {
            if let IdleFlSlot::Queued(entry) = *slot {
                *slot = IdleFlSlot::Posting;
                return Some((idx as u32, entry));
            }
        }
        None
    }

    pub(crate) fn finish_posting(&mut self, slot_id: u32, posted: Option<u64>) {
        let idx = slot_id as usize;
        if idx < SKSM_RENDER_GRAPH_SLOTS && matches!(self.slots[idx], IdleFlSlot::Posting) {
            self.slots[idx] = match posted {
                Some(posted_seq) => IdleFlSlot::Posted { posted_seq },
                None => IdleFlSlot::Inactive,
            };
        }
    }

    pub(crate) fn claim_fast(&mut self, slot_id: u32) -> IdleFlClaim {
        let idx = slot_id as usize;
        if idx >= SKSM_RENDER_GRAPH_SLOTS {
            return IdleFlClaim::StillActive;
        }
        match self.slots[idx] {
            IdleFlSlot::Posting => IdleFlClaim::WaitPosting,
            IdleFlSlot::Posted { posted_seq } => {
                self.slots[idx] = IdleFlSlot::Inactive;
                IdleFlClaim::Released(posted_seq)
            }
            IdleFlSlot::Inactive | IdleFlSlot::Armed(_) | IdleFlSlot::Queued(_) => {
                self.slots[idx] = IdleFlSlot::Inactive;
                IdleFlClaim::StillActive
            }
        }
    }

    pub(crate) fn clear_slot(&mut self, slot_id: u32) {
        let idx = slot_id as usize;
        if idx < SKSM_RENDER_GRAPH_SLOTS {
            self.slots[idx] = IdleFlSlot::Inactive;
        }
    }

    pub(crate) fn clear_all(&mut self) {
        self.slots = [IdleFlSlot::Inactive; SKSM_RENDER_GRAPH_SLOTS];
    }

    pub(crate) fn clear_non_posting(&mut self) {
        for slot in &mut self.slots {
            if !matches!(*slot, IdleFlSlot::Posting) {
                *slot = IdleFlSlot::Inactive;
            }
        }
    }

    pub(crate) fn has_pending(&self) -> bool {
        self.slots.iter().any(|s| matches!(s, IdleFlSlot::Queued(_) | IdleFlSlot::Posting))
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn slot(&self, slot_id: u32) -> IdleFlSlot {
        self.slots[slot_id as usize]
    }
}

pub(crate) const fn render_checkout_slot(in_use: u32, warm: u32, pooled: u32) -> Option<u32> {
    let free = !in_use & (u32::MAX >> (u32::BITS - SKSM_RENDER_GRAPH_SLOTS as u32));
    let pick = if free & warm != 0 {
        free & warm
    } else if free & pooled != 0 { free & pooled } else { free };
    if pick == 0 { None } else { Some(pick.trailing_zeros()) }
}

pub(crate) const SKSM_GRAPH_IDLE_SHRINK: Delta = Delta::from_millis(5000);

pub(super) const M5_GATING_IDLE_MS: u32 = 16;

const SKSM_KILL_WAIT_LIMIT_NS: u64 = 5_000_000_000;

const SKSM_KILL_BESIDE_INTERVAL_NS: u64 = 250_000_000;

const SKSM_KILL_RECOVERY_WAIT_NS: u64 = 26_000_000_000;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum HeldKillMode {
    /// Normal runtime: acquire the kick gate and hold kills while foreign GPU work is active.
    Runtime,
    /// Deep-sleep prepare after `stage_c_drain`: live submissions are paused and drained, so
    /// bypass the kick gate and foreign-work hold while still validating every scheduler page.
    SleepDrained,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum QuarantinedKillRole {
    /// Count this graph as active foreign work (block another context's `ContextKill`).
    BlockForeign,
    /// Do not count this graph (or any registered slot for it) as foreign work.
    IgnoreForForeign,
}

pub(crate) const fn quarantined_graph_kill_role(
    lets_stop: bool, drained: bool, kill_pending_in_held: bool,
) -> QuarantinedKillRole {
    if lets_stop || drained || kill_pending_in_held {
        QuarantinedKillRole::IgnoreForForeign
    } else {
        QuarantinedKillRole::BlockForeign
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct QuarantinedKillMasks {
    pub(crate) active_comp: u128,
    pub(crate) active_render: u128,
    pub(crate) ignore_slots: u128,
    /// The next slot generation when the masks were read. A slot registered since then belongs to
    /// a later owner of its QID, so `ignore_slots` says nothing about it.
    pub(crate) before: u64,
}

impl QuarantinedKillMasks {
    /// Whether the slot registered as `reg_gen` for `qids` is no foreign work for a context that
    /// holds the QIDs `own`.
    pub(crate) const fn skips(&self, own: u128, qids: u128, reg_gen: u64) -> bool {
        qids & own != 0 || (qids & self.ignore_slots != 0 && reg_gen < self.before)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum KillNow {
    Now,
    Beside,
    Hold,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum HeldKillAction {
    /// Scheduler page is live and names only this context's QIDs: publish `ContextKill`.
    Publish,
    /// Firmware already marked the context killed (`state.killed != 0`): do not send a duplicate
    /// `ContextKill`; record the cookie so quarantined graphs settle normally.
    AlreadyKilled,
    /// Context is detached (`slot == 0xff` and `qids == 0`): do not send `ContextKill`; drained
    /// graphs may clear their kill cookie while undrained graphs hold until firmware stop.
    Detached,
    /// Unreadable page or foreign/reserved QID mismatch: refuse `ContextKill` and hold matching
    /// quarantined graphs until firmware stop.
    RefuseHold,
}

pub(crate) const fn sksm_held_kill_action(
    state: Option<crate::queue::SksmSchedState>, own_qids: u128, foreign_qids: u128,
) -> HeldKillAction {
    let Some(st) = state else { return HeldKillAction::RefuseHold; };
    if st.killed != 0 {
        HeldKillAction::AlreadyKilled
    } else if st.slot == 0xff && st.qids == 0 {
        HeldKillAction::Detached
    } else if st.kill_valid(own_qids, foreign_qids) {
        HeldKillAction::Publish
    } else {
        HeldKillAction::RefuseHold
    }
}

#[allow(clippy::too_many_arguments)]
pub(crate) fn sksm_kill_now(
    m5: bool, failed: bool, foreign_compute: bool, foreign_render: bool, stalled: bool,
    held_ns: u64, token: bool, pressed: bool,
) -> KillNow {
    if stalled { return KillNow::Now; }
    if failed {
        if m5 || !foreign_compute {
            KillNow::Now
        } else if token && (pressed || held_ns >= SKSM_KILL_WAIT_LIMIT_NS) {
            KillNow::Beside
        } else { KillNow::Hold }
    } else if (m5 && held_ns >= SKSM_KILL_RECOVERY_WAIT_NS) || !(foreign_compute || foreign_render)
    {
        KillNow::Now
    } else { KillNow::Hold }
}

pub(super) struct HeldKill {
    pub(super) ctx: Arc<crate::queue::SksmContext>,
    pub(super) cookie: u64,
    pub(super) failed: bool,
    pub(super) since: u64,
}

#[derive(Copy, Clone, Default, PartialEq, Eq)]
pub(crate) struct TvbGrowReq {
    pub(crate) token: u64,
    pub(crate) vm_slot: i32,
    pub(crate) buffer_slot: u32,
    pub(crate) counter: u32,
    pub(crate) subpipe: u32,
    pub(crate) halt_count: u64,
}

impl TvbGrowReq {
    pub(crate) fn current(self, healthy: bool, generation: u64) -> bool {
        healthy && self.halt_count == generation
    }

    pub(crate) fn matches(self, token: u64, asid: u32) -> bool {
        self.token != 0 && self.token == token && self.subpipe < 64 && asid != 0
            && (self.vm_slot == -1 || self.vm_slot as u32 == asid)
    }

    pub(crate) fn reply(self, r: &mut [u8], grew: bool) {
        put_u32(r, 0x00, abi::DEVCTL_TVB_GROW_REPLY);
        put_u32(r, 0x04, u32::from(grew));
        put_u32(r, 0x08, self.buffer_slot);
        put_u32(r, 0x0c, self.vm_slot as u32);
        put_u32(r, 0x10, self.counter);
        put_u32(r, 0x14, self.subpipe);
        put_u64(r, 0x18, self.halt_count);
    }
}

pub(crate) struct TvbGrowQueue {
    pub(super) owners: [Option<tvb::Owner>; SKSM_RENDER_GRAPH_SLOTS],
    pub(super) ring: [TvbGrowReq; 32],
    pub(super) head: usize,
    pub(super) tail: usize,
    pub(super) blocked: bool,
    pub(super) history: tvb::HeapHistory,
}

impl TvbGrowQueue {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new() -> Self {
        Self {
            owners: [const { None }; SKSM_RENDER_GRAPH_SLOTS], ring: [TvbGrowReq::default(); 32],
            blocked: false, head: 0, tail: 0, history: tvb::HeapHistory::new(),
        }
    }

    pub(crate) fn owner(&self, req: TvbGrowReq) -> Option<&tvb::Owner> {
        self.owners[tvb::pair(req.buffer_slot)?].as_ref().filter(|o| {
                req.matches(o.token, o.asid) && o.vm.asid() == o.asid
                    && o.vm.asid_generation() == o.generation
            })
    }

    pub(crate) fn enqueue(&mut self, mut req: TvbGrowReq) -> bool {
        req.token = tvb::pair(req.buffer_slot).and_then(|i| self.owners[i].as_ref())
            .map_or(0, |o| o.token);
        let mut i = self.tail;
        while i != self.head {
            if self.ring[i] == req { return true; }
            i = (i + 1) % self.ring.len();
        }
        let next = (self.head + 1) % self.ring.len();
        if next == self.tail {
            self.blocked = true;
            return false;
        }
        self.ring[self.head] = req;
        self.head = next;
        true
    }

    pub(crate) fn finish(&mut self) -> bool {
        self.tail = (self.tail + 1) % self.ring.len();
        core::mem::take(&mut self.blocked)
    }
}

#[derive(Copy, Clone, Default, PartialEq, Eq)]
pub(super) struct ChannelAck {
    pub(super) engine: u32,
    pub(super) queue_va: u64,
    pub(super) stamp: u32,
}

#[derive(Copy, Clone, Default)]
pub(super) struct ChannelAckEntry {
    pub(super) ack: ChannelAck,
    pub(super) qid: u32,
    pub(super) cursor: Option<u32>,
    pub(super) refused: bool,
}

pub(super) struct ChannelAcks {
    pub(super) ring: [ChannelAckEntry; CHANNEL_ACK_RING],
    pub(super) head: usize,
    pub(super) tail: usize,
    pub(super) overflow: [u64; MAX_QIDS as usize],
    pub(super) consumed_at: u64,
    pub(super) next_report_s: u64,
}

const CHANNEL_ACK_RING: usize = 32;

const CHANNEL_ACK_RETRY_MS: u32 = 10;

const CHANNEL_ACK_IDLE_POLL_MS: u32 = 1000;

const CHANNEL_ACK_IDLE_LIMIT_S: u64 = 600;

pub(super) struct SksmRenderGraphPool {
    pub(super) in_use: u32,
    pub(super) graphs: IdlePool<KBox<crate::queue::SksmRenderGraph>, SKSM_RENDER_GRAPH_SLOTS>,
}

pub(super) struct KilledCookies {
    pub(super) ring: [u64; 64],
    pub(super) head: usize,
}

impl Firmware {
    pub(crate) fn post_channel_error_acks(&self) {
        let _post = self.channel_ack_post.lock();
        let dev = self.dev();
        let mut retry = false;
        loop {
            let (idx, ack) = {
                let mut q = self.channel_acks.lock();
                self.refill_channel_acks(&mut q);
                let mut i = q.tail;
                let mut found = None;
                while i != q.head {
                    if q.ring[i].cursor.is_none() {
                        found = Some((i, q.ring[i].ack));
                        break;
                    }
                    i = (i + 1) % q.ring.len();
                }
                match found {
                    Some(f) => f,
                    None => break,
                }
            };
            let posted = self.sksm_devctl_post_waiting(true, |r| {
                put_u32(r, 0x00, abi::DEVCTL_CHANNEL_ERROR_ACK);
                put_u32(r, 0x04, ack.engine);
                put_u64(r, 0x08, ack.queue_va);
                put_u64(r, 0x10, u64::from(ack.stamp));
            });
            let first_refusal = {
                let mut q = self.channel_acks.lock();
                match posted {
                    Ok(next) => {
                        q.ring[idx].cursor = Some(next);
                        false
                    }
                    Err(_) => !core::mem::replace(&mut q.ring[idx].refused, true),
                }
            };
            match posted {
                Ok(_) => {
                    if let Some(dev) = dev {
                        dev_warn!(
                            dev, "channel error engine={} queue={:#x} stamp={:#x}: ack posted\n",
                            ack.engine, ack.queue_va, ack.stamp,
                        );
                    }
                }
                Err(e) => {
                    if let (Some(dev), true) = (dev, first_refusal) {
                        dev_warn!(dev,
                            "channel error engine={} queue={:#x} stamp={:#x}: ack refused ({:?}), kept pending\n",
                            ack.engine, ack.queue_va, ack.stamp, e,
                        );
                    }
                    retry = self.is_healthy();
                    break;
                }
            }
        }
        loop {
            let entry = {
                let q = self.channel_acks.lock();
                if q.tail == q.head { break; }
                q.ring[q.tail]
            };
            let Some(cursor) = entry.cursor else { break; };
            if !self.sksm_devctl_consumed(cursor) {
                retry |= self.is_healthy();
                break;
            }
            {
                let mut q = self.channel_acks.lock();
                q.tail = (q.tail + 1) % q.ring.len();
                q.consumed_at = shim::timer_counter().max(1);
                q.next_report_s = 60;
            }
            if let Some(dev) = dev {
                dev_warn!(dev,
                    "channel error ack consumed: engine={} queue={:#x} stamp={:#x}, power tally {}\n",
                    entry.ack.engine, entry.ack.queue_va, entry.ack.stamp,
                    self.sksm_power_assert_tally(),
                );
            }
        }
        let pending = {
            let q = self.channel_acks.lock();
            q.tail != q.head || q.overflow.iter().any(|&o| o != 0)
        };
        let delay = if retry || (pending && self.is_healthy()) {
            Some(CHANNEL_ACK_RETRY_MS)
        } else if self.report_cores_after_ack(dev) { Some(CHANNEL_ACK_IDLE_POLL_MS) } else { None };
        if let Some(ms) = delay {
            if !self.shutdown_done.load(Ordering::Acquire) {
                shim::delayed_work_arm(self.channel_ack_work(), ms);
            }
        }
    }

    pub(crate) fn channel_ack_pending(&self, qids: &[u32], posted_only: bool) -> bool {
        let q = self.channel_acks.lock();
        if qids.iter().any(|&qid| q.overflow.get(qid as usize).is_some_and(|&o| o != 0)) {
            return true;
        }
        let mut i = q.tail;
        while i != q.head {
            let e = &q.ring[i];
            if qids.contains(&e.qid) && (!posted_only || e.cursor.is_none()) { return true; }
            i = (i + 1) % q.ring.len();
        }
        false
    }

    fn refill_channel_acks(&self, q: &mut ChannelAcks) {
        for qid in 0..q.overflow.len() {
            let next = (q.head + 1) % q.ring.len();
            if next == q.tail { return; }
            let o = core::mem::take(&mut q.overflow[qid]);
            if o == 0 { continue; }
            let queue_va = self.sksm_queue_va[qid].load(Ordering::Acquire);
            if queue_va == 0 { continue; }
            let h = q.head;
            q.ring[h] = ChannelAckEntry {
                ack: ChannelAck {
                    engine: ((o >> 32) & 0x7fff_ffff) as u32,
                    queue_va, stamp: o as u32,
                },
                qid: qid as u32,
                cursor: None,
                refused: false,
            };
            q.head = next;
        }
    }

    fn report_cores_after_ack(&self, dev: Option<&kernel::device::Device>) -> bool {
        let (since, report_s) = {
            let q = self.channel_acks.lock();
            (q.consumed_at, q.next_report_s)
        };
        if since == 0 || self.sgx_base.is_null() || self.sgx_size <= 0xe01004 { return false; }
        // SAFETY: bounds checked above.
        let pwr = unsafe { core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>()) };
        let freq = shim::timer_freq().max(1);
        let elapsed_ms = shim::timer_counter().saturating_sub(since) * 1000 / freq;
        let elapsed_s = elapsed_ms / 1000;
        let mut q = self.channel_acks.lock();
        if q.consumed_at != since { return true; }
        if (pwr & 0xf) == 0 {
            q.consumed_at = 0;
            drop(q);
            if let Some(dev) = dev {
                dev_warn!(
                    dev, "channel error ack: GPU cores off {} ms after the last ack was consumed\n",
                    elapsed_ms,
                );
            }
            return false;
        }
        if elapsed_s >= report_s {
            q.next_report_s = report_s + 60;
            let give_up = elapsed_s >= CHANNEL_ACK_IDLE_LIMIT_S;
            if give_up { q.consumed_at = 0; }
            drop(q);
            if let Some(dev) = dev {
                dev_warn!(dev,
                    "channel error ack: GPU cores still on {} s after the last ack was consumed (power {:#x})\n",
                    elapsed_s, pwr,
                );
            }
            return !give_up;
        }
        true
    }

    pub(super) fn was_cookie_killed(&self, cookie: u64) -> bool {
        if cookie == 0 { return false; }
        let kc = self.killed_cookies.lock();
        kc.ring.contains(&cookie)
    }

    pub(super) fn record_killed_cookie(&self, cookie: u64) {
        if cookie == 0 { return; }
        let mut kc = self.killed_cookies.lock();
        let idx = kc.head & 63;
        kc.ring[idx] = cookie;
        kc.head = kc.head.wrapping_add(1);
    }

    pub(crate) fn register_tvb(&self, slot: u32, owner: tvb::Owner) {
        if let Some(pair) = tvb::pair(slot) {
            let old = self.sksm_tvb_queue.lock().owners[pair].replace(owner);
            drop(old);
        }
    }

    pub(crate) fn unregister_tvb(&self, slot: u32, token: u64) {
        if let Some(pair) = tvb::pair(slot) {
            let old = {
                let mut q = self.sksm_tvb_queue.lock();
                q.owners[pair].take_if(|o| o.token == token)
            };
            drop(old);
        }
    }

    fn tvb_current(&self, req: TvbGrowReq) -> bool {
        req.current(self.is_healthy(), self.reset_generation())
    }

    fn tvb_bound(&self, req: TvbGrowReq) -> bool { self.sksm_tvb_queue.lock().owner(req).is_some() }

    /// Notes a change of the tiler heap in PB slot `slot` that began at `since` (`timer_ns`).
    pub(crate) fn note_heap(&self, slot: u32, since: u64, mut event: tvb::HeapEvent) {
        let Some(pair) = tvb::pair(slot) else { return; };
        event.pair = pair as u8;
        event.at_ns = shim::timer_ns();
        event.took_us = (event.at_ns.saturating_sub(since) / 1000).min(u64::from(u32::MAX)) as u32;
        self.sksm_tvb_queue.lock().history.push(event);
    }

    /// Prints the tiler heaps of the VM in `asid` and their last changes, after a GPU page fault
    /// in the address range of the heaps. Recovery waits for these lines, which are slow on a
    /// serial console, so only the first heaps are printed.
    pub(super) fn report_heaps(&self, dev: &kernel::device::Device, asid: u32) {
        const PRINTED: usize = 4;
        let mut found = 0;
        for pair in 0..SKSM_RENDER_GRAPH_SLOTS {
            // Only the heap, not the VM: this must not drop the last reference to a VM.
            let heap = self.sksm_tvb_queue.lock().owners[pair].as_ref()
                .filter(|o| o.asid == asid)
                .map(|o| (o.pb.clone(), o.pb_layout, o.growth.clone()));
            let Some((pb, layout, growth)) = heap else { continue; };
            found += 1;
            if found > PRINTED { continue; }
            let words = tvb::HeapWords::read(&pb, layout);
            let tables = tvb::HeapTables::read(&pb, layout, &words);
            // The worker that replies to growth requests may hold this lock.
            let grown = growth.try_lock().map(|g| g.grown);
            dev_warn!(dev,
                "tiler heap {} of asid {}: grown {:?}, {:?}\n", pair, asid, grown, words,
            );
            dev_warn!(dev,
                "tiler heap {}: block table from read-2 {:x?}, from total-4 {:x?}; last page block {:x?}\n",
                pair, tables.at_read, tables.at_total, tables.last_pages,
            );
            let mut events = [tvb::HeapEvent::default(); 12];
            let n = self.sksm_tvb_queue.lock().history.last(pair, &mut events);
            let now = shim::timer_ns();
            for e in &events[..n] {
                dev_warn!(dev,
                    "tiler heap {}: {} ms ago {:?} from {} blocks, {} slots written, granted {}, {} us, {:?}\n",
                    pair, now.saturating_sub(e.at_ns) / 1_000_000, e.kind, e.blocks, e.added,
                    e.granted, e.took_us, e.words,
                );
            }
        }
        if found > PRINTED {
            dev_warn!(dev, "{} more tiler heaps of asid {} not shown\n", found - PRINTED, asid);
        }
    }

    pub(super) fn run_sksm_tvb_grow(&self) {
        while self.is_healthy() {
            let (req, owner) = {
                let q = self.sksm_tvb_queue.lock();
                if q.head == q.tail { return; }
                let req = q.ring[q.tail];
                (req, q.owner(req).cloned())
            };
            if self.tvb_current(req) { self.reply_tvb(req, owner.as_ref()); }
            if self.sksm_tvb_queue.lock().finish() { self.request_event_pass(); }
        }
    }

    fn reply_tvb(&self, req: TvbGrowReq, owner: Option<&tvb::Owner>) {
        let since = shim::timer_ns();
        let target = self.wedge_target.lock().clone();
        let ddev = target.as_ref().and_then(|dev| dev.registration_guard());
        let mut prepared = owner.zip(ddev.as_deref()).and_then(|(o, dev)| {
            o.prepare(dev, || self.tvb_current(req) && self.tvb_bound(req)).ok()
        });
        let (blocks, slots) = prepared.as_ref().map_or((0, 0), |p| p.step());
        // Lock order: growth -> nonblocking gate -> DevCtl TX -> registry (leaf).
        let mut polls = 0;
        loop {
            let mut growth = owner.map(|o| o.growth.lock());
            let Ok(Some(gate)) = self.serve_kick_gate(true) else {
                drop(growth);
                if !matches!(self.serve_kick_gate(false), Ok(Some(_)))
                    || !self.tvb_current(req) { return; }
                continue;
            };
            if !self.tvb_current(req) { return; }
            let mut posted = false;
            let mut granted = false;
            let result = self.sksm_devctl_try_post(true, |r| {
                if !self.tvb_current(req) { return Err(ECANCELED); }
                let grew = self.tvb_bound(req) && prepared.as_mut().zip(growth.as_deref_mut())
                        .is_some_and(|(plan, state)| plan.commit(state));
                req.reply(r, grew);
                granted = grew;
                posted = true;
                Ok(())
            });
            drop(growth);
            drop(gate);
            if posted {
                self.note_heap(req.buffer_slot, since, tvb::HeapEvent {
                    kind: tvb::HeapEventKind::FirmwareGrow,
                    blocks: blocks as u16, added: slots as u16, granted,
                    words: owner.map_or_else(Default::default,
                        |o| tvb::HeapWords::read(&o.pb, o.pb_layout)),
                    ..Default::default()
                });
            }
            match result {
                Ok(_) => return,
                Err(_) if !self.tvb_current(req) => return,
                Err(EBUSY) if !posted && polls < 4000 => {
                    polls += 1;
                    fsleep(Delta::from_micros(50));
                }
                Err(_) => {
                    self.fail_stop("could not post TVB grow reply");
                    return;
                }
            }
        }
    }

    pub(crate) fn sksm_release_scheduler_state(&self, sched_cpu: *mut u8, sched_va: u64) -> bool {
        if !self.is_healthy() || sched_cpu.is_null() || sched_va == 0 { return false; }
        self.post_channel_error_acks();
        shim::flush_inval_range(sched_cpu, 64);
        // SAFETY: `sched_cpu` covers at least 0x4000 bytes of coherent DMA memory.
        let id = unsafe {
            [
                core::ptr::read_volatile(sched_cpu.add(0x26)),
                core::ptr::read_volatile(sched_cpu.add(0x00)),
                core::ptr::read_volatile(sched_cpu.add(0x01)),
                core::ptr::read_volatile(sched_cpu.add(0x04)),
            ]
        };
        let use_m5_rel = self.spec.is_m5_family() || self.spec.is_sksm_v26b123();
        let opcode = if use_m5_rel {
            abi::DEVCTL_M5_SCHED_RELEASE
        } else { abi::DEVCTL_G17P_SCHED_RELEASE };
        let Ok((next, release_seq)) = self.sksm_devctl_post_seq(!use_m5_rel, |r| {
            put_u32(r, 0x00, opcode);
            r[0x08..0x0c].copy_from_slice(&id);
            put_u64(r, 0x0c, sched_va);
        }) else { return false; };
        for _ in 0..4000 {
            if !self.is_healthy() { return false; }
            if use_m5_rel {
                if self.sksm_devctl_consumed(next) { return true; }
            } else if self.sksm_control_witnessed() >= release_seq {
                let mut tx = self.sksm_tx.lock();
                tx.control_released = tx.control_released.max(release_seq);
                return true;
            }
            fsleep(Delta::from_micros(50));
        }
        false
    }

    pub(crate) fn arm_idle_fl_slot(&self, slot_id: u32, entry: IdleFlEntry) {
        if sksm_idle_render_freelist_release(self.spec) {
            self.idle_fl.lock().arm(slot_id, entry);
        }
    }

    pub(crate) fn claim_idle_fl_slot(&self, slot_id: u32) -> Option<u64> {
        if !sksm_idle_render_freelist_release(self.spec) {
            return None;
        }
        let claim = self.idle_fl.lock().claim_fast(slot_id);
        match claim {
            IdleFlClaim::StillActive => return None,
            IdleFlClaim::Released(posted_seq) => return Some(posted_seq),
            IdleFlClaim::WaitPosting => {}
        }
        let _post = self.idle_fl_post.lock();
        let claim = self.idle_fl.lock().claim_fast(slot_id);
        match claim {
            IdleFlClaim::Released(posted_seq) => Some(posted_seq),
            IdleFlClaim::StillActive | IdleFlClaim::WaitPosting => None,
        }
    }

    pub(crate) fn clear_idle_fl_slot(&self, slot_id: u32) {
        if !sksm_idle_render_freelist_release(self.spec) {
            return;
        }
        let claim = self.idle_fl.lock().claim_fast(slot_id);
        if claim == IdleFlClaim::WaitPosting {
            let _post = self.idle_fl_post.lock();
            self.idle_fl.lock().clear_slot(slot_id);
        }
    }

    pub(crate) fn clear_j813_last_fragment(&self) {
        if self.spec.is_j813_forms() {
            *self.j813_last_fragment.lock() = 0;
        }
    }

    pub(crate) fn clear_j813_last_fragment_mask(&self, qid_mask: u128) {
        if self.spec.is_j813_forms() && qid_mask != 0 {
            let mut last = self.j813_last_fragment.lock();
            let _ = j813_clear_last_fragment_mask(&mut last, qid_mask);
        }
    }

    pub(crate) fn clear_j813_last_fragment_qid(&self, fs_qid: u32) {
        if fs_qid < u128::BITS {
            self.clear_j813_last_fragment_mask(1u128 << fs_qid);
        }
    }

    pub(crate) fn cancel_idle_fl_for_fs_qid(&self, fs_qid: u32) {
        if sksm_idle_render_freelist_release(self.spec) {
            self.idle_fl.lock().cancel_fs_qid(fs_qid);
        }
    }

    pub(crate) fn clear_idle_fl_slots(&self) {
        self.idle_fl.lock().clear_all();
    }

    pub(crate) fn clear_non_posting_idle_fl_slots(&self) {
        self.idle_fl.lock().clear_non_posting();
    }

    fn sksm_render_queues_consumed(
        &self, ta_qid: u32, fs_qid: u32, ta_prod: u32, fs_prod: u32,
    ) -> bool {
        if ta_qid >= MAX_QIDS || fs_qid >= MAX_QIDS {
            return false;
        }
        let pblocks = self.sksm_pblock_cpu.lock();
        let ta_pb = pblocks[ta_qid as usize] as *mut u8;
        let fs_pb = pblocks[fs_qid as usize] as *mut u8;
        if ta_pb.is_null() || fs_pb.is_null() {
            return false;
        }
        shim::dsb_ld();
        // SAFETY: `sksm_pblock_cpu[qid]` points to the live 0x80-byte WC
        // `PointerBlock` owned by the render graph, kept alive across
        // `Posting` by `idle_fl_post` and serialized against
        // `unregister_sksm_queue()` by `sksm_pblock_cpu`.
        unsafe {
            let d_ta = u32::from_le(core::ptr::read_volatile(ta_pb.cast::<u32>()));
            let r_ta = u32::from_le(core::ptr::read_volatile(ta_pb.add(0x30).cast::<u32>()));
            let d_fs = u32::from_le(core::ptr::read_volatile(fs_pb.cast::<u32>()));
            let r_fs = u32::from_le(core::ptr::read_volatile(fs_pb.add(0x30).cast::<u32>()));
            d_ta == ta_prod && r_ta == ta_prod && d_fs == fs_prod && r_fs == fs_prod
        }
    }

    pub(super) fn run_idle_fl_releases(&self) {
        if !sksm_idle_render_freelist_release(self.spec)
            || !self.is_healthy()
            || self.is_classic_recovering()
            || self.sksm_parked.load(Ordering::Acquire)
        {
            return;
        }
        let _post = self.idle_fl_post.lock();
        loop {
            if !self.is_healthy()
                || self.is_classic_recovering()
                || self.sksm_parked.load(Ordering::Acquire)
            {
                break;
            }
            let next = self.idle_fl.lock().begin_next_queued();
            let Some((slot_id, entry)) = next else { break; };
            let retired = {
                let slots = self.slots.lock();
                self.idle_fl_slot_retired_locked(&slots, &entry)
            };
            let ready = retired
                && self.sksm_render_queues_consumed(
                    entry.ta_qid, entry.fs_qid, entry.ta_prod, entry.fs_prod,
                )
                && !self.active_slots.is_set(entry.fs_qid)
                && !self.is_classic_recovering();
            let posted = if ready {
                match self.sksm_devctl_publish_ring(false, |r| {
                    put_u32(r, 0x00, abi::DEVCTL_FREELIST_RELEASE);
                    put_u64(r, 0x04, entry.fl_gen);
                    put_u32(r, 0x0c, entry.fl_slot);
                    Ok(())
                }) {
                    Ok((_, seq, rtk)) => {
                        /* Once published into the device control ring, keep
                         * `Posted { posted_seq: seq }` even if the doorbell
                         * send fails so the slot never rolls back to
                         * `Inactive` after advancing `producer`. */
                        // SAFETY: `rtk.ptr` is kept live by `RtkGuard` until after this call.
                        let _ = unsafe {
                            rtkit_send(rtk.ptr, regs::EP_DOORBELL, CLASSIC_DEVCTL_DB)
                        };
                        Some(seq)
                    }
                    Err(_) => None,
                }
            } else {
                None
            };
            self.idle_fl.lock().finish_posting(slot_id, posted);
        }
    }

    pub(crate) fn sksm_release_freelist(&self, fl_gen: u64, fl_slot: u32) -> bool {
        if !self.is_healthy() || fl_gen == 0 { return false; }
        let Ok(next) = self.sksm_devctl_post(false, |r| {
            put_u32(r, 0x00, abi::DEVCTL_FREELIST_RELEASE);
            put_u64(r, 0x04, fl_gen);
            put_u32(r, 0x0c, fl_slot);
        }) else { return false; };
        self.wait_sksm_devctl_consumed(next)
    }

    pub(crate) fn sksm_context_kill(&self, sched_va: u64, cookie: u64) -> bool {
        if sched_va == 0 || cookie == 0 { return false; }
        self.post_channel_error_acks();
        let Ok(next) = self.sksm_devctl_post_waiting(true, |r| {
            put_u32(r, 0x00, abi::DEVCTL_CONTEXT_KILL);
            put_u64(r, 0x04, sched_va);
            put_u64(r, 0x0c, cookie);
        }) else { return false; };
        self.wait_sksm_devctl_consumed(next)
    }

    #[inline]
    pub(crate) fn next_pb_token(&self) -> u64 { self.sksm_pb_token.fetch_add(1, Ordering::Relaxed) }

    pub(crate) fn register_sksm_queue(&self, qid: u32, queue_va: u64, pblock_cpu: usize) {
        if qid < MAX_QIDS {
            self.sksm_queue_va[qid as usize].store(queue_va, Ordering::Release);
            self.sksm_pblock_cpu.lock()[qid as usize] = pblock_cpu;
        }
    }

    pub(crate) fn unregister_sksm_queue(&self, qid: u32) {
        if qid < MAX_QIDS {
            self.sksm_pblock_cpu.lock()[qid as usize] = 0;
            self.sksm_queue_va[qid as usize].store(0, Ordering::Release);
        }
    }

    pub(crate) fn take_sksm_comp_graph(
        &self, qid: u32,
    ) -> Option<KBox<crate::queue::SksmComputeGraph>> {
        let idx = qid.checked_sub(SKSM_COMP_QID_BASE)? as usize;
        self.sksm_comp_graphs.lock().take(idx)
    }

    pub(crate) fn return_sksm_comp_graph(&self, g: KBox<crate::queue::SksmComputeGraph>) {
        if let Some(idx) = g.qid.checked_sub(SKSM_COMP_QID_BASE) {
            let i = idx as usize;
            if i < SKSM_COMP_GRAPH_SLOTS {
                let dirty = g.scrub_pending();
                let warm = g.warm();
                g.ctx.note_retained();
                self.sksm_comp_graphs.lock().put(i, g, Instant::now());
                if warm { self.arm_sksm_idle_shrink(SKSM_GRAPH_IDLE_SHRINK); }
                if dirty { self.arm_sksm_scrub(); }
            }
        }
    }

    fn sksm_comp_qids_held(&self) -> u64 {
        const_assert!(SKSM_COMP_QID_BASE as usize + SKSM_COMP_GRAPH_SLOTS <= u64::BITS as usize);
        let word = self.qids.lock().bitmap[0];
        (word >> SKSM_COMP_QID_BASE) & (u64::MAX >> (u64::BITS as usize - SKSM_COMP_GRAPH_SLOTS))
    }

    fn sksm_comp_qids_held_trylock(&self) -> Option<u64> {
        const_assert!(SKSM_COMP_QID_BASE as usize + SKSM_COMP_GRAPH_SLOTS <= u64::BITS as usize);
        let word = self.qids.try_lock()?.bitmap[0];
        Some(
            (word >> SKSM_COMP_QID_BASE)
                & (u64::MAX >> (u64::BITS as usize - SKSM_COMP_GRAPH_SLOTS)),
        )
    }

    /// Read-only non-blocking estimate of reclaimable warm SKSM cached graph scratch bytes.
    /// Safe for shrinker `count` with zero side effects.
    pub(crate) fn reclaimable_warm_scratch_bytes_trylock(&self) -> u64 {
        if !self.is_sksm()
            || self.shutdown_done.load(Ordering::Acquire)
            || !self.is_healthy()
            || self.stopped()
        {
            return 0;
        }
        let mut bytes = 0u64;
        if let Some(held) = self.sksm_comp_qids_held_trylock() {
            if let Some(pool) = self.sksm_comp_graphs.try_lock() {
                bytes = bytes.saturating_add(pool.warm_bytes(held));
            }
        }
        if let Some(pool) = self.sksm_render_graphs.try_lock() {
            let held = u64::from(pool.in_use);
            bytes = bytes.saturating_add(pool.graphs.warm_bytes(held));
        }
        bytes
    }

    fn held_kill_qids(&self) -> u128 {
        let mut mask = 0u128;
        for k in self.held_kills.lock().iter() {
            mask |= k.ctx.active_qid_mask();
        }
        mask
    }

    pub(crate) fn kick_held_kills_work(&self) {
        if !self.held_kills.lock().is_empty() {
            queue_work(&self.sksm_event_work);
        }
    }

    fn quarantined_kill_masks(&self) -> QuarantinedKillMasks {
        /* First, and with the slots locked: whoever gets one of the QIDs below after it was read
         * registers its slot after this. */
        let before = {
            let _slots = self.slots.lock();
            self.slot_reg_gen.load(Ordering::Relaxed)
        };
        let held_qids = self.held_kill_qids();
        let killed = |c| self.was_cookie_killed(c);
        let mut masks = QuarantinedKillMasks { before, ..Default::default() };
        for g in self.quarantined_sksm_comp.lock().iter().flatten() {
            if g.qid >= u128::BITS { continue; }
            let bit = 1u128 << g.qid;
            match quarantined_graph_kill_role(
                g.lets_firmware_stop(killed), g.is_drained(), (held_qids & bit) != 0,
            ) {
                QuarantinedKillRole::BlockForeign => masks.active_comp |= bit,
                QuarantinedKillRole::IgnoreForForeign => masks.ignore_slots |= bit,
            }
        }
        for g in self.quarantined_sksm_render.lock().iter().flatten() {
            let mut bits = 0u128;
            for qid in g.qids() {
                if qid < u128::BITS {
                    bits |= 1u128 << qid;
                }
            }
            if bits == 0 { continue; }
            match quarantined_graph_kill_role(
                g.lets_firmware_stop(killed), g.is_drained(), (held_qids & bits) != 0,
            ) {
                QuarantinedKillRole::BlockForeign => masks.active_render |= bits,
                QuarantinedKillRole::IgnoreForForeign => masks.ignore_slots |= bits,
            }
        }
        masks
    }

    pub(crate) fn foreign_qids_for(&self, own_va: u64) -> u128 {
        let mut foreign = 0u128;
        {
            let slots = self.slots.lock();
            for (qid, e) in slots.iter().enumerate() {
                let Some(e) = e.as_ref() else { continue; };
                let Some(w) = e.watch.as_ref().and_then(|w| w.sksm.as_ref()) else { continue; };
                if w.ctx.scheduler_va() == own_va { continue; }
                if qid < u128::BITS as usize {
                    foreign |= 1u128 << qid;
                }
                if w.render && e.aux_qid < u128::BITS {
                    foreign |= 1u128 << e.aux_qid;
                }
            }
        }
        for g in self.quarantined_sksm_comp.lock().iter().flatten() {
            if g.ctx.scheduler_va() != own_va && g.qid < u128::BITS {
                foreign |= 1u128 << g.qid;
            }
        }
        for g in self.quarantined_sksm_render.lock().iter().flatten() {
            if g.ctx.scheduler_va() != own_va {
                for qid in g.qids() {
                    if qid < u128::BITS {
                        foreign |= 1u128 << qid;
                    }
                }
            }
        }
        foreign
    }

    fn settle_skipped_kill(&self, cookie: u64, detached: bool) {
        for g in self.quarantined_sksm_comp.lock().iter_mut().flatten() {
            if g.clear_skipped_kill(cookie, detached) == Some(true)
                && self.sksm_quarantine_waiting.hold(&mut g.held_until_stop)
            {
                self.note_quarantine_held(false);
            }
        }
        for g in self.quarantined_sksm_render.lock().iter_mut().flatten() {
            if g.clear_skipped_kill(cookie, detached) == Some(true)
                && self.sksm_quarantine_waiting.hold(&mut g.held_until_stop)
            {
                self.note_quarantine_held(true);
            }
        }
    }

    fn foreign_work(
        &self, ctx: &crate::queue::SksmContext, now: u64, qmasks: QuarantinedKillMasks,
    ) -> (bool, bool, bool) {
        let slots = self.slots.lock();
        /* Only with the slots locked: a QID is given back before its next owner registers a slot
         * for it, so the list cannot be older than the slots it is compared with. */
        let own = ctx.active_qid_mask();
        let (mut compute, mut render, mut retired_at) = (
            (qmasks.active_comp & !own) != 0,
            (qmasks.active_render & !own) != 0,
            0u64,
        );
        for (qid, e) in slots.iter().enumerate() {
            let Some(e) = e.as_ref() else { continue; };
            retired_at = retired_at.max(e.slot.newest_retired().1);
            let Some(w) = e.watch.as_ref().and_then(|w| w.sksm.as_ref()) else { continue; };
            let bit = |q: u32| 1u128.checked_shl(q).unwrap_or(0);
            let qids = bit(qid as u32) | if w.render { bit(e.aux_qid) } else { 0 };
            if qmasks.skips(own, qids, e.reg_gen) || e.slot.in_flight() == 0 { continue; }
            if w.render { render = true; } else { compute = true; }
        }
        let stalled = retired_at == 0 || now.saturating_sub(retired_at) >= SKSM_LIVENESS_NS;
        (compute, render, stalled)
    }

    fn kill_decision(
        &self, ctx: &crate::queue::SksmContext, failed: bool, held_ns: u64, now: u64,
        qmasks: QuarantinedKillMasks,
    ) -> KillNow {
        let (compute, render, stalled) = self.foreign_work(ctx, now, qmasks);
        let token = now.saturating_sub(self.kill_beside_at.load(Ordering::Relaxed))
            >= SKSM_KILL_BESIDE_INTERVAL_NS;
        sksm_kill_now(
            self.spec.is_m5_family(), failed, compute, render, stalled, held_ns, token,
            self.ledger.pressed(),
        )
    }

    pub(crate) fn kill_or_hold(
        &self, ctx: &Arc<crate::queue::SksmContext>, cookie: u64, failed: bool,
    ) {
        if failed { ctx.note_failed(); }
        ctx.poison();
        let now = crate::fence::now_ns();
        let mut failed = failed || ctx.is_failed();
        let qmasks = self.quarantined_kill_masks();
        if self.kill_decision(ctx, failed, 0, now, qmasks) == KillNow::Hold {
            let mut held = self.held_kills.lock();
            let failed_now = failed || ctx.is_failed();
            if failed_now == failed
                || self.kill_decision(ctx, true, 0, now, qmasks) == KillNow::Hold
            {
                let kill = HeldKill { ctx: ctx.clone(), cookie, failed: failed_now, since: now };
                if held.push(kill, GFP_KERNEL).is_ok() {
                    queue_work(&self.sksm_event_work);
                    return;
                }
            }
            failed = failed_now;
        }
        if let Some(_gate) = self.try_enter_kick_gate() {
            if self.is_healthy() && !self.is_classic_recovering()
                && !self.is_sleep_paused_or_parked()
            {
                let foreign_qids = self.foreign_qids_for(ctx.scheduler_va());
                match sksm_held_kill_action(
                    ctx.read_sched_state(), ctx.qid_mask(), foreign_qids,
                ) {
                    HeldKillAction::Publish => {
                        let _ = self.sksm_context_kill(ctx.scheduler_va(), cookie);
                        return;
                    }
                    HeldKillAction::AlreadyKilled => {
                        self.record_killed_cookie(cookie);
                        return;
                    }
                    HeldKillAction::Detached | HeldKillAction::RefuseHold => {}
                }
            }
        }
        let mut held = self.held_kills.lock();
        let failed_now = failed || ctx.is_failed();
        let kill = HeldKill { ctx: ctx.clone(), cookie, failed: failed_now, since: now };
        if held.push(kill, GFP_KERNEL).is_ok() {
            queue_work(&self.sksm_event_work);
        }
    }

    pub(super) fn promote_held_kills(&self, asid: u32) {
        if asid == 0 { return; }
        let mut held = self.held_kills.lock();
        for k in held.iter_mut() {
            if k.ctx.asid() == asid {
                k.failed = true;
                k.ctx.note_failed();
            }
        }
    }

    pub(super) fn post_held_kills(&self, mode: HeldKillMode) {
        loop {
            if !self.is_healthy() || self.is_classic_recovering()
                || self.sksm_parked.load(Ordering::Acquire)
            {
                return;
            }
            let _gate = match mode {
                HeldKillMode::Runtime => {
                    let Some(gate) = self.try_enter_kick_gate() else { return; };
                    if !self.is_healthy() || self.is_classic_recovering()
                        || self.is_sleep_paused_or_parked()
                    {
                        return;
                    }
                    Some(gate)
                }
                HeldKillMode::SleepDrained => None,
            };
            let now = crate::fence::now_ns();
            let qmasks = match mode {
                HeldKillMode::Runtime => self.quarantined_kill_masks(),
                HeldKillMode::SleepDrained => QuarantinedKillMasks::default(),
            };
            let (kill, why, held_ns, failed) = {
                let mut held = self.held_kills.lock();
                let pick = match mode {
                    HeldKillMode::SleepDrained => held.first().map(|k| {
                        let failed = k.failed || k.ctx.is_failed();
                        (0usize, KillNow::Now, now.saturating_sub(k.since), failed)
                    }),
                    HeldKillMode::Runtime => {
                        let mut found = None;
                        for (i, k) in held.iter().enumerate() {
                            let held_ns = now.saturating_sub(k.since);
                            let failed = k.failed || k.ctx.is_failed();
                            let why = self.kill_decision(
                                &k.ctx, failed, held_ns, now, qmasks,
                            );
                            if why != KillNow::Hold {
                                found = Some((i, why, held_ns, failed));
                                break;
                            }
                        }
                        found
                    }
                };
                let Some((i, why, held_ns, failed)) = pick else { return; };
                let Ok(kill) = held.remove(i) else { return; };
                (kill, why, held_ns, failed)
            };
            let own_qids = kill.ctx.qid_mask();
            let foreign_qids = self.foreign_qids_for(kill.ctx.scheduler_va());
            let sched_state = kill.ctx.read_sched_state();
            match sksm_held_kill_action(sched_state, own_qids, foreign_qids) {
                HeldKillAction::Publish => {
                    if why == KillNow::Beside {
                        self.kill_beside_at.store(now.max(1), Ordering::Relaxed);
                    }
                    let posted = self.sksm_context_kill(kill.ctx.scheduler_va(), kill.cookie);
                    if let Some(dev) = self.dev() {
                        let failed = if failed { ", its work failed" } else { "" };
                        let reason = if mode == HeldKillMode::SleepDrained {
                            "; for sleep"
                        } else if why == KillNow::Beside {
                            "; beside their compute"
                        } else {
                            ""
                        };
                        let taken = if posted { "" } else { "; firmware did not take it" };
                        dev_warn!(dev,
                            "ContextKill of a closed context (cookie {:#x}{}) published after {} ms held while other contexts' work ran{}{}\n",
                            kill.cookie, failed, held_ns / 1_000_000, reason, taken,
                        );
                    }
                }
                HeldKillAction::AlreadyKilled => {
                    self.record_killed_cookie(kill.cookie);
                    if let Some(dev) = self.dev() {
                        dev_warn!(dev,
                            "ContextKill of a closed context (cookie {:#x}) skipped after {} ms held: firmware already marked context killed\n",
                            kill.cookie, held_ns / 1_000_000,
                        );
                    }
                }
                HeldKillAction::Detached => {
                    self.settle_skipped_kill(kill.cookie, true);
                    if let Some(dev) = self.dev() {
                        dev_warn!(dev,
                            "ContextKill of a closed context (cookie {:#x}) skipped after {} ms held: scheduler page already detached (slot=0xff)\n",
                            kill.cookie, held_ns / 1_000_000,
                        );
                    }
                }
                HeldKillAction::RefuseHold => {
                    self.settle_skipped_kill(kill.cookie, false);
                    if let Some(dev) = self.dev() {
                        let (slot, qids, killed) = sched_state
                            .map_or((0xff, 0, 0), |s| (s.slot, s.qids, s.killed));
                        dev_warn!(dev,
                            "ContextKill of a closed context (cookie {:#x}) refused after {} ms held (slot={:#x} killed={} qids={:#x} own={:#x} foreign={:#x}); holding quarantined graphs until stop\n",
                            kill.cookie, held_ns / 1_000_000, slot, killed, qids, own_qids,
                            foreign_qids,
                        );
                    }
                }
            }
        }
    }

    #[inline(never)]
    fn escalate_unkilled_v26b123_quarantine(&self, cur_rgen: u64) {
        let mut next_comp = 0usize;
        loop {
            let picked = {
                let mut q = self.quarantined_sksm_comp.lock();
                let mut found = None;
                for (i, slot) in q.iter_mut().enumerate().skip(next_comp) {
                    if let Some(g) = slot.as_mut() {
                        if let Some((ctx, seed)) = g.begin_v26b123_kill_escalation(cur_rgen) {
                            found = Some((i, ctx, seed));
                            break;
                        }
                    }
                }
                found
            };
            let Some((i, ctx, seed)) = picked else { break; };
            next_comp = i + 1;
            let actual = ctx.kill(seed, true, ctx.is_failed());
            if actual != seed {
                let mut q = self.quarantined_sksm_comp.lock();
                if let Some(g) = q[i].as_mut() {
                    g.finish_v26b123_kill_escalation(&ctx, seed, actual);
                }
            }
        }
        let mut next_rend = 0usize;
        loop {
            let picked = {
                let mut q = self.quarantined_sksm_render.lock();
                let mut found = None;
                for (i, slot) in q.iter_mut().enumerate().skip(next_rend) {
                    if let Some(g) = slot.as_mut() {
                        if let Some((ctx, seed)) = g.begin_v26b123_kill_escalation(cur_rgen) {
                            found = Some((i, ctx, seed));
                            break;
                        }
                    }
                }
                found
            };
            let Some((i, ctx, seed)) = picked else { break; };
            next_rend = i + 1;
            let actual = ctx.kill(seed, true, ctx.is_failed());
            if actual != seed {
                let mut q = self.quarantined_sksm_render.lock();
                if let Some(g) = q[i].as_mut() {
                    g.finish_v26b123_kill_escalation(&ctx, seed, actual);
                }
            }
        }
    }

    pub(crate) fn reclaim_quarantined_sksm(&self) {
        self.reclaim_quarantined_sksm_inner(HeldKillMode::Runtime);
    }

    pub(super) fn reclaim_quarantined_sksm_inner(&self, mode: HeldKillMode) {
        self.post_held_kills(mode);
        let cur_rgen = self.reset_generation();
        let stopped = self.stopped();
        if !self.is_healthy() && !self.stopped() { return; }
        if !stopped && self.is_classic_recovering() { return; }
        if !stopped && self.spec.is_sksm_v26b123() {
            self.escalate_unkilled_v26b123_quarantine(cur_rgen);
            for g in self.quarantined_sksm_comp.lock().iter_mut().flatten() {
                let pending = self.channel_ack_pending(&[g.qid], false);
                if g.should_hold_until_stop(pending, |c| self.was_cookie_killed(c))
                    && self.sksm_quarantine_waiting.hold(&mut g.held_until_stop)
                {
                    self.note_quarantine_held(false);
                    let (qid, asid, submitted, prod, done) = g.hold_log_info();
                    self.log_sksm_quarantine_hold("compute", qid, asid, submitted, prod, done);
                }
            }
            for g in self.quarantined_sksm_render.lock().iter_mut().flatten() {
                let pending = self.channel_ack_pending(&g.qids(), false);
                if g.should_hold_until_stop(pending, |c| self.was_cookie_killed(c))
                    && self.sksm_quarantine_waiting.hold(&mut g.held_until_stop)
                {
                    self.note_quarantine_held(true);
                    let (qid, asid, submitted, prod, done) = g.hold_log_info();
                    self.log_sksm_quarantine_hold("render", qid, asid, submitted, prod, done);
                }
            }
        }
        reclaim_ready(
            &self.quarantined_sksm_comp,
            |g| {
                g.can_reclaim(cur_rgen, stopped, |c| self.was_cookie_killed(c))
                    && !self.channel_ack_pending(&[g.qid], false)
            },
            |g| {
                if g.held_until_stop { self.pool.note_quarantine_unheld(false); }
                self.sksm_quarantine_waiting.left(g.held_until_stop);
                crate::queue::SksmComputeGraph::leave_quarantine(g, self, stopped)
            },
        );
        reclaim_ready(
            &self.quarantined_sksm_render,
            |g| {
                g.can_reclaim(cur_rgen, stopped, |c| self.was_cookie_killed(c))
                    && !self.channel_ack_pending(&g.qids(), false)
            },
            |g| {
                if g.held_until_stop { self.pool.note_quarantine_unheld(true); }
                self.sksm_quarantine_waiting.left(g.held_until_stop);
                crate::queue::SksmRenderGraph::leave_quarantine(g, self, stopped)
            },
        );
    }

    pub(crate) fn checkout_sksm_render_slot(
        &self,
    ) -> Result<(u32, Option<KBox<crate::queue::SksmRenderGraph>>)> {
        let mut pool = self.sksm_render_graphs.lock();
        let warm = pool.graphs.ready() as u32;
        let pooled = pool.graphs.occupied() as u32;
        let id = render_checkout_slot(pool.in_use, warm, pooled).ok_or(ENOSPC)?;
        pool.in_use |= 1u32 << id;
        Ok((id, pool.graphs.take(id as usize)))
    }

    /// Every render graph slot is checked out (by a queue or the quarantine).
    pub(crate) fn sksm_render_slots_full(&self) -> bool {
        let all = u32::MAX >> (u32::BITS - SKSM_RENDER_GRAPH_SLOTS as u32);
        self.sksm_render_graphs.lock().in_use & all == all
    }

    pub(crate) fn note_sksm_queue(&self, open: bool) {
        if open {
            self.sksm_queues.fetch_add(1, Ordering::Relaxed);
        } else { self.sksm_queues.fetch_sub(1, Ordering::Relaxed); }
    }

    pub(crate) fn first_graph_waits(&self) -> &AtomicU32 { &self.first_graph_waits }

    pub(crate) fn render_sibling_owners(&self) -> &Mutex<KVec<crate::queue::SiblingOwner>> {
        &self.render_sibling_owners
    }

    pub(crate) fn sksm_park_owners(&self) -> &Mutex<KVec<crate::queue::SiblingOwner>> {
        &self.sksm_park_owners
    }

    pub(crate) fn quarantined_sksm_comp(
        &self,
    ) -> &Mutex<KBox<[Option<KBox<crate::queue::SksmComputeGraph>>; SKSM_COMP_GRAPH_SLOTS]>> {
        &self.quarantined_sksm_comp
    }

    pub(crate) fn quarantined_sksm_render(
        &self,
    ) -> &Mutex<KBox<[Option<KBox<crate::queue::SksmRenderGraph>>; SKSM_RENDER_GRAPH_SLOTS]>> {
        &self.quarantined_sksm_render
    }

    pub(crate) fn sksm_park_turn(&self) -> &Mutex<()> { &self.sksm_park_turn }

    pub(crate) fn sksm_queue_count(&self) -> usize {
        self.sksm_queues.load(Ordering::Relaxed) as usize
    }

    /// Counts a G17P pool placement that found no render pool to give back before its deadline
    /// (debugfs `cached_pool`).
    pub(crate) fn note_render_pool_pressure_timeout(&self) {
        self.pool.inner.lock().stats.render_pool_pressure_timeout += 1;
    }

    /// Counts a checkout that found nothing to park before its deadline (debugfs `cached_pool`).
    pub(crate) fn note_queue_park_timeout(&self) {
        self.pool.inner.lock().stats.queue_park_timeout += 1;
    }

    /// Counts an idle client's render graph or compute QID parked for another client (debugfs
    /// `cached_pool`).
    pub(crate) fn note_queue_parked(&self, render: bool) {
        let mut pool = self.pool.inner.lock();
        if render {
            pool.stats.queue_parked_render += 1;
        } else {
            pool.stats.queue_parked_qid += 1;
        }
    }

    /// Counts a wide render pool installed for an open client (debugfs `cached_pool`).
    pub(crate) fn note_render_pool_installed(&self) {
        self.pool.inner.lock().stats.render_pool_installed += 1;
    }

    /// Counts wide render pools given back by the idle pass or under VA pressure (debugfs
    /// `cached_pool`).
    pub(crate) fn note_render_pools_vacated(&self, n: usize, idle: bool) {
        let mut pool = self.pool.inner.lock();
        if idle {
            pool.stats.render_pool_idle_vacated += n as u64;
        } else {
            pool.stats.render_pool_pressure_vacated += n as u64;
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn spec_is_g17p(spec: &ChipSpec) -> bool {
        !spec.is_classic_or_tier3() && !spec.is_m5_family()
    }

    pub(crate) fn is_sksm(&self) -> bool {
        !self.spec.is_classic_or_tier3()
    }

    pub(crate) fn render_pair_demand(&self, siblings: usize) -> usize {
        let quarantined = self.quarantined_sksm_render.lock().iter()
            .filter(|g| g.is_some()).count();
        self.sksm_queues.load(Ordering::Relaxed) as usize + siblings + quarantined
    }

    pub(crate) fn alloc_target_va(&self, bytes: u64, align: u64) -> Result<u64> {
        loop {
            let need = {
                let mut arena = self.sksm_target_arena.lock();
                if arena.spare_capacity() > 0 {
                    return arena.alloc_within_capacity(bytes, align);
                }
                arena
                    .count()
                    .saturating_add(1)
                    .checked_next_power_of_two()
                    .ok_or(ENOMEM)?
                    .max(64)
            };
            // Pre-grow the range vector outside `sksm_target_arena` so lock holders never sleep
            // in GFP_KERNEL reclaim while another thread inspects arena room.
            let buf = KVec::with_capacity(need, GFP_KERNEL)?;
            let mut arena = self.sksm_target_arena.lock();
            arena.grow_used_storage(buf);
            if arena.spare_capacity() > 0 {
                return arena.alloc_within_capacity(bytes, align);
            }
        }
    }

    pub(crate) fn free_target_va(&self, gva: u64) { self.sksm_target_arena.lock().free(gva); }

    pub(crate) fn alloc_sksm_pool_va(
        &self, bytes: u64, align: u64, top_down: bool,
    ) -> Result<Option<u64>> {
        let mut arenas = self.sksm_pool_arenas.lock();
        for arena in arenas.iter_mut() {
            let va = if top_down {
                arena.try_alloc_top(bytes, align)?
            } else {
                arena.try_alloc(bytes, align)?
            };
            if va.is_some() {
                return Ok(va);
            }
        }
        Ok(None)
    }

    pub(crate) fn free_sksm_pool_va(&self, gva: u64) {
        let mut arenas = self.sksm_pool_arenas.lock();
        for arena in arenas.iter_mut() {
            if arena.contains(gva) {
                arena.free(gva);
                break;
            }
        }
        drop(arenas);
        self.progress_notify();
        self.request_event_pass();
    }

    /// Free bytes, and the largest free range, of the G17P pool window (both of its ranges).
    pub(crate) fn g17p_pool_room(&self) -> (u64, u64) {
        let arenas = self.sksm_pool_arenas.lock();
        (
            arenas[0].free_bytes() + arenas[1].free_bytes(),
            arenas[0].largest_free().max(arenas[1].largest_free()),
        )
    }

    /// A G17P pool placement found the pool window full.
    pub(crate) fn note_g17p_pool_pressure(&self) {
        self.g17p_pool_pressure_ns.store(crate::shim::timer_ns(), Ordering::Relaxed);
    }

    /// Whether a G17P pool placement found the pool window full in the last two seconds.
    pub(crate) fn g17p_pool_pressure_recent(&self) -> bool {
        let at = self.g17p_pool_pressure_ns.load(Ordering::Relaxed);
        at != 0 && crate::shim::timer_ns().saturating_sub(at) < 2_000_000_000
    }

    pub(crate) fn target_arena_bytes(&self) -> u64 { self.sksm_target_arena.lock().bytes() }

    pub(crate) fn target_arena_free(&self) -> u64 { self.sksm_target_arena.lock().largest_free() }

    /// Snapshot `(arena_bytes, free_bytes, chunk_free_bytes)` of `sksm_target_arena` under one
    /// lock for G17P TVB fair-share and chunk-fit admission.
    pub(crate) fn target_arena_tvb_room(&self, chunk: u64, align: u64) -> (u64, u64, u64) {
        let arena = self.sksm_target_arena.lock();
        (arena.bytes(), arena.free_bytes(), arena.chunk_free_bytes(chunk, align))
    }

    /// Non-blocking variant of [`Self::target_arena_tvb_room`] for kick-time placement checks
    /// called while `Queue::inner` is held.
    pub(crate) fn try_target_arena_tvb_room(
        &self, chunk: u64, align: u64,
    ) -> Option<(u64, u64, u64)> {
        let arena = self.sksm_target_arena.try_lock()?;
        Some((arena.bytes(), arena.free_bytes(), arena.chunk_free_bytes(chunk, align)))
    }

    pub(crate) fn g17p_tvb_budget(&self) -> Arc<crate::target::tvb::G17pTvbBudget> {
        self.g17p_tvb_budget.clone()
    }

    /// Snapshot `(grown_blocks, grown_heaps)` for G17P TVB fair-share accounting.
    pub(crate) fn g17p_tvb_budget_snapshot(&self) -> (usize, usize) {
        self.g17p_tvb_budget.snapshot()
    }

    pub(crate) fn ledger(&self) -> &crate::gem::Ledger { &self.ledger }

    pub(crate) fn pool_arena_stats(&self) -> PoolArenaStats {
        let arenas = self.sksm_pool_arenas.lock();
        PoolArenaStats::from_arenas(&[&arenas[0], &arenas[1]])
    }

    pub(crate) fn trace_pool_refused(
        &self, req_bytes: u64, req_blocks: usize, old_bytes: u64, render: bool, sibling: bool,
        err: Error,
    ) {
        let stats = self.pool_arena_stats();
        shim::trace_pool_refused(
            req_bytes,
            u32::try_from(req_blocks).unwrap_or(u32::MAX),
            old_bytes,
            stats.used,
            stats.largest_free,
            u32::try_from(stats.count).unwrap_or(u32::MAX),
            render,
            sibling,
            err.to_errno(),
        );
    }

    pub(crate) fn return_sksm_render_graph(
        &self, slot_id: u32, g: Option<KBox<crate::queue::SksmRenderGraph>>,
    ) {
        let id = slot_id as usize;
        if id < SKSM_RENDER_GRAPH_SLOTS {
            let dirty = g.as_ref().is_some_and(|graph| graph.scrub_pending());
            let warm = g.as_ref().is_some_and(|graph| graph.warm());
            let mut pool = self.sksm_render_graphs.lock();
            if let Some(graph) = g {
                graph.ctx.note_retained();
                pool.graphs.put(id, graph, Instant::now());
            }
            pool.in_use &= !(1u32 << id);
            drop(pool);
            if warm { self.arm_sksm_idle_shrink(SKSM_GRAPH_IDLE_SHRINK); }
            if dirty { self.arm_sksm_scrub(); }
        }
    }

    pub(crate) fn arm_sksm_idle_shrink(&self, delay: Delta) {
        let ms = delay.as_millis_ceil().clamp(1, i64::from(u32::MAX)) as u32;
        shim::delayed_work_arm(self.sksm_shrink_work(), ms);
    }

    pub(crate) fn release_killed_sched_page(&self, qid: u32) {
        self.killed_sched_pages.lock().release(qid);
        loop {
            let page = self.killed_sched_pages.lock().take_released();
            if page.is_none() { break; }
            drop(page);
        }
    }

    pub(crate) fn park_killed_sched_page(&self, qids: u128, page: FwObj) {
        self.killed_sched_pages.lock().park(qids, page);
    }

    pub(crate) fn is_killed_sched_page(&self, va: u64) -> bool {
        self.killed_sched_pages.lock().holds_va(va)
    }

    pub(super) fn channel_ack_work(&self) -> *mut shim::DelayedWorkCtx {
        load_ptr::<shim::DelayedWorkCtx>(&self.channel_ack_work)
    }

    pub(super) fn sksm_shrink_work(&self) -> *mut shim::DelayedWorkCtx {
        load_ptr::<shim::DelayedWorkCtx>(&self.sksm_shrink_work)
    }

    pub(super) fn sksm_scrub_work(&self) -> *mut shim::DelayedWorkCtx {
        load_ptr::<shim::DelayedWorkCtx>(&self.sksm_scrub_work)
    }

    pub(super) fn arm_sksm_scrub(&self) { shim::delayed_work_arm(self.sksm_scrub_work(), 0); }

    pub(super) fn run_sksm_scrub(&self) {
        let mut tried = 0u64;
        loop {
            if self.shutdown_done.load(Ordering::Acquire) || !self.is_healthy() { return; }
            let Some(_gate) = self.try_enter_kick_gate() else { return; };
            if let Some((qid, mut g)) = self.take_comp_scrub(tried) {
                tried |= 1u64 << (qid - SKSM_COMP_QID_BASE);
                g.scrub_given_back();
                self.return_sksm_comp_scrub(qid, g);
                continue;
            }
            let Some((id, mut g)) = self.take_render_scrub((tried >> 32) as u32) else { return; };
            tried |= 1u64 << (32 + id);
            g.scrub_given_back();
            self.return_sksm_render_graph(id, Some(g));
        }
    }

    fn take_comp_scrub(&self, skip: u64) -> Option<(u32, KBox<crate::queue::SksmComputeGraph>)> {
        const_assert!(SKSM_COMP_QID_BASE as usize + SKSM_COMP_GRAPH_SLOTS <= u64::BITS as usize);
        let mut pool = self.sksm_comp_graphs.lock();
        let mut q = self.qids.lock();
        let mask = u64::MAX >> (u64::BITS as usize - SKSM_COMP_GRAPH_SLOTS);
        let held = (q.bitmap[0] >> SKSM_COMP_QID_BASE) & mask;
        let pick = pool.scrub_pending() & !held & !skip;
        if pick == 0 { return None; }
        let i = pick.trailing_zeros() as usize;
        let g = pool.take(i)?;
        let qid = SKSM_COMP_QID_BASE + i as u32;
        q.bitmap[(qid / 64) as usize] |= 1u64 << (qid % 64);
        self.sksm_comp_scrub_asid.store(g.named_asid(), Ordering::Release);
        Some((qid, g))
    }

    fn return_sksm_comp_scrub(&self, qid: u32, g: KBox<crate::queue::SksmComputeGraph>) {
        if let Some(idx) = qid.checked_sub(SKSM_COMP_QID_BASE) {
            let i = idx as usize;
            if i < SKSM_COMP_GRAPH_SLOTS {
                let dirty = g.scrub_pending();
                let warm = g.warm();
                g.ctx.note_retained();
                {
                    let mut pool = self.sksm_comp_graphs.lock();
                    pool.put(i, g, Instant::now());
                    self.sksm_comp_scrub_asid.store(0, Ordering::Release);
                    let mut q = self.qids.lock();
                    q.bitmap[(qid / 64) as usize] &= !(1u64 << (qid % 64));
                }
                if warm { self.arm_sksm_idle_shrink(SKSM_GRAPH_IDLE_SHRINK); }
                if dirty { self.arm_sksm_scrub(); }
            }
        }
    }

    fn take_render_scrub(&self, skip: u32) -> Option<(u32, KBox<crate::queue::SksmRenderGraph>)> {
        let mut pool = self.sksm_render_graphs.lock();
        let pick = pool.graphs.scrub_pending() as u32 & !pool.in_use & !skip;
        if pick == 0 { return None; }
        let id = pick.trailing_zeros();
        let g = pool.graphs.take(id as usize)?;
        pool.in_use |= 1u32 << id;
        Some((id, g))
    }

    pub(super) fn run_sksm_idle_shrink(&self) {
        let mut pressed = false;
        let mut next = loop {
            if self.shutdown_done.load(Ordering::Acquire) || !self.is_healthy() { return; }
            let Some(_gate) = self.try_enter_kick_gate() else { return; };
            pressed |= self.pressure_shrink.swap(false, Ordering::AcqRel);
            let mut pool = self.sksm_comp_graphs.lock();
            let held = self.sksm_comp_qids_held();
            if pressed {
                pool.shrink_all_warm(held);
            }
            match pool.shrink_step(Instant::now(), held) {
                ShrinkStep::Shrunk(_) => {}
                ShrinkStep::Wait(w) => break w,
            }
        };
        loop {
            if self.shutdown_done.load(Ordering::Acquire) || !self.is_healthy() { return; }
            let Some(_gate) = self.try_enter_kick_gate() else { return; };
            pressed |= self.pressure_shrink.swap(false, Ordering::AcqRel);
            let mut pool = self.sksm_render_graphs.lock();
            let held = u64::from(pool.in_use);
            if pressed {
                pool.graphs.shrink_all_warm(held);
            }
            match pool.graphs.shrink_step(Instant::now(), held) {
                ShrinkStep::Shrunk(_) => {}
                ShrinkStep::Wait(w) => {
                    if let Some(w) = w { next = Some(next.map_or(w, |n| n.min(w))); }
                    break;
                }
            }
        }
        next = next.map(|delay| delay.min(SKSM_GRAPH_IDLE_SHRINK));
        if self.is_sksm()
            && !self.shutdown_done.load(Ordering::Acquire)
            && self.is_healthy()
            && !self.is_sleep_paused_or_parked()
        {
            let Some(_gate) = self.try_enter_kick_gate() else { return; };
            if !self.is_sleep_paused_or_parked() {
                if let Some(w) =
                    crate::queue::vacate_idle_open_sksm_compute_pools(self, None, !pressed).1
                {
                    next = Some(next.map_or(w, |n| n.min(w)));
                }
                if let Some(w) =
                    crate::queue::vacate_open_sksm_render_pools(self, None, !pressed).1
                {
                    next = Some(next.map_or(w, |n| n.min(w)));
                }
            }
        }
        if let Some(delay) = next { self.arm_sksm_idle_shrink(delay); }
    }

    pub(crate) fn quarantine_sksm_render_graph(
        &self, slot_id: u32, mut g: KBox<crate::queue::SksmRenderGraph>,
    ) {
        g.release_tvb_accounting();
        g.ctx.poison();
        let mut q = self.quarantined_sksm_render.lock();
        match q.get_mut(slot_id as usize) {
            Some(slot @ None) => {
                self.sksm_quarantine_waiting.entered(g.held_until_stop);
                *slot = Some(g);
            }
            _ => {
                drop(q);
                pr_warn!(
                    "drm_aurora: render slot {} already quarantined, leaking graph\n", slot_id
                );
                let _ = KBox::into_raw(g);
            }
        }
    }

    pub(crate) fn quarantine_sksm_comp_graph(&self, g: KBox<crate::queue::SksmComputeGraph>) {
        g.ctx.poison();
        let idx = g.qid.wrapping_sub(32) as usize;
        let mut q = self.quarantined_sksm_comp.lock();
        match q.get_mut(idx) {
            Some(slot @ None) => {
                self.sksm_quarantine_waiting.entered(g.held_until_stop);
                *slot = Some(g);
            }
            _ => {
                drop(q);
                pr_warn!("drm_aurora: compute qid {} already quarantined, leaking graph\n", g.qid);
                let _ = KBox::into_raw(g);
            }
        }
    }
}
