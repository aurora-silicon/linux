// SPDX-License-Identifier: GPL-2.0-only

//! Deferred kick planning, FIFO backlog, replay ordering, engine settling, and worker loop.

use super::*;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub(crate) enum KeepReason {
    Waits = 0,
    Inputs = 1,
    BehindEngine = 2,
    Window = 3,
    Pool = 4,
    TsBarrier = 5,
    Build = 6,
    FwSettle = 7,
    Barrier = 8,
    Room = 9,
    ClassicSlot = 10,
    Replay = 11,
}

pub(crate) const LANES: usize = 2;
pub(crate) const LANE_RENDER: usize = 0;
pub(crate) const LANE_COMPUTE: usize = 1;
pub(crate) const BACKLOG_WN_BATCH_CAP: usize = 16;

pub(crate) const fn backlog_wn_batch_cap(is_m5: bool, lane: usize, render_pairs: usize) -> usize {
    let limit = wn_batch_limit(is_m5);
    let cap = if lane == LANE_RENDER {
        let pairs = if render_pairs > 1 { render_pairs } else { 1 };
        limit * pairs
    } else {
        limit
    };
    if cap > BACKLOG_WN_BATCH_CAP { BACKLOG_WN_BATCH_CAP } else { cap }
}

#[allow(clippy::too_many_arguments)]
pub(crate) const fn backlog_wn_chain_allowed(
    has_replay: bool,
    has_ts_writes: bool,
    doorbell_pending: bool,
    open_has_outputs: bool,
    fw_waits_untaken: bool,
    batch_len: usize,
    cap: usize,
    same_lane_nonempty: bool,
) -> bool {
    !has_replay
        && !has_ts_writes
        && doorbell_pending
        && !open_has_outputs
        && !fw_waits_untaken
        && batch_len + 1 < cap
        && same_lane_nonempty
}

pub(super) struct CompletedBacklog {
    pub(super) d: Deferred,
    pub(super) comp: [Option<Fence>; COMPUTE_CHANNELS_MAX],
    pub(super) rend: [Option<Fence>; RENDER_PAIRS_MAX],
    pub(super) foreign: [Option<Fence>; FOREIGN_TS_MAX],
}

pub(crate) fn kept_lane_mask(parts: &[PlannedPart]) -> u8 {
    let mut mask = 0u8;
    for p in parts {
        if p.lane < LANES {
            mask |= 1u8 << p.lane;
        }
    }
    mask
}
#[derive(Clone, Copy, Debug)]
pub(crate) enum After {
    Part(usize),
    Seq(u64),
}

/// What the parts of one kept kick share.
#[pin_data]
pub(crate) struct KickParts {
    pub(super) left: core::sync::atomic::AtomicU32,
    pub(super) error: core::sync::atomic::AtomicI32,
    #[pin]
    pub(super) waits: Mutex<KickWaits>,
    /// The budget units of `waits`, which live as long as the last part.
    pub(super) _charge: BudgetCharge,
}

/// The fences every part of one kick waits for. One list for all parts: a kick can have thousands
/// of both, so a copy per part would be their product.
pub(super) struct KickWaits {
    pub(super) waits: KVec<Fence>,
    pub(super) inputs: KVec<Fence>,
    pub(super) failed: bool,
}

impl KickParts {
    pub(crate) fn new(
        parts: usize, waits: KVec<Fence>, inputs: KVec<Fence>, budget: &Arc<QueueBudget>,
    ) -> Result<Arc<Self>> {
        let charge = budget.charge(waits.len() + inputs.len());
        Arc::pin_init(
            pin_init!(Self {
                left: core::sync::atomic::AtomicU32::new(parts as u32),
                error: core::sync::atomic::AtomicI32::new(0),
                waits <- new_mutex!(KickWaits { waits, inputs, failed: false }),
                _charge: charge,
            }),
            GFP_KERNEL,
        )
    }

    /// The next host wait of the kick. A wait that is over is dropped for all parts, its error
    /// kept for the parts that ask later.
    pub(crate) fn next_wait(&self, failed: &mut bool) -> Option<Fence> {
        let mut shared = self.waits.lock();
        let KickWaits { waits, failed: any, .. } = &mut *shared;
        let next = next_wait(&mut None, waits, any);
        *failed |= *any;
        next
    }

    /// Gives a part that is about to run its own list of the inputs still pending. It may hand
    /// them to the firmware or turn them into host waits, which differs from part to part.
    ///
    /// Runs on the backlog worker, so it must not reclaim. Without memory for a copy, it returns
    /// one pending input to wait for on the host instead of copying the list.
    pub(crate) fn copy_inputs(&self, into: &mut KVec<Fence>, failed: &mut bool) -> Option<Fence> {
        let mut shared = self.waits.lock();
        let KickWaits { inputs, failed: any, .. } = &mut *shared;
        drop_signalled(inputs, any);
        *failed |= *any;
        if inputs.is_empty() { return None; }
        if into.reserve(inputs.len(), GFP_NOWAIT).is_err() {
            return inputs.last().cloned();
        }
        for f in inputs.iter() { let _ = into.push_within_capacity(f.clone()); }
        None
    }
}

pub(crate) struct PlannedPart {
    pub(crate) lane: usize,
    pub(crate) cmds: KVVec<DecodedCmd>,
    pub(super) gate: Option<Fence>,
    pub(crate) after: Option<After>,
    pub(super) why: (KeepReason, usize),
}

/// Whether a KICK has to wait for a fence, so that all of it goes to the backlog.
pub(super) fn waits_first(waits: &[Fence], inputs: &[Fence]) -> bool {
    !waits.is_empty() || !inputs.is_empty()
}

pub(crate) struct KeepPlan {
    pub(crate) parts: KVVec<PlannedPart>,
    pub(crate) classic_cmds: Option<KVVec<DecodedCmd>>,
    pub(super) open: [Option<usize>; LANES],
    pub(super) newest: [Option<usize>; LANES],
    pub(crate) held: [bool; LANES],
    pub(super) kept: usize,
    /// Memory for the fences of the commands this kick publishes.
    pub(crate) fences: KVVec<StampMemory>,
}

impl KeepPlan {
    pub(crate) fn new(held: [bool; LANES]) -> Self {
        Self {
            parts: KVVec::new(), classic_cmds: None, open: [None; LANES],
            newest: [None; LANES], held, kept: 0, fences: KVVec::new(),
        }
    }
    // Commands are published under the queue mutex, where reclaim could wait for an earlier
    // fence of the same queue. Allocate during the unlocked scan, while a refusal still leaves
    // the kick untouched. The fences are made later, in the order of publication. A queue has
    // no more commands in flight than its stamp slots hold, so do not allocate for more.
    #[inline(never)]
    pub(crate) fn reserve_fences(&mut self, count: usize) -> Result {
        let count = count.min((COMPUTE_CHANNELS_MAX + RENDER_PAIRS_MAX) * fence::STAMP_RING_SIZE);
        self.fences.reserve(count, GFP_KERNEL)?;
        for _ in 0..count {
            self.fences.push(StampMemory::new(GFP_KERNEL)?, GFP_KERNEL)?;
        }
        Ok(())
    }
    // Both Classic engines share a single part. Reserve large kicks during the unlocked
    // scan, before either a whole kick or a blocked suffix can be retained.
    pub(crate) fn reserve_classic(&mut self, count: usize) -> Result {
        let per_page = kernel::page::PAGE_SIZE / core::mem::size_of::<DecodedCmd>();
        if count > KICK_BATCH.min(per_page) {
            self.parts.reserve(1, GFP_KERNEL)?;
            self.classic_cmds = Some(KVVec::with_capacity(count, GFP_KERNEL)?);
        }
        Ok(())
    }
    pub(super) fn is_empty(&self) -> bool { self.parts.is_empty() }
    pub(crate) fn ensure_part(&mut self, why: (KeepReason, usize)) -> Result {
        if self.is_empty() {
            self.parts.push(
                PlannedPart { lane: LANE_RENDER, cmds: KVVec::new(), gate: None, after: None, why },
                GFP_KERNEL,
            )?;
        }
        Ok(())
    }
    #[inline(never)]
    pub(crate) fn keep(
        &mut self, lane: usize, cmd: &DecodedCmd, gate: Option<Fence>, why: (KeepReason, usize),
        after: Option<After>,
    ) -> Result {
        // `prepare_kick_unlocked` refused larger kicks, but userspace can rewrite the ring since.
        if self.kept >= BUDGET_COMMANDS { return Err(EINVAL); }
        self.kept += 1;
        let open = self.open.get(lane).copied().flatten().filter(|_| after.is_none());
        let i = match open {
            Some(i) => i,
            None => {
                let cmds = self.classic_cmds.as_mut().map(core::mem::take).unwrap_or_default();
                let part = PlannedPart { lane, cmds, gate, after, why };
                if self.classic_cmds.is_some() {
                    self.parts.push_within_capacity(part).map_err(|_| EINVAL)?;
                } else {
                    self.parts.push(part, GFP_KERNEL)?;
                }
                let i = self.parts.len() - 1;
                if let (Some(o), Some(n)) = (self.open.get_mut(lane), self.newest.get_mut(lane)) {
                    *o = Some(i);
                    *n = Some(i);
                }
                i
            }
        };
        let cmds = &mut self.parts.get_mut(i).ok_or(EINVAL)?.cmds;
        if self.classic_cmds.is_some() {
            // Userspace can rewrite the ring between scans. Never outgrow the reservation.
            if cmds.len() == cmds.capacity() { return Err(EINVAL); }
            DecodedCmd::push_into_capacity(cmds, cmd)?;
        } else {
            // Split lanes have data-dependent part sizes. The queue mutex can sleep and
            // callers flush pending doorbells before planning.
            DecodedCmd::push_growing(cmds, cmd)?;
        }
        if let Some(h) = self.held.get_mut(lane) {
            *h = true;
        }
        Ok(())
    }
    pub(crate) fn after_other(&mut self, lane: usize, backlog_seq: Option<u64>) -> Option<After> {
        let o = LANES - 1 - lane;
        if let Some(i) = self.newest.get(o).copied().flatten() {
            if let Some(open) = self.open.get_mut(o) {
                *open = None;
            }
            return Some(After::Part(i));
        }
        backlog_seq.map(After::Seq)
    }
}

pub(super) struct Deferred {
    pub(super) waits: KVec<Fence>,
    pub(super) inputs: KVec<Fence>,
    pub(super) gate: Option<Fence>,
    pub(super) gate_fails: bool,
    pub(super) failed: bool,
    pub(super) no_query_access: bool,
    pub(super) cmds: KVVec<DecodedCmd>,
    pub(super) next: usize,
    pub(super) out: Option<Fence>,
    pub(super) replay: KVec<Replayed>,
    pub(super) parked_at: u64,
    pub(super) lane: usize,
    pub(super) seq: u64,
    pub(super) after: Option<(usize, u64)>,
    pub(super) nowait_retries: u8,
    pub(super) ts_writes: KVec<(u32, KBox<TsDropNode>)>,
    pub(super) parts: Option<Arc<KickParts>>,
    /// The waits and inputs in `parts` still apply to this part.
    pub(super) shared_waits: bool,
    /// Per-queue pending command/fence budget units released when this deferred entry drops.
    pub(super) _charge: BudgetCharge,
}

// Each restart set is FIFO within one physical pair. Restore logical
// render order across pairs before publishing either set. Move parked
// fences and producer references with the command, leaving an already
// consumed prefix alone. No allocations under the queue lock.
#[inline(never)]
pub(super) fn swap_replay_elem<T>(a: &mut T, b: &mut T) {
    core::mem::swap(a, b);
}

#[inline(never)]
pub(super) fn shift_replay_left_one<T>(slice: &mut [T]) {
    for i in 1..slice.len() {
        let (left, right) = slice.split_at_mut(i);
        swap_replay_elem(&mut left[i - 1], &mut right[0]);
    }
}

pub(super) fn merge_render_replays<C, R>(
    front: &mut [C], saved: &mut [R], tail: &mut [C], pending: &mut [R],
    order: impl Fn(&C) -> u64,
) {
    // Insert one front item at a time into the sorted tail. The smallest
    // item replaces it. Both runs are bounded by the per-pair ring depth.
    for (cmd, state) in front.iter_mut().zip(saved.iter_mut()) {
        let n = tail.partition_point(|c| order(c) < order(cmd));
        if n == 0 { continue; }
        swap_replay_elem(cmd, &mut tail[0]);
        swap_replay_elem(state, &mut pending[0]);
        shift_replay_left_one(&mut tail[..n]);
        shift_replay_left_one(&mut pending[..n]);
    }
}

pub(super) fn order_render_replays(backlog: &mut Fifo<Deferred>) {
    // A second reset may leave several short, partly consumed batches.
    // Finish each prefix against every remaining run. Comparing neighbours
    // alone cannot move enough entries through a shorter intervening run.
    let pending = &mut backlog.slots[backlog.head..];
    let count = pending.iter().take_while(|d| d.as_ref()
        .is_some_and(|d| !d.failed && d.next < d.replay.len())).count();
    let mut runs = &mut pending[..count];
    while let Some((current, rest)) = runs.split_first_mut() {
        let Some(front) = current.as_mut() else { break; };
        for tail in rest.iter_mut().flatten() {
            merge_render_replays(
                &mut front.cmds[front.next..], &mut front.replay[front.next..],
                &mut tail.cmds[tail.next..], &mut tail.replay[tail.next..], |c| c.rseq,
            );
        }
        runs = rest;
    }
}

pub(super) struct Replayed {
    // A recycled sibling has a different stamp and fence namespace.
    pub(super) sibling: Option<Arc<StampSlot>>,
    pub(super) parked: Parked,
    pub(super) producers: [Option<Fence>; 2],
}

pub(crate) struct RestartList {
    pub(super) buf: [u8; 384],
    pub(super) len: usize,
}

impl RestartList {
    pub(crate) const fn new() -> Self {
        Self { buf: [0; 384], len: 0 }
    }
    pub(crate) fn push(&mut self, m: &SetMember, retained: bool) {
        let g = m.group;
        let what = if m.released { 'x' } else if !g.innocent {
            'F'
        } else if g.ran { 'R' } else if g.lost { 'L' } else if g.abandoned { 'D' } else { 'W' };
        let star = if g.exhausted { "*" } else { "" };
        let q = if retained { "" } else { "?" };
        let _ =
            core::fmt::Write::write_fmt(self, format_args!(" {}:{}{}{}", m.stamp, what, star, q));
    }
    pub(crate) fn as_str(&self) -> &str {
        self.buf.get(..self.len).and_then(|b| core::str::from_utf8(b).ok()).unwrap_or("")
    }
}

impl core::fmt::Write for RestartList {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        const MORE: &[u8] = b" ...";
        let room = self.buf.len() - MORE.len();
        if self.len > room { return Err(core::fmt::Error); }
        let take = s.len().min(room - self.len);
        let (Some(dst), Some(src)) = (
            self.buf.get_mut(self.len..self.len + take), s.as_bytes().get(..take),
        ) else { return Err(core::fmt::Error); };
        dst.copy_from_slice(src);
        self.len += take;
        if take < s.len() {
            if let Some(dst) = self.buf.get_mut(self.len..self.len + MORE.len()) {
                dst.copy_from_slice(MORE);
                self.len += MORE.len();
            }
            return Err(core::fmt::Error);
        }
        Ok(())
    }
}

impl Deferred {
    pub(super) fn copy_batch(&self, cmds: &mut KVVec<DecodedCmd>) -> Result<bool> {
        for cmd in self.cmds.iter().skip(self.next).take(KICK_BATCH) {
            DecodedCmd::push_into_capacity(cmds, cmd)?;
        }
        Ok(self.next + cmds.len() == self.cmds.len())
    }

    pub(super) fn pending_wait(&mut self) -> Option<Fence> {
        let own = next_wait_gated(&mut self.gate, self.gate_fails, &mut self.waits, &mut self.failed);
        if own.is_some() || !self.shared_waits { return own; }
        self.parts.as_ref()?.next_wait(&mut self.failed)
    }

    /// Call once `pending_wait` has nothing left. Returns a host wait if the shared inputs
    /// could not be copied without reclaim.
    pub(super) fn take_shared_inputs(&mut self) -> Option<Fence> {
        if !self.shared_waits { return None; }
        if let Some(wait) =
            self.parts.as_ref().and_then(|p| p.copy_inputs(&mut self.inputs, &mut self.failed))
        {
            return Some(wait);
        }
        self.shared_waits = false;
        None
    }
}

#[cfg(CONFIG_KUNIT = "y")]
#[inline(never)]
pub(crate) fn drain_classic_for_test(part: PlannedPart) -> Result<(usize, usize)> {
    let mut backlog = Fifo::with_capacity(1)?;
    let mut batch = KVVec::with_capacity(KICK_BATCH, GFP_KERNEL)?;
    let budget = QueueBudget::new()?;
    let units = deferred_budget_units(part.cmds.len(), 0, 0);
    let d = Deferred {
        waits: KVec::new(), inputs: KVec::new(), gate: part.gate, gate_fails: false, failed: false,
        no_query_access: false, cmds: part.cmds, next: 0, out: None, replay: KVec::new(),
        parked_at: 0, lane: part.lane, seq: 0, after: None, nowait_retries: 0,
        ts_writes: KVec::new(), parts: None, shared_waits: false, _charge: budget.charge(units),
    };
    backlog.push_back(d).map_err(|_| EINVAL)?;
    let mut head = backlog.pop_front().ok_or(EINVAL)?;
    let mut first = 0;
    loop {
        batch.clear();
        let drained = head.copy_batch(&mut batch)?;
        if batch.is_empty() { return Err(EINVAL); }
        if head.next == 0 { first = batch.len(); }
        for cmd in batch.iter() {
            let src = head.cmds.get(head.next).ok_or(EINVAL)?;
            if (cmd.end_cons, cmd.rseq, cmd.cseq) != (src.end_cons, src.rseq, src.cseq) {
                return Err(EINVAL);
            }
            head.next += 1;
        }
        if drained { break; }
    }
    let total = head.next;
    drop(head);
    if budget.used() != 0 { return Err(EINVAL); }
    Ok((first, total))
}

/// A kept part of a kick with several, as the backlog worker sees it.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) struct PartForTest(pub(super) Deferred);

#[cfg(CONFIG_KUNIT = "y")]
impl PartForTest {
    pub(crate) fn new(parts: &Arc<KickParts>, budget: &Arc<QueueBudget>) -> Self {
        Self(Deferred {
            waits: KVec::new(), inputs: KVec::new(), gate: None, gate_fails: false, failed: false,
            no_query_access: false, cmds: KVVec::new(), next: 0, out: None, replay: KVec::new(),
            parked_at: 0, lane: 0, seq: 0, after: None, nowait_retries: 0, ts_writes: KVec::new(),
            parts: Some(parts.clone()), shared_waits: true, _charge: budget.charge(0),
        })
    }
    pub(crate) fn wait(&mut self) -> Option<Fence> { self.0.pending_wait() }
    pub(crate) fn failed(&self) -> bool { self.0.failed }
    /// Takes the shared inputs and returns how many the part holds.
    pub(crate) fn take_inputs(&mut self) -> Result<usize> {
        if self.0.take_shared_inputs().is_some() { return Err(ENOMEM); }
        Ok(self.0.inputs.len())
    }
}

/// Moves the value out of `b` and keeps the memory for the next one.
pub(crate) fn unbox<T>(b: KBox<T>) -> (T, KBox<MaybeUninit<T>>) {
    let raw = KBox::into_raw(b).cast::<MaybeUninit<T>>();
    // SAFETY: `raw` comes from `KBox::into_raw()`, and `MaybeUninit<T>` has the layout of `T`.
    let slot = unsafe { KBox::from_raw(raw) };
    // SAFETY: the box held a valid value. It is read once, as `slot` does not drop it.
    let v = unsafe { slot.assume_init_read() };
    (v, slot)
}

pub(crate) struct Fifo<T> {
    pub(super) slots: KVVec<Option<T>>,
    pub(super) head: usize,
}

pub(super) const FIFO_KEEP: usize = 64;

impl<T> Fifo<T> {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn new() -> Self {
        Self { slots: KVVec::new(), head: 0 }
    }
    pub(crate) fn with_capacity(cap: usize) -> Result<Self> {
        Ok(Self { slots: KVVec::with_capacity(cap, GFP_KERNEL)?, head: 0 })
    }
    pub(crate) fn is_empty(&self) -> bool { self.head == self.slots.len() }
    pub(crate) fn len(&self) -> usize { self.slots.len().saturating_sub(self.head) }
    pub(crate) fn first(&self) -> Option<&T> { self.slots.get(self.head).and_then(Option::as_ref) }
    pub(crate) fn first_mut(&mut self) -> Option<&mut T> {
        self.slots.get_mut(self.head).and_then(Option::as_mut)
    }
    pub(crate) fn iter(&self) -> impl Iterator<Item = &T> {
        self.slots[self.head..].iter().flatten()
    }
    pub(crate) fn reserve(&mut self) -> Result { self.reserve_for(1) }
    pub(super) fn reserve_for(&mut self, n: usize) -> Result {
        if self.is_empty() {
            self.slots.clear();
            self.head = 0;
        } else if self.head > FIFO_KEEP && 2 * self.head >= self.slots.len() {
            self.slots.retain(|s| s.is_some());
            self.head = 0;
        }
        Ok(self.slots.reserve(n, GFP_KERNEL)?)
    }
    pub(crate) fn needs_grow(&self, n: usize) -> Option<usize> {
        let live = self.len();
        let need = live.saturating_add(n);
        if self.slots.capacity().saturating_sub(self.slots.len()) >= n { return None; }
        Some(need.max(self.slots.capacity().saturating_mul(2)).max(FIFO_KEEP))
    }
    pub(crate) fn grow_into(&mut self, mut new_slots: KVVec<Option<T>>) -> KVVec<Option<T>> {
        if new_slots.capacity() < self.len() { return new_slots; }
        let mut old = core::mem::take(&mut self.slots);
        let head = core::mem::replace(&mut self.head, 0);
        for v in old.drain_all().skip(head).flatten() {
            let _ = new_slots.push_within_capacity(Some(v));
        }
        self.slots = new_slots;
        old
    }
    pub(crate) fn trim(&mut self) {
        if self.is_empty() && self.slots.capacity() > FIFO_KEEP {
            self.slots = KVVec::new();
            self.head = 0;
        }
    }
    pub(crate) fn push_back(&mut self, v: T) -> Result<(), T> {
        match self.slots.push_within_capacity(Some(v)) {
            Ok(()) => Ok(()),
            Err(PushError(v)) => v.map_or(Ok(()), Err),
        }
    }
    pub(crate) fn push_front(&mut self, v: T) -> Result<(), T> {
        if let Some(h) = self.head.checked_sub(1) {
            if let Some(slot) = self.slots.get_mut(h) {
                *slot = Some(v);
                self.head = h;
                return Ok(());
            }
        }
        match self.slots.insert_within_capacity(0, Some(v)) {
            Ok(()) => Ok(()),
            Err(InsertError::IndexOutOfBounds(v) | InsertError::OutOfCapacity(v)) => {
                v.map_or(Ok(()), Err)
            }
        }
    }
    pub(crate) fn put_back(&mut self, v: T) {
        if let Some(h) = self.head.checked_sub(1) {
            if let Some(slot) = self.slots.get_mut(h) {
                *slot = Some(v);
                self.head = h;
                return;
            }
        }
        let _ = self.slots.insert_within_capacity(0, Some(v));
    }
    pub(crate) fn pop_front(&mut self) -> Option<T> {
        let v = self.slots.get_mut(self.head)?.take();
        self.head += 1;
        v
    }
}

pub(super) const ABANDON_GRACE_NS: u64 = 2_000_000;
pub(super) const KEPT_COMPUTE_NS: u64 = 300_000_000;
pub(super) const REPLAY_STALL_NS: u64 = 10_000_000_000;

/// Tier 3 kicks submit synchronously: an empty backlog pass always ends idle.
pub(super) const TIER3_EMPTY_BACKLOG_NEXT: Next = Next::Idle;

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const fn tier3_empty_backlog_terminates() -> bool {
    matches!(TIER3_EMPTY_BACKLOG_NEXT, Next::Idle)
}

pub(crate) enum Next {
    Done,
    Idle,
    Wait(Fence),
    Wait2(Fence, Fence),
    Retry,
    Later,
}

pub(crate) fn requeue_next(blocker: Option<&Fence>, other_pending: bool) -> Next {
    match blocker {
        Some(_) if other_pending => Next::Done,
        Some(f) => Next::Wait(f.clone()),
        None => Next::Retry,
    }
}

pub(super) fn blocked_next(blocker: Option<&Fence>, reason: KeepReason, reselect: bool) -> Next {
    if blocker.is_none() && reason == KeepReason::Replay { return Next::Done; }
    requeue_next(blocker, reselect)
}

pub(crate) fn finish_backlog_pass<G, P: DoorbellPort>(
    g: G, db: &mut DoorbellBatch<P>, published: bool, arm: impl FnOnce(),
) {
    unlock_then_ring(g, db);
    if published { arm(); }
}


#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum BacklogArmAction {
    Done,
    RetryNow,
    Kick,
}

pub(crate) const fn backlog_arm_action(
    is_wait: bool, armed: bool, needs_kick: bool, retries_left: u8,
) -> BacklogArmAction {
    if is_wait {
        if armed {
            BacklogArmAction::Done
        } else if retries_left > 0 { BacklogArmAction::RetryNow } else { BacklogArmAction::Kick }
    } else if needs_kick { BacklogArmAction::Kick } else { BacklogArmAction::Done }
}

/// # Safety
///
/// `ctx` is the [`Queue`] the worker was made for (`shim::Backlog::new`), which stops the worker
/// before it goes (`close_backlog`).
pub(super) unsafe extern "C" fn backlog_work(ctx: *mut core::ffi::c_void) {
    // SAFETY: `ctx` is the queue, which stops the worker before it goes (`close_backlog`).
    let q = unsafe { &*ctx.cast::<Queue>() };
    let mut retries_left = 1u8;
    loop {
        let next = q.publish_backlog();
        match next {
            Next::Retry => fsleep(q.retry_delay()),
            Next::Later => fsleep(Delta::from_micros((ABANDON_GRACE_NS / 1000) as i64)),
            _ => {}
        }
        let g = q.inner.lock();
        let Some(w) = g.worker.as_ref() else { return; };
        let (is_wait, armed, needs_kick) = match next {
            Next::Wait(f) => (true, w.arm(0, &f), false),
            Next::Wait2(a, b) => (true, w.arm(0, &a) & w.arm(1, &b), false),
            Next::Retry | Next::Later => (false, false, true),
            Next::Done | Next::Idle => (false, false, false),
        };
        match backlog_arm_action(is_wait, armed, needs_kick, retries_left) {
            BacklogArmAction::Done => return,
            BacklogArmAction::RetryNow => { retries_left -= 1; drop(g); }
            BacklogArmAction::Kick => { w.kick(); return; }
        }
    }
}

impl Queue {
    #[inline(never)]
    pub(super) fn pop_backlog_head(
        &self, g: &mut QueueInner, replay_from: Option<u64>, published: u64, fw_waits: &mut FwWaits,
    ) -> Result<core::result::Result<KBox<Deferred>, (Next, Option<(KBox<Deferred>, Error)>)>> {
        let waits_for_replay = |cmd: &DecodedCmd| {
            replay_from.is_some() && render_compute_hold(cmd, published, replay_from)
                    == Some(KeepReason::Replay)
        };
        let done = g.lane_done;
        let empty: [bool; LANES] =
            core::array::from_fn(|l| g.backlog.get(l).is_none_or(Fifo::is_empty));
        let mut waiting: [Option<Fence>; LANES] = [const { None }; LANES];
        let mut chosen = None;
        let rend0_busy = if self.spec.is_classic() {
            self.vm.latest_classic_render_fence().is_some()
        } else {
            self.render_stamp_slot.in_flight() > 0
        };
        let rend1_busy = g.render_sibling.as_ref().is_some_and(|s| s.slot.in_flight() > 0);
        let g17p_own_qid = (!self.spec.is_m5_family() && !self.spec.is_classic())
            .then(|| g.sksm_compute.as_ref().map(|sc| sc.qid)).flatten();
        for (lane, (backlog, wait)) in g.backlog.iter_mut().zip(waiting.iter_mut()).enumerate() {
            let Some(first) = backlog.first_mut() else { continue; };
            if replay_from.is_some() && lane == LANE_RENDER
                && first.cmds.get(first.next).is_some_and(waits_for_replay) {
                continue;
            }
            if let Some((o, seq)) = first.after {
                let ended = done.get(o).is_some_and(|d| *d >= seq);
                if !ended && !empty.get(o).copied().unwrap_or(true) { continue; }
            }
            if let Some(f) = first.pending_wait() {
                *wait = Some(f);
                continue;
            }
            let is_first_compute = first.next < first.cmds.len()
                && first.cmds[first.next].pkt_type
                    == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
            let max_waits = if first.next >= first.cmds.len() {
                0
            } else {
                let local_render_busy = is_first_compute
                    && ring::render_target(&first.cmds[first.next]).is_some()
                    && (rend0_busy || rend1_busy);
                backlog_max_fw_waits(
                    self.spec.is_m5_family(), self.spec.is_classic(),
                    self.spec.firmware_render_cross_waits(), is_first_compute, local_render_busy,
                )
            };
            let own_qid = if is_first_compute {
                if self.spec.is_classic() { Some(self.event_id) } else { g17p_own_qid }
            } else {
                None
            };
            let no_query_access =
                deferred_no_query_access(first.no_query_access, &first.cmds[first.next..]);
            if let Some(f) = first.take_shared_inputs() {
                *wait = Some(f);
                continue;
            }
            settle_inputs_max(
                &mut first.inputs, &mut first.waits, &mut first.failed, max_waits, own_qid,
                no_query_access, fw_waits, self.vm.id, self.fw.reset_generation(),
            );
            if let Some(f) = first.pending_wait() {
                *wait = Some(f);
                continue;
            }
            chosen = Some(lane);
            break;
        }
        let Some(lane) = chosen else {
            if empty.iter().all(|e| *e) {
                for b in g.backlog.iter_mut() { b.trim(); }
                if self.spec.is_classic() { self.fw.classic_forget_waiter(self.id); }
                return Ok(Err((Next::Idle, None)));
            }
            let [a, b] = waiting;
            let next = match (a, b) {
                (Some(a), Some(b)) => Next::Wait2(a, b),
                (Some(f), None) | (None, Some(f)) => Next::Wait(f),
                (None, None) => Next::Retry,
            };
            return Ok(Err((next, None)));
        };
        let backlog = g.backlog.get_mut(lane).ok_or(EINVAL)?;
        if backlog.is_empty() { return Err(EINVAL); }
        let slot = g.head_box.take().ok_or(EINVAL)?;
        let first = slot.write(backlog.pop_front().ok_or(EINVAL)?);
        if first.failed {
            g.part_ended(&first);
            g.prune_mesh_tickets();
            return Ok(Err((Next::Done, Some((first, ECANCELED)))));
        }
        if !first.replay.is_empty() {
            let stalled = fence::now_ns().saturating_sub(first.parked_at) >= REPLAY_STALL_NS;
            let error = if g.destroyed || g.worker.is_none() {
                Some(ECANCELED)
            } else if stalled { Some(ENODATA) } else { None };
            if let Some(e) = error {
                g.part_ended(&first);
                g.prune_mesh_tickets();
                return Ok(Err((Next::Done, Some((first, e)))));
            }
        }
        Ok(Ok(first))
    }
    #[inline(never)]
    pub(super) fn try_pop_same_lane_backlog_head(
        &self, g: &mut QueueInner, lane: usize, fw_waits: &mut FwWaits,
    ) -> Option<KBox<Deferred>> {
        if g.head_box.is_none() || g.destroyed || !self.fw.is_healthy() || self.vm.is_faulted() {
            return None;
        }
        let done = g.lane_done;
        let empty: [bool; LANES] =
            core::array::from_fn(|l| g.backlog.get(l).is_none_or(Fifo::is_empty));
        let rend0_busy = if self.spec.is_classic() {
            self.vm.latest_classic_render_fence().is_some()
        } else {
            self.render_stamp_slot.in_flight() > 0
        };
        let rend1_busy = g.render_sibling.as_ref().is_some_and(|s| s.slot.in_flight() > 0);
        let g17p_own_qid = (!self.spec.is_m5_family() && !self.spec.is_classic())
            .then(|| g.sksm_compute.as_ref().map(|sc| sc.qid))
            .flatten();
        {
            let first = g.backlog.get_mut(lane)?.first_mut()?;
            if first.failed
                || !first.replay.is_empty()
                || !first.ts_writes.is_empty()
                || first.next >= first.cmds.len()
            {
                return None;
            }
            if let Some((o, seq)) = first.after {
                let ended = done.get(o).is_some_and(|d| *d >= seq);
                if !ended && !empty.get(o).copied().unwrap_or(true) {
                    return None;
                }
            }
            if first.pending_wait().is_some() || first.failed {
                return None;
            }
            let first_cmd = &first.cmds[first.next];
            if first_cmd.has_timestamps {
                return None;
            }
            let is_first_compute = first_cmd.pkt_type
                == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
            if (lane == LANE_COMPUTE) != is_first_compute {
                return None;
            }
            if is_first_compute
                && compute_needs_ts_barrier(true, first_cmd.compute.compute_flags)
            {
                return None;
            }
            let has_render_target =
                is_first_compute && ring::render_target(first_cmd).is_some();
            if first.take_shared_inputs().is_some() || first.failed {
                return None;
            }
            fw_waits.clear();
            let max_waits = if !self.spec.firmware_cross_waits() {
                0
            } else {
                let local_render_busy = has_render_target && (rend0_busy || rend1_busy);
                backlog_max_fw_waits(
                    self.spec.is_m5_family(),
                    self.spec.is_classic(),
                    self.spec.firmware_render_cross_waits(),
                    is_first_compute,
                    local_render_busy,
                )
            };
            let own_qid = if is_first_compute {
                if self.spec.is_classic() { Some(self.event_id) } else { g17p_own_qid }
            } else {
                None
            };
            let no_query_access =
                deferred_no_query_access(first.no_query_access, &first.cmds[first.next..]);
            settle_inputs_max(
                &mut first.inputs,
                &mut first.waits,
                &mut first.failed,
                max_waits,
                own_qid,
                no_query_access,
                fw_waits,
                self.vm.id,
                self.fw.reset_generation(),
            );
            if first.pending_wait().is_some() || first.failed {
                fw_waits.clear();
                return None;
            }
        }
        let backlog = g.backlog.get_mut(lane)?;
        let item = backlog.pop_front()?;
        let slot = g.head_box.take()?;
        Some(slot.write(item))
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn chain_completed_backlog(
        &self,
        g: &mut QueueInner,
        completed_batch: &mut KVec<CompletedBacklog>,
        head: &mut Option<KBox<Deferred>>,
        fw_waits: &mut FwWaits,
        db_pending: bool,
        open_has_outputs: bool,
    ) -> bool {
        let Some(h_ref) = head.as_ref() else {
            return false;
        };
        let cur_lane = h_ref.lane;
        let cap = backlog_wn_batch_cap(self.spec.is_m5_family(), cur_lane, self.render_pairs)
            .min(completed_batch.capacity());
        let same_lane_nonempty = g.backlog.get(cur_lane).is_some_and(|b| !b.is_empty());
        if !backlog_wn_chain_allowed(
            !h_ref.replay.is_empty(),
            !h_ref.ts_writes.is_empty(),
            db_pending,
            open_has_outputs,
            fw_waits.untaken(),
            completed_batch.len(),
            cap,
            same_lane_nonempty,
        ) {
            return false;
        }
        let Some(h) = head.take() else {
            return false;
        };
        g.part_ended(&h);
        let comp = self.compute_pending_of(g);
        let rend = self.render_pending_of(g);
        let foreign = g.foreign_ts_writers.snapshot_pending();
        let (d, slot) = unbox(h);
        g.head_box = Some(slot);
        let _ = completed_batch.push_within_capacity(CompletedBacklog {
            d, comp, rend, foreign,
        });
        if let Some(next_h) = self.try_pop_same_lane_backlog_head(g, cur_lane, fw_waits) {
            *head = Some(next_h);
            return true;
        }
        false
    }
    #[inline(never)]
    pub(super) fn finish_completed_backlog(&self, mut batch: KVec<CompletedBacklog>) {
        for cb in batch.drain_all() {
            self.resolve_deferred(cb.d, cb.comp, cb.rend, cb.foreign, None);
        }
        self.inner.lock().completed_backlog = batch;
    }
    #[inline(never)]
    pub(super) fn finish_deferred_and_batch(
        &self, mut batch: KVec<CompletedBacklog>, h: KBox<Deferred>, err: Option<Error>,
    ) {
        for cb in batch.drain_all() {
            self.resolve_deferred(cb.d, cb.comp, cb.rend, cb.foreign, None);
        }
        let (h, slot) = unbox(h);
        let (comp, rend, foreign) = {
            let mut g = self.inner.lock();
            g.head_box = Some(slot);
            g.completed_backlog = batch;
            (
                self.compute_pending_of(&g),
                self.render_pending_of(&g),
                g.foreign_ts_writers.snapshot_pending(),
            )
        };
        self.resolve_deferred(h, comp, rend, foreign, err);
    }
    #[inline(never)]
    pub(super) fn resolve_boxed_deferred(
        &self, d: KBox<Deferred>, comp: [Option<Fence>; COMPUTE_CHANNELS_MAX],
        rend: [Option<Fence>; RENDER_PAIRS_MAX], foreign: [Option<Fence>; FOREIGN_TS_MAX],
        err: Option<Error>,
    ) {
        let (d, slot) = unbox(d);
        self.inner.lock().head_box = Some(slot);
        self.resolve_deferred(d, comp, rend, foreign, err);
    }
    #[inline(never)]
    pub(super) fn requeue_boxed(g: &mut QueueInner, h: KBox<Deferred>) {
        let (h, slot) = unbox(h);
        g.head_box = Some(slot);
        Self::requeue(g, h);
    }
    #[inline(never)]
    pub(super) fn finish_deferred_boxed(&self, h: KBox<Deferred>, err: Option<Error>) {
        let (h, slot) = unbox(h);
        self.inner.lock().head_box = Some(slot);
        self.finish_deferred(h, err);
    }

    #[allow(clippy::too_many_arguments)]
    pub(super) fn trace_keep(
        &self, cmd: Option<&DecodedCmd>, why: (KeepReason, usize), awaited: Option<&Fence>,
    ) {
        let compute = cmd
            .is_some_and(|c| c.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        let (qid, depth) = if compute {
            (
                self.classic_compute.as_ref().map_or(self.qid(), |c| c.lease.qid),
                self.stamp_slot.in_flight(),
            )
        } else if self.spec.is_classic() {
            self.vm.classic_render_trace_info_trylock().unwrap_or((self.qid(), 0))
        } else {
            (self.qid(), self.render_stamp_slot.in_flight())
        };
        shim::trace_keep(
            self.id, qid, u8::from(compute), why.1 as u32, why.0 as u8, awaited,
            depth as u32,
        );
    }
    pub(super) fn lane(&self, cmd: &DecodedCmd) -> usize {
        if !self.spec.is_classic()
            && cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 {
            LANE_COMPUTE
        } else { LANE_RENDER }
    }
    pub(super) fn cross_hold(
        &self, g: &QueueInner, cmd: &DecodedCmd, lane: usize, replay_from: Option<u64>,
    ) -> Option<KeepReason> {
        if self.spec.is_classic() { return None; }
        if lane == LANE_COMPUTE {
            return ring::render_target(cmd).filter(|&t| t > g.renders_published)
                .map(|_| KeepReason::Barrier);
        }
        render_compute_hold(cmd, g.computes_published, replay_from)
    }
    pub(super) fn plan_cmd(
        &self, plan: &mut KeepPlan, g: &QueueInner, cmd: &mut DecodedCmd,
        seq: (&mut u64, &mut u64), why: (KeepReason, &mut usize),
    ) -> Result {
        let (renders, computes) = seq;
        let (reason, index) = why;
        ring::number(cmd, renders, computes);
        let lane = self.lane(cmd);
        let o = LANES - 1 - lane;
        let after = if plan.held.get(o).copied().unwrap_or(false)
            && self.cross_hold(g, cmd, lane, None).is_some()
        {
            plan.after_other(lane, g.newest_seq(o))
        } else { None };
        let r = if after.is_some() { KeepReason::Barrier } else { reason };
        plan.keep(lane, cmd, None, (r, *index), after)?;
        *index += 1;
        Ok(())
    }
    #[inline(never)]
    pub(super) fn plan_decoded(
        &self, plan: &mut KeepPlan, g: &mut QueueInner, cmds: &mut [DecodedCmd], prod: u32,
        why: (KeepReason, &mut usize),
    ) -> Result {
        let (reason, index) = why;
        let mut renders = g.ring_renders;
        let mut computes = g.ring_computes;
        for cmd in cmds.iter_mut() {
            self.plan_cmd(plan, g, cmd, (&mut renders, &mut computes), (reason, index))?;
        }
        plan.ensure_part((reason, *index))?;
        g.ring_renders = renders;
        g.ring_computes = computes;
        g.advance_cons(prod);
        Ok(())
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn plan_ring(
        &self, plan: &mut KeepPlan, g: &mut QueueInner, span: (u32, u32),
        why: (KeepReason, &mut usize), ring_view: ring::RingView, ring_mask: u32,
        render_limits: &ring::RenderLimits, compute_resources: Option<&ring::PlanResources<'_>>,
        pkt_buf: &mut [u8], cmd: &mut DecodedCmd,
    ) -> Result {
        let (mut cons, prod) = span;
        let (reason, index) = why;
        let mut renders = g.ring_renders;
        let mut computes = g.ring_computes;
        while let Some(is_nop) = ring::read_next_into(
            ring_view, ring_mask, &mut cons, prod, pkt_buf, render_limits, compute_resources, cmd,
        )? {
            self.plan_fits(cmd)?;
            if is_nop { continue; }
            self.plan_cmd(plan, g, cmd, (&mut renders, &mut computes), (reason, index))?;
        }
        plan.ensure_part((reason, *index))?;
        g.ring_renders = renders;
        g.ring_computes = computes;
        g.advance_cons(prod);
        Ok(())
    }
    #[inline(never)]
    pub(super) fn plan_blocked(
        &self, plan: &mut KeepPlan, g: &mut QueueInner, cmds: &[DecodedCmd],
        b: (usize, u32, Option<Fence>, KeepReason), index: &mut usize,
    ) -> Result {
        let (ci, _, gate, reason) = b;
        let cmd = cmds.get(ci).ok_or(EINVAL)?;
        plan.keep(self.lane(cmd), cmd, gate, (reason, *index), None)?;
        g.took(cmd);
        g.advance_cons(cmd.end_cons);
        *index += 1;
        Ok(())
    }
    // A wait left over after submission needs a part even without any remaining commands.
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn keep_suffix(
        &self, g: &mut QueueInner, plan: &mut KeepPlan, index: usize,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, fw_waits: &mut FwWaits,
        no_query_access: bool, out: &mut OutFenceLease<'_>,
    ) -> Result<Fence> {
        plan.ensure_part((KeepReason::Waits, index))?;
        self.keep_parts(
            g, plan, KVec::new(), KVec::new(), prepared_ts, fw_waits, no_query_access, out,
        )
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn keep_parts(
        &self, g: &mut QueueInner, plan: &mut KeepPlan, mut waits: KVec<Fence>,
        mut inputs: KVec<Fence>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, fw_waits: &mut FwWaits,
        no_query_access: bool, out: &mut OutFenceLease<'_>,
    ) -> Result<Fence> {
        if out.fence.is_none() { return Err(ENOMEM); }
        fw_waits.drain_into(&mut inputs)?;
        let mut per_lane = [0usize; LANES];
        for p in plan.parts.iter() {
            if let Some(n) = per_lane.get_mut(p.lane) {
                *n += 1;
            }
        }
        for (b, n) in g.backlog.iter_mut().zip(per_lane) {
            if n > 0 { b.reserve_for(n)?; }
        }
        let n = plan.parts.len();
        let mut shared_wait = None;
        let shared = if n > 1 {
            shared_wait = waits.last().or(inputs.last()).cloned();
            let (w, i) = (core::mem::take(&mut waits), core::mem::take(&mut inputs));
            Some(KickParts::new(n, w, i, &self.budget)?)
        } else { None };
        // One part has no intra-kick edges and can take the timestamp vector directly.
        let split = if n > 1 { n } else { 0 };
        let mut seqs = KVVec::with_capacity(split, GFP_KERNEL)?;
        let mut ts_vecs = KVVec::with_capacity(split, GFP_KERNEL)?;
        for p in plan.parts.iter().take(split) {
            let want_ts = if prepared_ts.is_empty() {
                0
            } else { p.cmds.iter().filter(|c| c.has_timestamps).count() };
            let v = if want_ts > 0 { KVec::with_capacity(want_ts, GFP_KERNEL)? } else {
                KVec::new()
            };
            let _ = ts_vecs.push_within_capacity(v);
        }
        let fence = out.fence.take().ok_or(ENOMEM)?.defer();
        if self.spec.firmware_cross_waits() {
            g.kept_seq += 1;
            let lanes = kept_lane_mask(&plan.parts);
            shim::out_keep_lanes(&fence, self.vm.id, u64::from(self.id) + 1, lanes, g.kept_seq);
        }
        let was_idle: [bool; LANES] =
            core::array::from_fn(|l| g.backlog.get(l).is_none_or(Fifo::is_empty));
        let mut ts_vecs = ts_vecs.into_iter();
        for p in plan.parts.drain_all() {
            // Empty if the parts share them.
            let (w, i) = (core::mem::take(&mut waits), core::mem::take(&mut inputs));
            let mut ts_writes = ts_vecs.next().unwrap_or_else(|| core::mem::take(prepared_ts));
            let seq = g.lane_seq.get(p.lane).copied().ok_or(EINVAL)?;
            if let Some(s) = g.lane_seq.get_mut(p.lane) {
                *s += 1;
            }
            let after = p.after.and_then(|a| match a {
                After::Part(j) => seqs.get(j).copied(),
                After::Seq(s) => Some((LANES - 1 - p.lane, s)),
            });
            if n > 1 { let _ = seqs.push_within_capacity((p.lane, seq)); }
            let wait = p.gate.as_ref().or(w.last()).or(i.last()).or(shared_wait.as_ref());
            self.trace_keep(p.cmds.first(), p.why, wait);
            if !prepared_ts.is_empty() {
                for cmd in p.cmds.iter() {
                    if cmd.has_timestamps {
                        if let Some(pos) = prepared_ts.iter().position(|(c, _)| *c == cmd.end_cons)
                        {
                            let entry = prepared_ts.swap_remove(pos);
                            let _ = ts_writes.push_within_capacity(entry);
                        }
                    }
                }
            }
            // A blocked suffix can retain the entire Classic reservation.
            let retained = if plan.classic_cmds.is_some() {
                p.cmds.capacity()
            } else { p.cmds.len() };
            let units = deferred_budget_units(retained, w.len(), i.len());
            let d = Deferred {
                waits: w, inputs: i, gate_fails: p.gate.is_some() && p.why.0 == KeepReason::Replay,
                gate: p.gate, failed: false, no_query_access, cmds: p.cmds,
                next: 0, out: Some(fence.clone()), replay: KVec::new(), parked_at: 0, lane: p.lane,
                seq, after, nowait_retries: 0, ts_writes, parts: shared.clone(),
                shared_waits: shared.is_some(),
                _charge: self.budget.charge(units),
            };
            if let Some(backlog) = g.backlog.get_mut(p.lane) { let _ = backlog.push_back(d); }
        }
        if was_idle.iter().zip(per_lane).any(|(idle, n)| *idle && n > 0) {
            if let Some(w) = g.worker.as_ref() { w.kick(); }
        }
        Ok(fence)
    }
    #[inline(never)]
    pub(super) fn kept_outputs(
        &self, kept: Result<Fence>, published: bool, outputs: &mut KickOutputs,
        out: &mut OutFenceLease<'_>,
    ) -> Result<Next> {
        match kept {
            Ok(fence) => {
                outputs.published = false;
                if published { self.fw.arm_progress_watchdog(); }
                outputs.attach(
                    fence, Some(&self.progress_timeline), self.spec.is_m5_family(), false, None,
                )?;
                Ok(Next::Done)
            }
            Err(e) => self.kick_failed(e, published, outputs, out).map(|()| Next::Done),
        }
    }
    pub(super) fn requeue(g: &mut QueueInner, h: Deferred) {
        let lane = h.lane.min(LANES - 1);
        if let Some(b) = g.backlog.get_mut(lane) { b.put_back(h); }
    }
    pub(super) fn finish_deferred(&self, d: Deferred, error: Option<Error>) {
        let (comp, rend, foreign) = self.pending();
        self.resolve_deferred(d, comp, rend, foreign, error);
    }
    #[inline(never)]
    pub(super) fn resolve_deferred(
        &self, mut d: Deferred, comp: [Option<Fence>; COMPUTE_CHANNELS_MAX],
        rend: [Option<Fence>; RENDER_PAIRS_MAX], foreign: [Option<Fence>; FOREIGN_TS_MAX],
        error: Option<Error>,
    ) {
        let ts_writes = core::mem::take(&mut d.ts_writes);
        let next = d.next;
        for mut r in d.replay.into_iter().skip(next) {
            if let Some(ts) = r.parked.timestamps.take() { self.stamp_slot.defer_timestamps(ts); }
            r.parked.fence.set_error(error.unwrap_or(ECANCELED));
            r.parked.fence.signal();
        }
        for (_, ts) in ts_writes { self.stamp_slot.defer_timestamps(ts); }
        let Some(out) = d.out else { return; };
        let mut error = error;
        if let Some(p) = d.parts.as_ref() {
            if let Some(e) = error {
                let _ = p.error
                        .compare_exchange(0, e.to_errno(), Ordering::AcqRel, Ordering::Acquire);
            }
            if p.left.fetch_sub(1, Ordering::AcqRel) > 1 { return; }
            let e = p.error.load(Ordering::Acquire);
            error = (e != 0).then(|| Error::from_errno(e));
        }
        let mut leaves = [core::ptr::null_mut(); OUT_LEAVES];
        for (leaf, f) in leaves.iter_mut().zip(core::iter::Iterator::chain(
            core::iter::Iterator::chain(comp.iter(), rend.iter()), foreign.iter(),
        )) {
            *leaf = f.as_ref().map_or(core::ptr::null_mut(), |f| f.raw());
        }
        if error.is_some() {
            // SAFETY: the VM pins the status page. Other queues can clear this aligned
            // word concurrently. Publish the failure before signaling any output.
            unsafe {
                core::sync::atomic::AtomicU32::from_ptr(
                    &raw mut (*self.vm.status_page_ptr()).deferred_ok,
                ).store(0, Ordering::Release);
            }
        }
        shim::out_resolve(&out, &leaves, error);
    }

    /// How long to wait before a retry. Tier 3 recovery holds submissions until the GPU has
    /// drained, which can take seconds.
    fn retry_delay(&self) -> Delta {
        if self.spec.is_tier3() && self.fw.tier3_recovering() {
            Delta::from_millis(5)
        } else {
            Delta::from_micros(50)
        }
    }

    pub(super) fn publish_backlog(&self) -> Next {
        let Some(reg) = self.dev.registration_guard() else {
            self.cancel_backlog(ENODEV);
            return Next::Idle;
        };
        if let Some(next) = self.close_for_open_client() { return next; }
        let _resident = match self.vm.enter_gpu(&reg) {
            Ok(lease) => lease,
            Err(e) => {
                // Repopulating shmem can fail under sustained pressure.
                // Resolve deferred fences and leave the VM closed for the
                // next explicit submission instead of spinning the worker.
                self.cancel_backlog(e);
                return Next::Idle;
            }
        };
        if let Some(next) = self.settle_restart() { return next; }
        if !self.spec.is_classic_or_tier3() {
            self.reset_stale_cold_hib_graphs();
            if self.ensure_backlog_sksm_graphs(&reg).is_err() {
                self.cancel_backlog(EIO);
                return Next::Idle;
            }
        }
        let _pool_claim = self.claim_g17p_submit();
        loop {
            let mut outputs = KickOutputs::default();
            let mut out = OutFenceLease::empty(self);
            let mut no_ts = KVec::new();
            match self.kick_core(
                &mut KeepPlan::new([false; LANES]), None, &mut [], None, false, &mut FwWaits::new(),
                KVec::new(), KVec::new(), &mut no_ts, &mut outputs, &mut out, false,
            ) {
                Ok(Next::Done) => continue,
                Ok(next) => return next,
                Err(_) => return Next::Retry,
            }
        }
    }
    pub(super) fn settle_restart(&self) -> Option<Next> {
        if self.spec.is_classic_or_tier3() || self.spec.is_m5_family() { return None; }
        let mut next = None;
        for (engine, slot) in [
            (RETAINED_COMPUTE, &self.stamp_slot), (RETAINED_RENDER, &self.render_stamp_slot),
        ] {
            if let Some(n) = self.settle_engine(engine, slot) { next = Some(n); }
        }
        if self.render_pairs > 1 {
            let sibling = self.inner.lock().render_sibling.as_ref().map(|s| s.slot.clone());
            if let Some(slot) = sibling {
                if let Some(n) = self.settle_engine(RETAINED_SIBLING, &slot) { next = Some(n); }
            }
        }
        next
    }
    #[inline(never)]
    pub(super) fn settle_engine(&self, engine: usize, slot: &Arc<StampSlot>) -> Option<Next> {
        let lane = if engine == RETAINED_COMPUTE { LANE_COMPUTE } else { LANE_RENDER };
        let Some(kept_at) = slot.kept_since() else {
            slot.watch_restart(false);
            return None;
        };
        if self.fw.is_classic_recovering() { return Some(Next::Later); }
        let now = fence::now_ns();
        let mut g = self.inner.lock();
        if engine == RETAINED_SIBLING && !g.render_sibling.as_ref()
            .is_some_and(|s| core::ptr::eq(&*s.slot, &**slot)) {
            return None;
        }
        let (ring_drained, cursors, ring_count) = match engine {
            RETAINED_COMPUTE => match g.sksm_compute.as_ref() {
                Some(c) => {
                    let cur = c.item_cursors();
                    (cur.0 == cur.2 && cur.1 == cur.2, [cur, (0, 0, 0)], 1)
                }
                None => (false, [(0, 0, 0); 2], 0),
            },
            RETAINED_RENDER => match g.sksm_render.as_ref() {
                Some(r) => {
                    let cur = r.item_cursors();
                    (
                        cur[0].0 == cur[0].2 && cur[0].1 == cur[0].2
                            && cur[1].0 == cur[1].2 && cur[1].1 == cur[1].2,
                        cur,
                        2,
                    )
                }
                None => (false, [(0, 0, 0); 2], 0),
            },
            RETAINED_SIBLING => match g.render_sibling.as_ref() {
                Some(s) => {
                    let cur = s.graph.item_cursors();
                    (
                        cur[0].0 == cur[0].2 && cur[0].1 == cur[0].2
                            && cur[1].0 == cur[1].2 && cur[1].1 == cur[1].2,
                        cur,
                        2,
                    )
                }
                None => (false, [(0, 0, 0); 2], 0),
            },
            _ => (false, [(0, 0, 0); 2], 0),
        };
        let what = if engine == RETAINED_COMPUTE { "compute" } else { "render" };
        let mut members = core::mem::take(&mut g.replay_members);
        members.clear();
        slot.restart_set(&mut members, ring_drained);
        let set = || members.iter().filter(|m| !m.released);
        if let Some(ran) = set().take_while(|m| m.group.innocent && m.group.ran).last() {
            let through = ran.published;
            if engine == RETAINED_SIBLING {
                if let Some(s) = g.render_sibling.as_mut() { s.drain_wait_since = 0; }
            } else if let Some(d) = g.drain_wait_since.get_mut(engine) {
                *d = 0;
            }
            g.replay_members = members;
            drop(g);
            slot.release_kept(through, ring_drained);
            return Some(Next::Later);
        }
        let timers = if engine == RETAINED_SIBLING {
            g.render_sibling.as_mut().map(|s| (&mut s.replay_seen, &mut s.drain_wait_since))
        } else {
            let QueueInner { replay_seen, drain_wait_since, .. } = &mut *g;
            replay_seen.get_mut(engine).zip(drain_wait_since.get_mut(engine))
        };
        let Some((seen, drain_since)) = timers else {
            g.replay_members = members;
            return None;
        };
        let decision = fence::decide_replay(set().map(|m| m.group));
        let words = set().find_map(|m| m.words);
        match decision {
            ReplayDecision::Wait => {
                *seen = 0;
                let waiting_drain = set().any(|m| m.waiting_ring_drain);
                let live_uncovered = set().any(|m| m.live_uncovered);
                let kept_compute = set().any(|m| m.kept_compute);
                match g17p_wait_action(
                    waiting_drain, live_uncovered, kept_compute, now, kept_at, drain_since,
                ) {
                    G17pWaitAction::Watch => {
                        g.replay_members = members;
                        slot.watch_restart(true);
                        return None;
                    }
                    G17pWaitAction::PollLater => {
                        g.replay_members = members;
                        return Some(Next::Later);
                    }
                    G17pWaitAction::FailKeptCompute => {
                        g.replay_members = members;
                        drop(g);
                        if waiting_drain {
                            self.fw.note_recovery_drain(
                                self.qid(), self.vm.asid(), what,
                                "timed out waiting for ring drain", cursors, ring_count,
                            );
                        }
                        slot.fail_kept_compute(ECANCELED);
                        self.fw.maybe_clear_pmp_gpu_busy();
                        return Some(Next::Later);
                    }
                    G17pWaitAction::FailCancelledDrain => {
                        g.replay_members = members;
                        drop(g);
                        self.fw.note_recovery_drain(
                            self.qid(), self.vm.asid(), what,
                            "timed out waiting for ring drain", cursors, ring_count,
                        );
                        slot.fail_kept_recovery_cancelled(ECANCELED);
                        self.fw.maybe_clear_pmp_gpu_busy();
                        return Some(Next::Later);
                    }
                }
            }
            ReplayDecision::Refuse => {
                *seen = 0;
                *drain_since = 0;
                g.replay_members = members;
                drop(g);
                slot.release_kept(u64::MAX, ring_drained);
                return None;
            }
            ReplayDecision::Replay | ReplayDecision::Fail => {
                *drain_since = 0;
            }
        }
        if *seen == 0 || now.saturating_sub(*seen) < ABANDON_GRACE_NS {
            if *seen == 0 {
                *seen = now;
            }
            g.replay_members = members;
            return Some(Next::Later);
        }
        if members.iter().any(|m| m.released) {
            g.replay_members = members;
            return Some(Next::Later);
        }
        *seen = 0;
        let had_recov_cancelled = slot.has_recovery_cancelled();
        let mut cmds: KVVec<DecodedCmd> = KVVec::new();
        let mut replay: KVec<Replayed> = KVec::new();
        let mut parked: KVec<Parked> = KVec::new();
        let exhausted = set().next().is_some_and(|m| m.group.exhausted);
        let ready = decision == ReplayDecision::Replay && !exhausted
            && set().all(|m| g.retained(engine, m.stamp).is_some())
            && cmds.reserve(members.len(), GFP_KERNEL).is_ok()
            && replay.reserve(members.len(), GFP_KERNEL).is_ok()
            && parked.reserve(fence::STAMP_RING_SIZE, GFP_KERNEL).is_ok() && g.backlog
                .get_mut(lane).is_some_and(|b| b.reserve().is_ok());
        if !ready {
            let mut list = RestartList::new();
            for m in members.iter() { list.push(m, g.retained(engine, m.stamp).is_some()); }
            let count = members.len();
            g.replay_members = members;
            drop(g);
            if had_recov_cancelled {
                self.fw.note_recovery_drain(
                    self.qid(), self.vm.asid(), what, "settled to fail", cursors, ring_count,
                );
            }
            slot.abort_all(ENODATA);
            self.fw.maybe_clear_pmp_gpu_busy();
            let how = if exhausted { "were published again too often and fail" } else {
                "cannot all run again in order and fail"
            };
            self.fw.note_restart_replay(
                self.qid(), self.vm.asid(), count, what, how, list.as_str(), words,
            );
            return None;
        }
        g.replay_members = members;
        slot.take_set(&mut parked);
        for p in parked {
            let Some(r) = g.retained(engine, p.stamp) else {
                p.fence.set_error(ENODATA);
                p.fence.signal();
                continue;
            };
            let producers = r.producers.clone();
            if DecodedCmd::push_into_capacity(&mut cmds, &r.cmd).is_err() {
                p.fence.set_error(ENODATA);
                p.fence.signal();
                continue;
            }
            if let Err(back) = replay.push_within_capacity(Replayed {
                sibling: (engine == RETAINED_SIBLING).then(|| slot.clone()),
                parked: p,
                producers,
            }) {
                cmds.pop();
                back.0.parked.fence.set_error(ENODATA);
                back.0.parked.fence.signal();
            }
        }
        let n = cmds.len();
        let seq = g.lane_done.get(lane).copied().unwrap_or(0);
        let d = Deferred {
            waits: KVec::new(), inputs: KVec::new(), gate: None, gate_fails: false, failed: false,
            no_query_access: false, cmds, next: 0, out: None, replay, parked_at: now, lane, seq,
            after: None, nowait_retries: 0, ts_writes: KVec::new(), parts: None,
            shared_waits: false,
            _charge: self.budget.charge(n.saturating_mul(BUDGET_COMMAND_UNITS)),
        };
        let pushed = match g.backlog.get_mut(lane) { Some(b) => b.push_front(d), None => Err(d), };
        if let Err(d) = pushed {
            let comp = self.compute_pending_of(&g);
            let rend = self.render_pending_of(&g);
            let foreign = g.foreign_ts_writers.snapshot_pending();
            drop(g);
            self.resolve_deferred(d, comp, rend, foreign, Some(ENODATA));
            self.fw.note_restart_replay(
                self.qid(), self.vm.asid(), n, what, "are published again", "", words,
            );
            return None;
        }
        if lane == LANE_RENDER && self.render_pairs > 1 {
            order_render_replays(&mut g.backlog[lane]);
        }
        g.prune_mesh_tickets();
        drop(g);
        if had_recov_cancelled {
            self.fw.note_recovery_drain(
                self.qid(), self.vm.asid(), what, "drained for replay", cursors, ring_count,
            );
        }
        self.fw.note_restart_replay(
            self.qid(), self.vm.asid(), n, what, "are published again", "", words,
        );
        None
    }
    pub(super) fn cancel_backlog(&self, error: Error) {
        loop {
            let (d, comp, rend, foreign) = {
                let mut g = self.inner.lock();
                let next = g.backlog[0].pop_front().or_else(|| g.backlog[1].pop_front());
                let Some(d) = next else {
                    g.mesh_ticket = [None, None];
                    drop(g);
                    if self.spec.is_classic() { self.fw.classic_forget_waiter(self.id); }
                    return;
                };
                g.prune_mesh_tickets();
                (
                    d, self.compute_pending_of(&g), self.render_pending_of(&g),
                    g.foreign_ts_writers.snapshot_pending(),
                )
            };
            self.resolve_deferred(d, comp, rend, foreign, Some(error));
        }
    }
    pub(super) fn close_backlog(&self) {
        for slot in [&self.stamp_slot, &self.render_stamp_slot] {
            slot.set_replay_worker(core::ptr::null_mut());
            slot.release_kept(u64::MAX, false);
        }
        let (worker, sibling) = {
            let mut g = self.inner.lock();
            let sibling = g.render_sibling.as_ref().filter(|s| !s.retained.is_empty())
                .map(|s| s.slot.clone());
            (g.worker.take(), sibling)
        };
        if let Some(slot) = sibling {
            slot.set_replay_worker(core::ptr::null_mut());
            slot.release_kept(u64::MAX, false);
        }
        drop(worker);
        // Replay slots are released and the worker is joined. An empty
        // queue has no work that could justify restoring an idle VM.
        if !self.inner.lock().kept_any() {
            if self.spec.is_classic() { self.fw.classic_forget_waiter(self.id); }
            return;
        }
        let deadline = crate::fence::now_ns().saturating_add(1_000_000_000);
        loop {
            let left_ms = deadline.saturating_sub(crate::fence::now_ns()) / 1_000_000;
            match self.publish_backlog() {
                Next::Idle => return,
                _ if left_ms == 0 => break,
                Next::Wait(f) | Next::Wait2(f, _) => {
                    if shim::fence_wait(f.raw(), left_ms as u32).is_err() { break; }
                }
                Next::Retry => fsleep(self.retry_delay()),
                Next::Later | Next::Done => fsleep(Delta::from_micros(50)),
            }
        }
        self.cancel_backlog(ECANCELED);
        if self.spec.is_classic() { self.fw.classic_forget_waiter(self.id); }
    }
}
