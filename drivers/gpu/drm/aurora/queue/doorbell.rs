// SPDX-License-Identifier: GPL-2.0-only

//! Doorbell deferral, batching, Classic tilemaps, and submit coalescing.

use super::*;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct DoorbellKey {
    pub(crate) compute: bool,
    pub(crate) dm: u32,
    pub(crate) prio: u8,
}

impl DoorbellKey {
    pub(crate) const fn same_message(&self, other: &DoorbellKey) -> bool {
        self.dm == other.dm && self.prio == other.prio
    }
}

pub(crate) struct DeferredDoorbell<H> {
    /// Up to two distinct `(dm, prio)` messages sharing the same `prio` (e.g. G17P / J813
    /// split render `dm = 0` and compute `dm = 2`), kept in first-enqueue FIFO order so the
    /// earliest producer DM wakes first on flush.
    pub(super) pending: [Option<DoorbellKey>; 2],
    pub(super) pending_len: u8,
    pub(super) hold: Option<H>,
    pub(super) classic_mask: u8,
    pub(super) classic_hold: Option<H>,
    pub(super) rings: u32,
}

impl<H> DeferredDoorbell<H> {
    pub(crate) const fn new() -> Self {
        Self {
            pending: [None; 2],
            pending_len: 0,
            hold: None,
            classic_mask: 0,
            classic_hold: None,
            rings: 0,
        }
    }
    pub(crate) fn is_pending(&self) -> bool { self.pending_len != 0 || self.classic_mask != 0 }
    pub(crate) const fn rings(&self) -> u32 { self.rings }
    pub(crate) fn note_hw_ring(&mut self) { self.rings = self.rings.wrapping_add(1); }
    pub(crate) fn has_classic_hold(&self) -> bool { self.classic_hold.is_some() }
    pub(crate) fn hold_classic(&mut self, hold: Option<H>) {
        if self.classic_hold.is_none() { self.classic_hold = hold; }
    }
    pub(crate) fn mark_classic_pending(&mut self, ch: u32) { self.classic_mask |= 1u8 << ch; }
    pub(crate) const fn classic_cross_engine(&self, ch: u32) -> bool {
        let other = if ch == 2 { 0b011u8 } else { 0b100u8 };
        (self.classic_mask & other) != 0
    }
    pub(crate) fn publish(
        &mut self, key: DoorbellKey, hold: Option<H>, mut ring: impl FnMut(DoorbellKey) -> Result,
    ) -> Result {
        // Priority transitions flush pending work in FIFO order before touching the new priority.
        if self.pending_len != 0 && self.pending[0].is_some_and(|k| k.prio != key.prio) {
            self.flush(&mut ring)?;
        }
        let existing = (0..usize::from(self.pending_len))
            .find(|&i| self.pending[i].is_some_and(|k| k.same_message(&key)));
        match hold {
            Some(hold) => {
                if let Some(i) = existing {
                    self.pending[i] = Some(key);
                    self.hold = Some(hold);
                    return Ok(());
                }
                if usize::from(self.pending_len) == self.pending.len() {
                    self.flush(&mut ring)?;
                }
                let idx = usize::from(self.pending_len);
                self.pending[idx] = Some(key);
                self.pending_len += 1;
                self.hold = Some(hold);
                Ok(())
            }
            None => {
                if let Some(i) = existing {
                    self.pending[i] = Some(key);
                    self.flush(&mut ring)
                } else {
                    let mut res = self.flush(&mut ring);
                    self.rings = self.rings.wrapping_add(1);
                    if let Err(e) = ring(key) {
                        if res.is_ok() {
                            res = Err(e);
                        }
                    }
                    res
                }
            }
        }
    }
    pub(crate) fn flush(&mut self, mut ring: impl FnMut(DoorbellKey) -> Result) -> Result {
        let len = usize::from(core::mem::replace(&mut self.pending_len, 0));
        let keys = core::mem::replace(&mut self.pending, [None; 2]);
        let hold = self.hold.take();
        let mut res = Ok(());
        for key in keys.into_iter().take(len).flatten() {
            self.rings = self.rings.wrapping_add(1);
            if let Err(e) = ring(key) {
                if res.is_ok() {
                    res = Err(e);
                }
            }
        }
        drop(hold);
        res
    }
    pub(crate) fn publish_classic(
        &mut self, ch: u32, defer: bool, hold: Option<H>, mut ring: impl FnMut(u32) -> Result,
    ) -> Result {
        if self.classic_cross_engine(ch) {
            self.flush_classic(&mut ring)?;
        }
        if defer && (self.classic_hold.is_some() || hold.is_some()) {
            self.classic_mask |= 1u8 << ch;
            if self.classic_hold.is_none() { self.classic_hold = hold; }
            return Ok(());
        }
        drop(hold);
        let mut res = Ok(());
        // Preserve FS-before-TA ordering when TA rings immediately after a deferred FS.
        if ch == 0 && (self.classic_mask & (1u8 << 1)) != 0 {
            self.classic_mask &= !(1u8 << 1);
            self.rings = self.rings.wrapping_add(1);
            res = ring(1);
        }
        self.classic_mask &= !(1u8 << ch);
        if res.is_ok() {
            self.rings = self.rings.wrapping_add(1);
            res = ring(ch);
        }
        if self.classic_mask == 0 {
            drop(self.classic_hold.take());
        }
        res
    }
    pub(crate) fn flush_classic(&mut self, mut ring: impl FnMut(u32) -> Result) -> Result {
        let mask = core::mem::replace(&mut self.classic_mask, 0);
        let hold = self.classic_hold.take();
        if mask == 0 {
            drop(hold);
            return Ok(());
        }
        let mut res = Ok(());
        // Ring FS (1) before TA (0) so FS barriers are armed before TA starts, then Compute (2).
        for ch in [1u32, 0u32, 2u32] {
            if (mask & (1u8 << ch)) != 0 {
                self.rings = self.rings.wrapping_add(1);
                if let Err(e) = ring(ch) {
                    if res.is_ok() { res = Err(e); }
                }
            }
        }
        drop(hold);
        res
    }
}

/// Whether SKSM render pairs submit onto the shared M5 work ring (`prio * 3 + 2`, `dm = 2`).
/// All M5 chips (including T8142/J813/J704) use the shared ring; G17P uses dedicated FS/TA rings.
#[inline]
pub(crate) const fn sksm_render_uses_shared_work_ring(is_m5: bool) -> bool {
    is_m5
}

/// Mailbox doorbell pipe (`dm` low bits of `0x83 | (prio << 2) | pipe`) for SKSM renders.
/// M5 Pro/Max/Ultra (`!j813`) ring pipe 2; G17P and T8142/J813/J704 (`j813`) ring pipe 0.
#[inline]
pub(crate) const fn sksm_render_doorbell_dm(is_m5: bool, j813: bool) -> u32 {
    if is_m5 && !j813 { 2 } else { 0 }
}

/// Whether an inline render `QueueConfig` carries `qos_update`, `context_update`, and a
/// completion seed. On steady J813 renders the config record is still emitted, but without
/// reloading identity or completion-seed state.
#[inline]
pub(crate) const fn sksm_render_cfg_identity_update(is_first: bool, needs_reconfig: bool) -> bool {
    is_first || needs_reconfig
}

/// Whether an inline compute `QueueConfig` carries `qos_update` (`+0x52`).
/// On M5 HAL300 (`is_m5 && !is_hal400`), every inline compute config updates QoS identity;
/// on G17P (`!is_m5`) and M6 HAL400 (`is_hal400`), `qos_update` is set on initial install
/// and whenever `needs_reconfig` is pending (context/owner/policy/VM rebind or recovery).
#[inline]
pub(crate) const fn sksm_compute_cfg_identity_update(
    is_m5: bool, is_hal400: bool, is_first: bool, needs_reconfig: bool,
) -> bool {
    if is_m5 && !is_hal400 {
        true
    } else {
        is_first || needs_reconfig
    }
}

/// Compute work-slot `first` and updated `started` ring mask for `prio`.
/// M5 tracks only the active priority ring so switching `prio A -> B -> A`
/// re-signals activation on return to `A`; older SKSM keeps the visited set.
#[inline]
pub(crate) const fn sksm_work_ring_activation(started: u8, prio: u8, is_m5: bool) -> (bool, u8) {
    let ring = 1u8 << (prio & 3);
    let first = (started & ring) == 0;
    let next = if is_m5 { ring } else { started | ring };
    (first, next)
}

/// Whether an M5 compute host-port transaction must rewrite the KSM queue
/// configuration before advancing.
#[inline]
pub(crate) const fn m5_compute_ksm_configure(
    is_first: bool, sleep_reconfig: bool, work_first: bool, registered: Option<u8>, prio: u8,
) -> bool {
    let matches = match registered {
        Some(p) => p == prio,
        None => false,
    };
    is_first || sleep_reconfig || work_first || !matches
}

/// Whether an M5 render pair KSM configuration rewrite must invalidate a
/// prior priority registration (`0x21080`/`0x21078`) before programming `prio`.
#[inline]
pub(crate) const fn m5_render_ksm_invalidate(registered: Option<u8>, prio: u8) -> bool {
    match registered {
        Some(p) => p != prio,
        None => false,
    }
}

pub(crate) fn may_defer_doorbell(
    batch: bool, target_busy: bool, next: Option<&DecodedCmd>, ends_run: bool,
) -> bool {
    batch && match next { Some(cmd) => target_busy && !cmd.has_timestamps, None => ends_run }
}

pub(crate) fn check_classic_target(
    geo: &ClassicGeometry, warn: impl FnOnce(&shim::RenderTargetBytes),
) -> Result {
    let (need, avail) = if geo.tilemap_bytes > CLASSIC_TILEMAP_BYTES as u64 {
        (geo.tilemap_bytes, CLASSIC_TILEMAP_BYTES as u64)
    } else if geo.tpc_bytes > CLASSIC_TPC_BYTES as u64 {
        (geo.tpc_bytes, CLASSIC_TPC_BYTES as u64)
    } else {
        return Ok(());
    };
    warn(&shim::RenderTargetBytes {
        tilemap: geo.tilemap_bytes,
        record: geo.tilemap_bytes,
        tpc: geo.tpc_bytes,
        need,
        avail,
    });
    Err(E2BIG)
}

/// Scratch for a clustered TA is live until that TA completes. Keep the existing
/// pool allocation but give consecutive passes distinct page-aligned slices.
/// The render pipe lock protects both this cursor and the pass stamp ring.
pub(crate) struct ClassicTilemaps {
    pub(super) next: u32,
    pub(super) spans: [(u32, u32); CLASSIC_RENDER_SLOTS],
    pub(super) history: [u8; CLASSIC_RENDER_SLOTS],
    pub(super) hist_len: usize,
    pub(super) hist_pos: usize,
}

impl ClassicTilemaps {
    pub(crate) const fn new() -> Self {
        Self {
            next: 0,
            spans: [(0, 0); CLASSIC_RENDER_SLOTS],
            history: [0; CLASSIC_RENDER_SLOTS],
            hist_len: 0,
            hist_pos: 0,
        }
    }

    pub(super) fn record_history(&mut self, slot: usize) {
        self.history[self.hist_pos] = slot as u8;
        self.hist_pos = (self.hist_pos + 1) % CLASSIC_RENDER_SLOTS;
        if self.hist_len < CLASSIC_RENDER_SLOTS {
            self.hist_len += 1;
        }
    }

    /// Called once per render, including passes that do not use clustered tiling.
    /// The caller has checked the layout against the mapped pool. Only the suffix
    /// of outstanding passes can still own bytes. Their TA stamps share a timeline,
    /// so the newest overlapping writer covers all older overlapping writers.
    pub(crate) fn reserve(
        &mut self, slot: usize, pending: usize, bytes: u64,
    ) -> (u64, Option<usize>) {
        if bytes == 0 {
            self.spans[slot] = (0, 0);
            self.record_history(slot);
            return (0, None);
        }
        let size = (bytes as u32).next_multiple_of(PAGE_SIZE as u32);
        let start = if pending == 0 || self.next + size > crate::vm::CLASSIC_CT_BYTES as u32 {
            0
        } else {
            self.next
        };
        let end = start + size;
        // The current slot has passed classic_pass_slot_retired, even when
        // retirement of its host fence lags behind the two device stamps.
        let mut idx = self.hist_pos;
        let mut owner = None;
        for _ in 0..pending.min(self.hist_len) {
            idx = if idx == 0 { CLASSIC_RENDER_SLOTS - 1 } else { idx - 1 };
            let prior = self.history[idx] as usize;
            if prior == slot {
                break;
            }
            let (lo, hi) = self.spans[prior];
            if lo < end && start < hi {
                owner = Some(prior);
                break;
            }
        }
        self.spans[slot] = (start, end);
        self.next = end;
        self.record_history(slot);
        (u64::from(start), owner)
    }
}

pub(crate) fn may_defer_classic_doorbell(
    engine_busy: bool, is_compute: bool, is_first: bool, next: Option<&DecodedCmd>, ends_run: bool,
) -> bool {
    if is_first {
        return false;
    }
    match next {
        Some(cmd) => {
            if !engine_busy && is_compute {
                return false;
            }
            let next_is_compute =
                cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
            next_is_compute == is_compute && !cmd.has_timestamps
        }
        None => engine_busy && ends_run,
    }
}

pub(crate) fn unlock_then_ring<G, P: DoorbellPort>(g: G, db: &mut DoorbellBatch<P>) {
    drop(g);
    db.flush();
}

/// Cap Classic render SubmitRecord coalescing at 24 passes (`3 x 8` TA/FS bursts): Classic 27.2
/// firmware pipelines up to 24 active scenes per wave before spilling onto an internal FS wait,
/// and `CLASSIC_RENDER_SLOTS = 48 = 2 x 24` double-buffers two full waves with zero slot stalls.
pub(crate) const CLASSIC_RENDER_COALESCE_MAX_CMDS: u32 = 24;
pub(crate) const CLASSIC_RENDER_COALESCE_MAX_RING_ENTRIES: u32 = 240;
pub(crate) const CLASSIC_COMPUTE_COALESCE_MAX_RING_ENTRIES: u32 = 240;

const _: () = {
    assert!(CLASSIC_RENDER_COALESCE_MAX_CMDS > 0);
    assert!(CLASSIC_RENDER_COALESCE_MAX_CMDS % 8 == 0);
    assert!(CLASSIC_RENDER_COALESCE_MAX_CMDS <= CLASSIC_RENDER_SLOTS as u32);
};

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct ClassicComputeSubmit {
    pub(crate) qinfo_va: u64,
    pub(crate) head: u16,
    pub(crate) event_id: u8,
    pub(crate) new_queue: bool,
    pub(crate) entries: u32,
    pub(crate) pipe_id: u32,
    pub(crate) seq: u64,
}

#[inline]
pub(crate) const fn can_coalesce_classic_compute(
    existing: &ClassicComputeSubmit, next: &ClassicComputeSubmit,
) -> bool {
    !next.new_queue
        && !existing.new_queue
        && existing.qinfo_va == next.qinfo_va
        && existing.event_id == next.event_id
        && existing.entries.saturating_add(next.entries)
            <= CLASSIC_COMPUTE_COALESCE_MAX_RING_ENTRIES
}

pub(super) struct PendingClassicCompute<R> {
    pub(super) rec: ClassicComputeSubmit,
    pub(super) room: R,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct ClassicRenderSubmit {
    pub(crate) fs_qinfo_va: u64,
    pub(crate) ta_qinfo_va: u64,
    pub(crate) fs_head: u16,
    pub(crate) ta_head: u16,
    pub(crate) fs_event_id: u8,
    pub(crate) ta_event_id: u8,
    pub(crate) new_queue: bool,
    pub(crate) ta_entries: u32,
    pub(crate) fs_entries: u32,
    pub(crate) pair_id: u32,
    pub(crate) seq: u64,
    // Queue-local compute ordinals covered by the pending TA and FS rings.
    pub(crate) ta_compute: u64,
    pub(crate) fs_compute: u64,
}

#[inline]
pub(crate) const fn can_coalesce_classic_render(
    existing: &ClassicRenderSubmit, next: &ClassicRenderSubmit, init_buffer: bool,
) -> bool {
    !init_buffer
        && !next.new_queue
        && !existing.new_queue
        && existing.pair_id == next.pair_id
        && existing.fs_qinfo_va == next.fs_qinfo_va
        && existing.ta_qinfo_va == next.ta_qinfo_va
        && existing.fs_event_id == next.fs_event_id
        && existing.ta_event_id == next.ta_event_id
        && existing.ta_entries.saturating_add(next.ta_entries)
            <= CLASSIC_RENDER_COALESCE_MAX_RING_ENTRIES
        && existing.fs_entries.saturating_add(next.fs_entries)
            <= CLASSIC_RENDER_COALESCE_MAX_RING_ENTRIES
}

pub(super) struct PendingClassicRender<R> {
    pub(super) rec: ClassicRenderSubmit,
    pub(super) fs_room: R,
    pub(super) ta_room: R,
    pub(super) cmds: u32,
}

pub(crate) trait DoorbellPort {
    type Hold;
    type Room;
    fn hold(&self) -> Option<Self::Hold>;
    fn ring(&self, key: DoorbellKey) -> Result;
    fn refused(&self, key: DoorbellKey, error: Error);
    fn enqueue_classic(
        &self, room: &mut Self::Room, qinfo_va: u64, head: u16, event_slot: u8, new_queue: bool,
        order: Option<(u32, u64)>,
    ) -> Result<u32>;
    fn enqueue_classic_render_pair(
        &self, fs_room: &mut Self::Room, ta_room: &mut Self::Room, rec: &ClassicRenderSubmit,
    ) -> Result<(u32, u32)> {
        let order = Some((rec.pair_id, rec.seq));
        let fs_ch = self.enqueue_classic(
            fs_room, rec.fs_qinfo_va, rec.fs_head, rec.fs_event_id, rec.new_queue, order,
        )?;
        let ta_ch = self.enqueue_classic(
            ta_room, rec.ta_qinfo_va, rec.ta_head, rec.ta_event_id, rec.new_queue, order,
        )?;
        Ok((fs_ch, ta_ch))
    }
    fn ring_classic(&self, ch: u32) -> Result;
    fn refused_classic(&self, ch: u32, error: Error);
}

pub(crate) struct DoorbellBatch<P: DoorbellPort> {
    pub(super) port: P,
    pub(super) state: DeferredDoorbell<P::Hold>,
    pub(super) classic_render_pending: Option<PendingClassicRender<P::Room>>,
    pub(super) classic_compute_pending: Option<PendingClassicCompute<P::Room>>,
}

impl<P: DoorbellPort> DoorbellBatch<P> {
    pub(crate) fn new(port: P) -> Self {
        Self {
            port,
            state: DeferredDoorbell::new(),
            classic_render_pending: None,
            classic_compute_pending: None,
        }
    }
    pub(crate) fn is_pending(&self) -> bool {
        self.state.is_pending()
            || self.classic_render_pending.is_some()
            || self.classic_compute_pending.is_some()
    }
    pub(crate) const fn rings(&self) -> u32 { self.state.rings() }
    pub(crate) fn note_hw_ring(&mut self) { self.state.note_hw_ring(); }
    pub(crate) fn has_classic_render_pending(&self) -> bool {
        self.classic_render_pending.is_some()
    }

    /// A wait gates all later entries on its ring. Each FS also waits for its own
    /// TA, so a TA wait covers both stages, but an FS wait never covers tiling.
    /// A compute submission flushes the pending render record before it changes
    /// the queue's compute log. Keep the proof local to that record.
    pub(crate) fn classic_render_compute_targets(
        &self, pair: u32, submitted: u64, targets: (Option<u64>, Option<u64>),
    ) -> (Option<u64>, Option<u64>) {
        let Some(pending) = &self.classic_render_pending else { return targets };
        let rec = &pending.rec;
        if rec.pair_id != pair || rec.seq != submitted {
            return targets;
        }
        let (ta, fs) = targets;
        (
            ta.filter(|&seq| seq > rec.ta_compute),
            fs.filter(|&seq| seq > rec.fs_compute.max(rec.ta_compute)),
        )
    }

    pub(super) fn enqueue_pending_classic_render(&mut self, defer_doorbell: bool) {
        let Some(mut p) = self.classic_render_pending.take() else { return; };
        let port = &self.port;
        match port.enqueue_classic_render_pair(&mut p.fs_room, &mut p.ta_room, &p.rec) {
            Ok((fs_ch, ta_ch)) => {
                self.state.mark_classic_pending(fs_ch);
                self.state.mark_classic_pending(ta_ch);
            }
            Err(e) => port.refused_classic(1, e),
        }
        drop(p.fs_room);
        drop(p.ta_room);
        if defer_doorbell && self.state.has_classic_hold() {
            return;
        }
        let mut classic_rang = None;
        let classic_rung = self.state.flush_classic(|ch| {
            classic_rang = Some(ch);
            port.ring_classic(ch)
        });
        if let (Err(error), Some(ch)) = (classic_rung, classic_rang) {
            port.refused_classic(ch, error);
        }
    }
    pub(super) fn enqueue_pending_classic_compute(&mut self, defer_doorbell: bool) {
        let Some(mut p) = self.classic_compute_pending.take() else { return; };
        let port = &self.port;
        match port.enqueue_classic(
            &mut p.room, p.rec.qinfo_va, p.rec.head, p.rec.event_id, p.rec.new_queue,
            Some((p.rec.pipe_id, p.rec.seq)),
        ) {
            Ok(ch) => self.state.mark_classic_pending(ch),
            Err(e) => port.refused_classic(2, e),
        }
        drop(p.room);
        if defer_doorbell && self.state.has_classic_hold() {
            return;
        }
        let mut classic_rang = None;
        let classic_rung = self.state.flush_classic(|ch| {
            classic_rang = Some(ch);
            port.ring_classic(ch)
        });
        if let (Err(error), Some(ch)) = (classic_rung, classic_rang) {
            port.refused_classic(ch, error);
        }
    }
    pub(super) fn flush_classic_render(&mut self) {
        self.enqueue_pending_classic_render(false);
    }
    pub(super) fn flush_classic_compute(&mut self) {
        self.enqueue_pending_classic_compute(false);
    }
    pub(crate) fn flush(&mut self) {
        let port = &self.port;
        let _ = self.state.flush(|key| {
            if let Err(error) = port.ring(key) {
                port.refused(key, error);
                return Err(error);
            }
            Ok(())
        });
        self.flush_classic_render();
        self.flush_classic_compute();
        let port = &self.port;
        let mut classic_rang = None;
        let classic_rung = self.state.flush_classic(|ch| {
            classic_rang = Some(ch);
            port.ring_classic(ch)
        });
        if let (Err(error), Some(ch)) = (classic_rung, classic_rang) {
            port.refused_classic(ch, error);
        }
    }
    pub(crate) fn publish(&mut self, key: DoorbellKey, defer: bool) {
        let port = &self.port;
        let hold = if defer { port.hold() } else { None };
        let _ = self.state.publish(key, hold, |k| {
            if let Err(error) = port.ring(k) {
                port.refused(k, error);
                return Err(error);
            }
            Ok(())
        });
    }
    pub(crate) fn publish_classic(&mut self, ch: u32, defer: bool) {
        if self.classic_render_pending.is_some()
            || self.classic_compute_pending.is_some()
            || self.state.classic_cross_engine(ch)
        {
            self.flush();
        }
        let port = &self.port;
        let hold = if defer && !self.state.has_classic_hold() { port.hold() } else { None };
        let defer_ok = defer && (self.state.has_classic_hold() || hold.is_some());
        let mut rang = ch;
        let rung = self.state.publish_classic(ch, defer_ok, hold, |c| {
            rang = c;
            port.ring_classic(c)
        });
        if let Err(error) = rung { port.refused_classic(rang, error); }
    }
    pub(crate) fn publish_classic_compute(
        &mut self, rec: ClassicComputeSubmit, mut room: P::Room,
        coalesce_tx: bool, defer_doorbell: bool,
    ) {
        if self.classic_render_pending.is_some() || self.state.classic_cross_engine(2) {
            self.flush();
        }
        if let Some(p) = self.classic_compute_pending.as_mut() {
            if can_coalesce_classic_compute(&p.rec, &rec) {
                p.rec.head = rec.head;
                p.rec.seq = rec.seq;
                p.rec.entries = p.rec.entries.saturating_add(rec.entries);
                drop(room);
                if !coalesce_tx {
                    self.enqueue_pending_classic_compute(defer_doorbell);
                }
                return;
            }
            self.flush_classic_compute();
        }
        if coalesce_tx && !rec.new_queue {
            let hold = if !self.state.has_classic_hold() { self.port.hold() } else { None };
            if self.state.has_classic_hold() || hold.is_some() {
                self.state.hold_classic(hold);
                self.classic_compute_pending = Some(PendingClassicCompute { rec, room });
                return;
            }
        }
        let ring_defer = defer_doorbell && !rec.new_queue;
        match self.port.enqueue_classic(
            &mut room, rec.qinfo_va, rec.head, rec.event_id, rec.new_queue,
            Some((rec.pipe_id, rec.seq)),
        ) {
            Ok(ch) => self.publish_classic(ch, ring_defer),
            Err(e) => self.port.refused_classic(2, e),
        }
    }
    pub(crate) fn publish_classic_render(
        &mut self, rec: ClassicRenderSubmit, mut fs_room: P::Room, mut ta_room: P::Room,
        coalesce_tx: bool, defer_doorbell: bool, init_buffer: bool,
    ) {
        if self.classic_compute_pending.is_some() || self.state.classic_cross_engine(1) {
            self.flush();
        }
        if let Some(p) = self.classic_render_pending.as_mut() {
            if p.cmds < CLASSIC_RENDER_COALESCE_MAX_CMDS
                && can_coalesce_classic_render(&p.rec, &rec, init_buffer)
            {
                p.rec.ta_compute = p.rec.ta_compute.max(rec.ta_compute);
                p.rec.fs_compute = p.rec.fs_compute.max(rec.fs_compute);
                p.rec.fs_head = rec.fs_head;
                p.rec.ta_head = rec.ta_head;
                p.rec.seq = rec.seq;
                p.rec.ta_entries = p.rec.ta_entries.saturating_add(rec.ta_entries);
                p.rec.fs_entries = p.rec.fs_entries.saturating_add(rec.fs_entries);
                p.cmds = p.cmds.saturating_add(1);
                drop(fs_room);
                drop(ta_room);
                if p.cmds >= CLASSIC_RENDER_COALESCE_MAX_CMDS {
                    self.enqueue_pending_classic_render(false);
                } else if !coalesce_tx {
                    self.enqueue_pending_classic_render(defer_doorbell);
                }
                return;
            }
            self.flush_classic_render();
        }
        if coalesce_tx && !init_buffer && !rec.new_queue {
            let hold = if !self.state.has_classic_hold() { self.port.hold() } else { None };
            if self.state.has_classic_hold() || hold.is_some() {
                self.state.hold_classic(hold);
                self.classic_render_pending =
                    Some(PendingClassicRender { rec, fs_room, ta_room, cmds: 1 });
                return;
            }
        }
        let ring_defer = defer_doorbell && !init_buffer && !rec.new_queue;
        // Emit FS before TA under one `classic_tx` lock inside `rp_guard` so TX heads stay
        // monotonic and FS barriers are armed before TA starts; only the RTKit doorbell may be
        // deferred past unlock.
        match self.port.enqueue_classic_render_pair(&mut fs_room, &mut ta_room, &rec) {
            Ok((fs_ch, ta_ch)) => {
                self.publish_classic(fs_ch, ring_defer);
                self.publish_classic(ta_ch, ring_defer);
            }
            Err(e) => self.port.refused_classic(1, e),
        }
    }
}

impl<P: DoorbellPort> Drop for DoorbellBatch<P> {
    fn drop(&mut self) { self.flush(); }
}

impl<'a> DoorbellPort for &'a Firmware {
    type Hold = KickGateGuard<'a>;
    type Room = RingRoom<'a>;
    fn hold(&self) -> Option<KickGateGuard<'a>> {
        let fw: &'a Firmware = self;
        fw.kick_gate(true).ok().flatten()
    }
    fn ring(&self, key: DoorbellKey) -> Result { self.ring_sksm_mailbox_doorbell(key.dm, key.prio) }
    fn refused(&self, key: DoorbellKey, error: Error) {
        let what = if key.compute { "compute doorbell refused" } else { "render doorbell refused" };
        self.published_or_lost(Err(error), what);
    }
    fn enqueue_classic(
        &self, room: &mut RingRoom<'a>, qinfo_va: u64, head: u16, event_slot: u8, new_queue: bool,
        order: Option<(u32, u64)>,
    ) -> Result<u32> {
        self.enqueue_classic_work_ordered(room, qinfo_va, head, event_slot, new_queue, order)
    }
    fn enqueue_classic_render_pair(
        &self, fs_room: &mut RingRoom<'a>, ta_room: &mut RingRoom<'a>, rec: &ClassicRenderSubmit,
    ) -> Result<(u32, u32)> {
        Firmware::enqueue_classic_render_pair(
            self, fs_room, ta_room,
            rec.fs_qinfo_va, rec.fs_head, rec.fs_event_id,
            rec.ta_qinfo_va, rec.ta_head, rec.ta_event_id,
            rec.new_queue, rec.pair_id, rec.seq,
        )
    }
    fn ring_classic(&self, ch: u32) -> Result { self.ring_classic_doorbell(ch) }
    fn refused_classic(&self, ch: u32, error: Error) {
        let what = match ch {
            0 => "TA doorbell refused",
            1 => "FS doorbell refused",
            _ => "compute doorbell refused",
        };
        self.published_or_lost(Err(error), what);
    }
}

pub(super) type KickDoorbells<'a> = DoorbellBatch<&'a Firmware>;

impl<'a> DoorbellBatch<&'a Firmware> {
    pub(super) fn kick_gate_with(
        &mut self, from_kick: bool, before_flush: impl FnOnce(),
    ) -> Result<Option<KickGateGuard<'a>>> {
        let fw: &'a Firmware = self.port;
        if self.is_pending() {
            if let Some(gate) = fw.kick_gate(true)? { return Ok(Some(gate)); }
            before_flush();
            self.flush();
        }
        fw.kick_gate(from_kick)
    }
}
