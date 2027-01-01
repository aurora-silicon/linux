// SPDX-License-Identifier: GPL-2.0-only

//! Hang watchdog, progress tracking, blame verdicts, fault readout, and fail-stop.

use super::*;

const G17P_RECOVERY_PHASE_OFF: usize = 0x340 + 0x4900;

const M5_RECOVERY_PHASE_OFF: usize = 0x340 + 0x4ae0;

pub(super) const CLASSIC_RECOVERY_PHASE_OFF: usize = 0x18000 + 0x5190;

/// Whether a valid GPU fault address (`finfo & 1 != 0`) lies in the shared G17P wide pool window
/// (render pools, grown compute pools, and second-graph pools on non-M5 SKSM silicon).
#[inline]
pub(crate) fn fault_va_in_g17p_wide_pool(is_m5: bool, fault_va: u64) -> bool {
    !is_m5 && crate::target::G17P_WIDE_POOL_WINDOW.iter().any(|r| r.contains(&fault_va))
}

#[inline]
pub(crate) const fn sksm_recovery_phase_off(spec: &ChipSpec) -> usize {
    if spec.is_m5_family() {
        M5_RECOVERY_PHASE_OFF
    } else if spec.is_sksm_v26b123() {
        v26::STATUS_B_OFF + v26::STATUS_B_RECOVERY_PHASE_OFF
    } else {
        G17P_RECOVERY_PHASE_OFF
    }
}

pub(crate) fn restart_blamed_qid(stamp: u32) -> i32 {
    if stamp < MAX_QIDS { stamp as i32 } else { -1 }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum M5Blame {
    Render(u32),
    Compute,
    Idle,
    Unowned,
}

pub(crate) fn m5_restart_blame(
    blamed_qid: i32, candidates: impl IntoIterator<Item = (u32, u32, u32, usize)>,
) -> M5Blame {
    let Ok(blamed) = u32::try_from(blamed_qid) else { return M5Blame::Unowned; };
    let Some((_, aux, asid, in_flight)) = candidates.into_iter()
        .find(|&(qid, aux, _, _)| qid == blamed || aux == blamed)
    else { return M5Blame::Unowned; };
    if aux == u32::MAX {
        M5Blame::Compute
    } else if in_flight == 0 { M5Blame::Idle } else { M5Blame::Render(asid) }
}

pub(crate) const G17P_RECOVERY_RECORDS: usize = 256;
pub(crate) const G17P_RECOVERY_VALID: u32 = 1 << 0;
pub(crate) const G17P_RECOVERY_CANCELLED: u32 = 1 << 2;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum G17pRecoveryRecord {
    End,
    Listed { qid: u32, stamp_seq: u32, cancelled: bool },
}

pub(crate) const fn decode_g17p_recovery_record(flags: u32, stamp: u32) -> G17pRecoveryRecord {
    if flags & G17P_RECOVERY_VALID == 0 {
        return G17pRecoveryRecord::End;
    }
    G17pRecoveryRecord::Listed {
        qid: (flags >> 4) & 0x7f,
        stamp_seq: stamp >> 8,
        cancelled: flags & G17P_RECOVERY_CANCELLED != 0,
    }
}

/// Walks a packed G17P recovery table (stopping at the first record without `VALID`),
/// matches `VALID | CANCELLED` records against `slots` registered before `before` by either
/// primary QID (`slots[qid]`) or auxiliary QID (`aux_qid`, i.e. TA QID of a render pair),
/// and returns `(listed, cancelled)`.
pub(crate) fn apply_g17p_recovery_records<T>(
    records: impl IntoIterator<Item = (u32, u32)>,
    slots: &[Option<T>],
    before: u64,
    reg_gen: impl Fn(&T) -> u64,
    aux_qid: impl Fn(&T) -> u32,
    mut on_cancel: impl FnMut(&T, u32) -> bool,
    mut on_record: impl FnMut(usize, u32, u32),
) -> (usize, usize) {
    let mut listed = 0usize;
    let mut cancelled = 0usize;
    for (flags, stamp) in records {
        let G17pRecoveryRecord::Listed { qid, stamp_seq, cancelled: is_cancelled } =
            decode_g17p_recovery_record(flags, stamp)
        else {
            break;
        };
        on_record(listed, flags, stamp);
        listed += 1;
        if is_cancelled {
            let target = slots
                .get(qid as usize)
                .and_then(Option::as_ref)
                .filter(|ent| reg_gen(ent) < before)
                .or_else(|| {
                    slots
                        .iter()
                        .flatten()
                        .find(|ent| aux_qid(ent) == qid && reg_gen(ent) < before)
                });
            if let Some(ent) = target {
                if on_cancel(ent, stamp_seq) {
                    cancelled += 1;
                }
            }
        }
    }
    (listed, cancelled)
}

/// Whether a Classic slot's oldest command already got a fresh deadline after the work ahead of it.
#[derive(Clone, Copy, Default)]
pub(crate) struct ClassicWait {
    published: u64,
    restarted: bool,
}

/// When the deadline of a Classic slot's oldest command starts. `since` is the slot's own last
/// progress, `behind` says an older command of the same address space still runs in another slot,
/// and `peer_retired_at` is when such a slot last retired one.
///
/// The firmware holds a command at a barrier until the older ones ahead of it end, and a held
/// command moves no stamp. The slot it waits for has a deadline of its own. Once nothing older is
/// left, the command gets one full deadline from the last retirement.
pub(crate) fn classic_wait_since(
    wait: &mut ClassicWait, published: u64, since: u64, now: u64, behind: bool,
    peer_retired_at: u64,
) -> u64 {
    if wait.published != published { *wait = ClassicWait { published, restarted: false }; }
    if behind { return since.max(now); }
    if !wait.restarted && peer_retired_at > since {
        wait.restarted = true;
        return peer_retired_at;
    }
    since
}

#[derive(Clone, Copy, Default)]
pub(crate) struct HeadWatch {
    pub(super) since: u64,
    pub(crate) next_expiry: u64,
    pub(crate) origin: u64,
    pub(crate) replayed: bool,
    pub(crate) from_shared: bool,
    pub(crate) shared: u8,
    pub(crate) deferrals: u8,
    pub(crate) behind_failed: u8,
    pub(crate) excused: u32,
    pub(crate) execution: u8,
}

/// Work the watchdog failed. Its slot is emptied and its client told at once, but the GPU keeps a
/// hung command until its context is killed, which for a render is when its owner closes. Until
/// then it holds up other VMs' younger work as before.
#[derive(Clone, Copy)]
pub(crate) struct FailedHead {
    asid: u32,
    /// The oldest publication that was failed.
    published: u64,
    /// The newest stamp that was failed, and the reset generation it was failed in.
    stamp: u64,
    rgen: u64,
    /// When it was first seen off the GPU.
    gone_at: Option<u64>,
}

impl FailedHead {
    /// Whether younger work of other VMs is excused for it: it is on the GPU, or left it less than
    /// a poll ago, so that they get a poll with the GPU free.
    fn holds(&self, now: u64) -> bool {
        self.gone_at.is_none_or(|at| now.saturating_sub(at) < SKSM_POLL_NS)
    }
}

/// Failed work whose slot is released, one entry per VM. A graph leaves quarantine in the same pass
/// that sees its kill, so the poll that waiting work gets after it must outlive the slot entry.
#[derive(Default)]
pub(crate) struct GoneHeads([Option<FailedHead>; 8]);

impl GoneHeads {
    /// Takes over what `old`, an entry that is removed or replaced, knows about failed work. A slot
    /// is only given up once the GPU is done with it, so work not seen gone before is gone `now`.
    pub(crate) fn keep(&mut self, old: &SlotEntry, now: u64) {
        let Some(mut f) = old.failed.filter(|f| f.holds(now)) else { return; };
        f.gone_at = f.gone_at.or(Some(now));
        // The entry of the same VM, else a free one, else the one that is gone the longest.
        let Some(entry) = self.0.iter_mut()
            .min_by_key(|h| h.map(|h| (h.asid != f.asid, h.gone_at)).unwrap_or((true, None)))
        else { return; };
        if let Some(h) = entry.filter(|h| h.asid == f.asid && h.holds(now)) {
            f.published = f.published.min(h.published);
            f.gone_at = f.gone_at.max(h.gone_at);
        }
        *entry = Some(f);
    }
}

impl SlotEntry {
    /// Fails everything pending on this slot for the watchdog.
    pub(crate) fn time_out(&mut self, err: Error, rgen: u64) {
        if let Some(published) = self.slot.head_published() {
            let published = self.failed.filter(|f| f.gone_at.is_none())
                .map_or(published, |f| f.published.min(published));
            self.failed = Some(FailedHead {
                asid: self.asid, published, stamp: self.slot.current_stamp(), rgen, gone_at: None,
            });
        }
        self.slot.time_out_all(err);
    }

    /// Notes when the failed work left the GPU: its last stamp landed, the kill of its context is
    /// done, or the GPU restarted.
    pub(crate) fn settle_failed(&mut self, now: u64, hw_stamp: u64, killed: bool, rgen: u64) {
        let Some(f) = self.failed.as_mut().filter(|f| f.gone_at.is_none()) else { return; };
        let ahead = (hw_stamp as u32).wrapping_sub(f.stamp as u32) & 0x00ff_ffff;
        if ahead < 0x0080_0000 || killed || rgen != f.rgen { f.gone_at = Some(now); }
    }
}

/// Renews `head`, the command `own` of VM `asid`, while another VM's older failed work can still
/// hold it up. This has a limit, so that work which hangs itself, or waits for a command that is
/// never killed, still fails. The limit is not the one of the deferrals, so that work which waited
/// those out before the failure is renewed too. Returns that other VM as well.
pub(crate) fn sksm_renewal_behind_failed(
    head: &mut HeadWatch, slots: &[Option<SlotEntry>], gone: &GoneHeads, asid: u32, own: u64,
    now: u64,
) -> Option<(Renewal, u32)> {
    if head.behind_failed >= SKSM_MAX_RENEWALS { return None; }
    let listed = slots.iter().flatten().filter_map(|o| o.failed);
    let blocker = Iterator::chain(listed, gone.0.iter().flatten().copied())
        .filter(|f| f.asid != asid && f.published < own && f.holds(now))
        .min_by_key(|f| f.published)?;
    head.behind_failed += 1;
    head.from_shared = true;
    Some((Renewal::BehindFailed, blocker.asid))
}

impl HeadWatch {
    pub(crate) fn account(&self) -> crate::fence::WatchAccount {
        crate::fence::WatchAccount {
            origin: self.origin, shared: self.shared, deferrals: self.deferrals,
            behind_failed: self.behind_failed, excused: self.excused, execution: self.execution,
        }
    }
}

pub(crate) fn sksm_head_watch(
    since: u64, carried: Option<crate::fence::WatchAccount>, poll_ns: u64,
) -> HeadWatch {
    let mut head = HeadWatch {
        since, next_expiry: since.saturating_add(poll_ns), origin: since, ..HeadWatch::default()
    };
    if let Some(a) = carried {
        head.origin = a.origin;
        head.replayed = true;
        head.shared = a.shared;
        head.deferrals = a.deferrals;
        head.behind_failed = a.behind_failed;
        head.excused = a.excused;
        head.execution = a.execution;
    }
    head
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Renewal {
    Allowance,
    Execution,
    Replayed,
    Shared,
    Excused,
    Deferred,
    Waiting,
    BehindFailed,
}

/// Maximum sharing renewals two same-VM long compute heads may grant each other once both have
/// exhausted their own execution budget (+8 s on top of the 10 s own budget, letting two ~8 s
/// ray-tracing jobs splitting the cores finish while stopping 14/14 self-renewal loops).
pub(crate) const SKSM_SAME_VM_SHARED: u8 = 4;

/// Summary of another active SKSM queue head passed into `sksm_head_shares`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct SksmPeerHead {
    pub(crate) foreign: bool,
    pub(crate) render: bool,
    pub(crate) long: bool,
    pub(crate) in_budget: bool,
    pub(crate) bounded_share: bool,
}

/// Whether `head` (for a queue whose current head started at `since`) still has non-sharing
/// watchdog budget left at `now`: an unpolled head, a pending replay, remaining allowance or
/// execution renewals, or an unexpired poll window from a non-sharing renewal.
pub(crate) fn sksm_head_in_own_budget(
    head: &HeadWatch, since: u64, now: u64, allowance_ms: u32, long: bool,
) -> bool {
    if head.since != since || head.replayed {
        return true;
    }
    if now.saturating_sub(head.origin) / 1_000_000 < u64::from(allowance_ms) {
        return true;
    }
    if long && head.execution < SKSM_EXECUTION_RENEWALS {
        return true;
    }
    !head.from_shared && now < head.next_expiry
}

/// Whether a same-VM long compute head is still eligible for or inside its bounded
/// `SKSM_SAME_VM_SHARED` mutual-sharing window at `now`, independent of QID polling order.
pub(crate) fn sksm_head_in_bounded_share(head: &HeadWatch, since: u64, now: u64) -> bool {
    head.since != since
        || head.shared < SKSM_SAME_VM_SHARED
        || (head.shared == SKSM_SAME_VM_SHARED && now < head.next_expiry)
}

/// Whether a head command shares the GPU with the `others` queues although nothing retired lately.
/// Long work (ray traversal, acceleration structure builds) can hold the cores for seconds, so a
/// short command beside it is slow, not hung, whichever engine the long work is on. A foreign
/// VM's long work always counts as sharing except a long head beside a long render, so one hung
/// ray-tracing render cannot keep another alive. Same-VM long work keeps a sibling alive while
/// inside its own non-sharing budget, gives two same-VM long compute heads at most
/// `SKSM_SAME_VM_SHARED` mutual renewals past their own budget, and keeps a short same-VM sibling
/// alive while at least two same-VM long compute heads remain inside that bounded window.
pub(crate) fn sksm_head_shares(
    long: bool, own_shared: u8, others: impl IntoIterator<Item = SksmPeerHead>,
) -> bool {
    let mut same_vm_long_comp_bounded = 0u32;
    for p in others {
        if !p.long || (long && p.render) {
            continue;
        }
        if p.foreign || p.in_budget {
            return true;
        }
        if long && own_shared < SKSM_SAME_VM_SHARED {
            return true;
        }
        if !long && !p.render && p.bounded_share {
            same_vm_long_comp_bounded += 1;
            if same_vm_long_comp_bounded >= 2 {
                return true;
            }
        }
    }
    false
}

/// Collects the distinct compute contexts of `target_asid` that should receive an immediate
/// watchdog `ContextKill` when `timed_out_ev` times out, even when a lower-QID render slot timed
/// out ahead of the VM's hung compute slot. Only slots belonging to `target_asid` with in-flight
/// work (or `timed_out_ev` itself) are included, deduplicated by `same_ctx`.
pub(crate) fn collect_sksm_timeout_kills<T, const N: usize>(
    target_asid: u32,
    timed_out_ev: u32,
    slots: impl IntoIterator<Item = (u32, u32, usize, Option<T>)>,
    same_ctx: impl Fn(&T, &T) -> bool,
    out: &mut [Option<(u32, T)>; N],
) -> usize {
    let mut len = 0usize;
    for (ev, asid, in_flight, ctx) in slots {
        if asid != target_asid || (in_flight == 0 && ev != timed_out_ev) {
            continue;
        }
        let Some(ctx) = ctx else { continue };
        if out[..len].iter().flatten().any(|(_, existing)| same_ctx(existing, &ctx)) {
            continue;
        }
        if len < N {
            out[len] = Some((ev, ctx));
            len += 1;
        }
    }
    len
}

pub(crate) fn sksm_renewal(
    head: &mut HeadWatch, at_head_ms: u64, allowance_ms: u32, long: bool, shared: bool,
    blocker: Option<bool>,
) -> Option<Renewal> {
    let why = if core::mem::take(&mut head.replayed) {
        Renewal::Replayed
    } else if at_head_ms < u64::from(allowance_ms) {
        if allowance_ms > SKSM_DEFAULT_ALLOWANCE_MS {
            head.shared = (head.shared + 1).min(SKSM_SHARED_RENEWALS);
        }
        Renewal::Allowance
    } else if long && head.execution < SKSM_EXECUTION_RENEWALS {
        head.execution += 1;
        Renewal::Execution
    } else if shared && head.shared < SKSM_SHARED_RENEWALS {
        head.shared += 1;
        Renewal::Shared
    } else {
        match blocker {
            None => return None,
            Some(true) if head.excused < SKSM_EXCUSE_LIMIT => {
                head.excused += 1;
                Renewal::Excused
            }
            Some(_) if head.deferrals < SKSM_MAX_RENEWALS => {
                head.deferrals += 1;
                Renewal::Deferred
            }
            Some(_) => Renewal::Waiting,
        }
    };
    head.from_shared =
        matches!(why, Renewal::Shared | Renewal::Excused | Renewal::Deferred | Renewal::Waiting);
    Some(why)
}

struct G17pVerdict {
    guilty: u64,
    before: u64,
}

#[derive(Clone, Copy)]
enum Blame {
    Guilty(u32),
    Collateral(u32),
    Running(Progress),
    None,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Progress {
    pub(crate) suspects: u64,
    pub(crate) guilty: u64,
    pub(crate) failed: u64,
}

pub(crate) fn progress_verdict(
    running: impl IntoIterator<Item = (u32, bool, bool)>,
) -> Option<Progress> {
    let mut v = Progress { suspects: 0, guilty: 0, failed: 0 };
    for (asid, repeated, failed) in running {
        let bit = 1u64 << (asid & 63);
        v.suspects |= bit;
        if repeated { v.guilty |= bit; }
        if failed { v.failed |= bit; }
    }
    if v.failed != 0 { v.guilty = v.failed; }
    (v.suspects != 0).then_some(v)
}

pub(crate) fn g17p_progress_verdict(
    running: impl IntoIterator<Item = (u32, u64, bool, bool)>,
) -> Option<Progress> {
    let mut v = Progress { suspects: 0, guilty: 0, failed: 0 };
    let mut repeated = 0u64;
    let mut first: Option<(u64, u32)> = None;
    for (asid, start, rep, failed) in running {
        let bit = 1u64 << (asid & 63);
        v.suspects |= bit;
        if rep { repeated |= bit; }
        if failed { v.failed |= bit; }
        if first.is_none_or(|(s, _)| start < s) { first = Some((start, asid)); }
    }
    v.guilty = if v.failed != 0 {
        v.failed
    } else { first.map_or(0, |(_, asid)| repeated & (1u64 << (asid & 63))) };
    (v.suspects != 0).then_some(v)
}

pub(crate) const SKSM_WEDGE_MIN_ASIDS: u32 = 3;
pub(crate) const SKSM_WEDGE_MIN_TIMEOUTS: u32 = 4;
pub(crate) const SKSM_WEDGE_MIN_SPAN_NS: u64 = 6_000_000_000;
pub(crate) const SKSM_WEDGE_MAX_GAP_NS: u64 = 60_000_000_000;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum SksmWedgeAction {
    Continue,
    Escalate {
        distinct_asids: u32,
        timeouts: u32,
        elapsed_ms: u64,
    },
}

/// Tracks consecutive SKSM VM timeouts with zero intervening GPU completions across all queues.
/// Preserves single-client fault isolation and bursts behind a single hung command while
/// escalating confirmed GPU-wide timeout-only wedges.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct SksmWedgeTracker {
    active: bool,
    anchor_retired_at: u64,
    anchor_rgen: u64,
    first_timeout_ns: u64,
    last_timeout_ns: u64,
    asid_mask: u64,
    timeouts: u32,
}

impl SksmWedgeTracker {
    pub(crate) const fn new() -> Self {
        Self {
            active: false,
            anchor_retired_at: 0,
            anchor_rgen: 0,
            first_timeout_ns: 0,
            last_timeout_ns: 0,
            asid_mask: 0,
            timeouts: 0,
        }
    }

    pub(crate) fn reset(&mut self) {
        *self = Self::new();
    }

    pub(crate) fn observe_progress(&mut self, retired_at: u64, rgen: u64) {
        if self.active && (retired_at > self.anchor_retired_at || rgen != self.anchor_rgen) {
            self.reset();
        }
    }

    pub(crate) fn note_timeout(
        &mut self, asid: u32, now_ns: u64, retired_at: u64, rgen: u64,
    ) -> SksmWedgeAction {
        let stale = !self.active
            || retired_at > self.anchor_retired_at
            || rgen != self.anchor_rgen
            || now_ns.saturating_sub(self.last_timeout_ns) > SKSM_WEDGE_MAX_GAP_NS;
        let bit = 1u64 << (asid & 63);
        if stale {
            self.active = true;
            self.anchor_retired_at = retired_at;
            self.anchor_rgen = rgen;
            self.first_timeout_ns = now_ns;
            self.last_timeout_ns = now_ns;
            self.asid_mask = bit;
            self.timeouts = 1;
            return SksmWedgeAction::Continue;
        }
        self.last_timeout_ns = now_ns;
        self.asid_mask |= bit;
        self.timeouts = self.timeouts.saturating_add(1);
        let distinct_asids = self.asid_mask.count_ones();
        let elapsed_ns = now_ns.saturating_sub(self.first_timeout_ns);
        if elapsed_ns >= SKSM_WEDGE_MIN_SPAN_NS
            && (distinct_asids >= SKSM_WEDGE_MIN_ASIDS
                || self.timeouts >= SKSM_WEDGE_MIN_TIMEOUTS)
        {
            SksmWedgeAction::Escalate {
                distinct_asids,
                timeouts: self.timeouts,
                elapsed_ms: elapsed_ns / 1_000_000,
            }
        } else {
            SksmWedgeAction::Continue
        }
    }
}

#[derive(Clone, Copy, Default)]
struct RetireFacts {
    newest: u64,
    newest_at: u64,
    retired_at: u64,
}

enum SksmHead {
    Idle,
    Next(u64),
    TimedOut(SksmTimeout),
}

struct SksmTimeout {
    asid: u32,
    ev: u32,
    render: bool,
    at_head_ms: u64,
    allowance_ms: u32,
    shared: u8,
    deferrals: u8,
    behind_failed: u8,
    excused: u32,
    failed_commands: usize,
    failed_render_mask: u128,
}

const SKSM_WATCHDOG_KILL: u64 = 1 << 63;

const SKSM_POLL_MS: u32 = 2000;

const SKSM_POLL_NS: u64 = SKSM_POLL_MS as u64 * 1_000_000;

const SKSM_DEFAULT_ALLOWANCE_MS: u32 = SKSM_POLL_MS;

const SKSM_ALLOWANCE_MAX_MS: u32 = 30_000;

const SKSM_SHARED_RENEWALS: u8 = 14;

const SKSM_EXECUTION_RENEWALS: u8 = 4;

pub(super) const SKSM_LIVENESS_NS: u64 = 5_000_000_000;

const SKSM_MAX_RENEWALS: u8 = 8;

pub(crate) const fn sksm_allowance_ms(requested_ms: u32) -> u32 {
    let ms = if requested_ms < SKSM_ALLOWANCE_MAX_MS {
        requested_ms
    } else { SKSM_ALLOWANCE_MAX_MS };
    if ms > SKSM_DEFAULT_ALLOWANCE_MS { ms } else { SKSM_DEFAULT_ALLOWANCE_MS }
}

const SKSM_EXCUSE_LIMIT: u32 = SKSM_ALLOWANCE_MAX_MS.div_ceil(SKSM_POLL_MS);

#[derive(Clone)]
pub(crate) struct ProgressWatch {
    pub(crate) timeout_ms: u32,
    pub(crate) tiling_stamp_cpu: usize,
    pub(crate) unit: u32,
    pub(crate) sksm: Option<SksmWatch>,
}

#[derive(Clone)]
pub(crate) struct SksmWatch {
    pub(crate) render: bool,
    pub(crate) ctx: Arc<crate::queue::SksmContext>,
    pub(crate) watchdog_kill: bool,
}

impl Firmware {
    /// The Classic UAT fault registers, `(fault_info, fault_addr, fault_conflict)`;
    /// `(0, 0, false)` when unmapped. The GPU must be powered.
    pub(super) fn classic_read_fault_regs(&self) -> (u64, u64, bool) {
        if self.sgx_base.is_null() || self.sgx_size <= 0xd8d0 {
            return (0, 0, false);
        }
        // SAFETY: `sgx_size > 0xd8d0` covers every offset read and written below.
        unsafe {
            let read = |off| core::ptr::read_volatile(self.sgx_base.add(off).cast::<u64>());
            if self.fault_banks == 0 {
                let (i0, a0) = (read(0xd8c0), read(0xd8c8));
                if i0 != 0 || a0 != 0 || !self.spec.is_sksm_v26b123() {
                    return (i0, a0, false);
                }
                let sel_ptr = self.sgx_base.add(0xd800).cast::<u64>();
                let saved = core::ptr::read_volatile(sel_ptr);
                let mut out = (i0, a0, false);
                for bank in 0u64..2 {
                    core::ptr::write_volatile(sel_ptr, (saved & !1) | bank);
                    let (fi, fa) = (read(0xd8c0), read(0xd8c8));
                    if fi != 0 || fa != 0 {
                        out = (fi, fa, false);
                        break;
                    }
                }
                core::ptr::write_volatile(sel_ptr, saved);
                return out;
            }
            let mut entries = [(0u64, 0u64); 9];
            let mut n = 0usize;
            let sel_ptr = self.sgx_base.add(0xd800).cast::<u64>();
            let saved = core::ptr::read_volatile(sel_ptr);
            if saved >= self.fault_banks as u64 {
                let st = read(0xd8c0);
                if st & 1 != 0 {
                    entries[n] = (st, read(0xd8c8));
                    n += 1;
                }
            }
            for bank in 0..self.fault_banks {
                core::ptr::write_volatile(sel_ptr, bank as u64);
                let st = read(0xd8c0);
                let addr = if st != 0 { read(0xd8c8) } else { 0 };
                entries[n] = (st, addr);
                n += 1;
            }
            core::ptr::write_volatile(sel_ptr, saved);
            select_unambiguous_fault(&entries[..n])
        }
    }

    #[inline(never)]
    fn apply_g17p_recovery_table(&self, priv_cpu: *mut u8, gen: u64, before: u64) {
        if priv_cpu.is_null() { return; }
        let table_off = if self.spec.is_sksm_v26b123() {
            v26::STATUS_B_OFF + v26::STATUS_B_RECOVERY_INFO_OFF
        } else {
            0x340 + 0x40b8
        };
        const SHOWN: usize = 16;
        let mut shown = [(0u32, 0u32); SHOWN];
        // SAFETY: `priv_cluster` covers the status block, the table included, while firmware runs.
        let table = unsafe { priv_cpu.add(table_off) };
        shim::flush_inval_range(table, G17P_RECOVERY_RECORDS * 8);
        let (listed, cancelled) = {
            let slots = self.slots.lock();
            apply_g17p_recovery_records(
                (0..G17P_RECOVERY_RECORDS).map(|i| {
                    // SAFETY: record `i < G17P_RECOVERY_RECORDS` lies within the table.
                    unsafe { (rd_u32(table.add(i * 8)), rd_u32(table.add(i * 8 + 4))) }
                }),
                &slots[..],
                before,
                |ent| ent.reg_gen,
                |ent| ent.aux_qid,
                |ent, stamp_seq| ent.slot.note_recovery_cancelled(stamp_seq),
                |idx, flags, stamp| {
                    if let Some(dst) = shown.get_mut(idx) {
                        *dst = (flags, stamp);
                    }
                },
            )
        };
        if let Some(dev) = self.dev() {
            for (i, &(flags, stamp)) in shown[..listed.min(SHOWN)].iter().enumerate() {
                dev_warn!(
                    dev, "G17P recovery gen {} table record {}: queue {} stamp {:#x} flags {:#x}\n",
                    gen, i, (flags >> 4) & 0x7f, stamp, flags,
                );
            }
            dev_warn!(
                dev, "G17P recovery gen {} table: {} records ({} cancelled in flight)\n",
                gen, listed, cancelled,
            );
        }
    }

    #[inline(never)]
    pub(crate) fn note_recovery_drain(
        &self, qid: u32, asid: u32, engine: &str, what: &str, cursors: [(u32, u32, u32); 2],
        rings: usize,
    ) {
        let Some(dev) = self.dev() else { return };
        if rings >= 2 {
            let (ta_d, ta_r, ta_p) = cursors[0];
            let (fs_d, fs_r, fs_p) = cursors[1];
            dev_warn!(
                dev,
                "G17P queue {} (asid {}): {} recovery-cancelled {} (ta done={} read={} prod={}, fs done={} read={} prod={})\n",
                qid, asid, engine, what, ta_d, ta_r, ta_p, fs_d, fs_r, fs_p,
            );
        } else if rings == 1 {
            let (d, r, p) = cursors[0];
            dev_warn!(
                dev,
                "G17P queue {} (asid {}): {} recovery-cancelled {} (done={} read={} prod={})\n",
                qid, asid, engine, what, d, r, p,
            );
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn note_restart_replay(
        &self, qid: u32, asid: u32, n: usize, engine: &str, what: &str, members: &str,
        words: Option<[u64; 2]>,
    ) {
        let Some(dev) = self.dev() else { return };
        let sep = if members.is_empty() { "" } else { ":" };
        match words {
            Some([start, end]) => dev_warn!(dev,
                "G17P queue {} (asid {}): {} {} commands a GPU restart dropped unexecuted {} (first compute record [{}, {}]){}{}\n",
                qid, asid, n, engine, what, start, end, sep, members,
            ),
            None => dev_warn!(dev,
                "G17P queue {} (asid {}): {} {} commands a GPU restart dropped unexecuted {}{}{}\n",
                qid, asid, n, engine, what, sep, members,
            ),
        }
    }

    pub(crate) fn note_closed_for_open_client(
        &self, qid: u32, asid: u32, reset: u64, quarantined: bool,
    ) {
        if let Some(dev) = self.dev() {
            let tail = if quarantined {
                "a graph of it is quarantined"
            } else { "its graphs went back" };
            dev_warn!(dev,
                "G17P queue {} (asid {}) closed for its open client at reset {}: its VM failed as its own; {}\n",
                qid, asid, reset, tail,
            );
        }
    }

    pub(crate) fn log_kick_timeout(
        &self, site: &str, qid: u32, asid: u32, in_flight: u32, wait_ms: u32,
    ) {
        if let Some(dev) = self.dev() {
            dev_warn!(dev,
                "kick timeout site={} qid={} asid={} in_flight={} wait_ms={} healthy={} rgen={}\n",
                site, qid, asid, in_flight, wait_ms,
                self.healthy.load(Ordering::Acquire), self.reset_gen.load(Ordering::Acquire),
            );
        }
    }

    pub(crate) fn warn_render_target(
        &self, err: Error, pkt: &kernel::uapi::drm_aurora_pkt_render,
        bytes: &shim::RenderTargetBytes,
    ) {
        if !self.raw_dev.is_null() { shim::warn_render_target(self.raw_dev, err, pkt, bytes); }
    }

    pub(crate) fn log_m5_compute_pool_grown(&self, qid: u32, asid: u32, blocks: usize, va: u64) {
        if let Some(dev) = self.dev() {
            dev_dbg!(dev, "M5 compute pool qid={} asid={} grown to {} blocks at {:#x}\n",
                qid, asid, blocks, va);
        }
    }

    pub(crate) fn log_m5_render_pool_grown(&self, fs_qid: u32, asid: u32, blocks: usize, va: u64) {
        if let Some(dev) = self.dev() {
            dev_dbg!(dev, "M5 render pool fs_qid={} asid={} grown to {} blocks at {:#x}\n",
                fs_qid, asid, blocks, va);
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn log_sksm_quarantine(
        &self, kind: &str, qid: u32, asid: u32, drained: bool, submitted: u64, prod: u32, done: u32,
    ) {
        if let Some(dev) = self.dev() {
            dev_warn!(dev,
                "quarantining SKSM {} qid={} asid={} drained={} submitted={} prod={} done={}\n",
                kind, qid, asid, drained, submitted, prod, done,
            );
        }
    }

    pub(crate) fn note_quarantine_held(&self, render: bool) {
        self.pool.note_quarantine_held(render);
    }

    pub(super) fn log_sksm_quarantine_hold(
        &self, kind: &str, qid: u32, asid: u32, submitted: u64, prod: u32, done: u32,
    ) {
        if let Some(dev) = self.dev() {
            dev_warn!(dev,
                "holding quarantined v26b123 SKSM {} qid={} asid={} submitted={} prod={} done={} until final firmware stop\n",
                kind, qid, asid, submitted, prod, done,
            );
        }
    }

    fn publish_sksm_recovery_targets(&self) -> u32 {
        if self.spec.is_sksm_v26b123() { return 0; }
        let pblocks = self.sksm_pblock_cpu.lock();
        let mut updated = 0u32;
        for &addr in pblocks.iter() {
            let ptr = addr as *mut u8;
            if ptr.is_null() { continue; }
            shim::flush_inval_range(ptr, 0x80);
            // SAFETY: `ptr` points to a retained 0x80-byte coherent SKSM `PointerBlock`;
            // holding `sksm_pblock_cpu` prevents `unregister_sksm_queue()` and
            // `register_sksm_queue()` from releasing the owning `FwObj` while we access it.
            unsafe {
                let prod = core::ptr::read_volatile(ptr.add(0x40).cast::<u32>());
                core::ptr::write_volatile(ptr.add(0x50).cast::<u32>(), prod);
            }
            shim::clean_range_nodsb(ptr, 0x80);
            updated += 1;
        }
        if updated > 0 { shim::dsb_sy(); }
        updated
    }

    pub(super) fn run_classic_recovery(&self) {
        if self.classic_recovery_active.swap(true, Ordering::AcqRel) { return; }
        let mut finfo = self.classic_last_fault_info.swap(0, Ordering::AcqRel);
        let mut faddr = self.classic_last_fault_addr.swap(0, Ordering::AcqRel);
        if self.classic_fault_read_deferred.swap(false, Ordering::AcqRel) {
            let fault_conflict;
            (finfo, faddr, fault_conflict) = self
                .with_gpu_powered(|| self.classic_read_fault_regs())
                .unwrap_or((0, 0, false));
            if let Some(dev) = self.dev().filter(|_| self.allow_fw_event_log()) {
                if fault_conflict {
                    dev_warn!(dev, "fw event conflicting fault bank contexts; ignoring fault ASID\n");
                } else {
                    dev_warn!(dev, "fw event fault_info={:#x} fault_addr={:#x}\n", finfo, faddr);
                }
            }
        }
        let blamed_qid = self.classic_last_blamed_qid.swap(-1, Ordering::AcqRel);
        let blamed_gen = self.classic_last_blamed_gen.swap(0, Ordering::AcqRel);
        let fault_gen = self.classic_last_fault_gen.swap(0, Ordering::AcqRel);
        let priv_cpu = load_ptr::<u8>(&self.priv_cpu_ptr);
        let mut sksm_recovered = false;
        if !priv_cpu.is_null() && self.healthy.load(Ordering::Acquire) {
            let is_classic = self.spec.is_classic();
            let is_m5 = self.spec.is_m5_family();
            let (gen_off, phase_off, kind): (usize, usize, &str) = if is_classic {
                (0x18000 + 0x5180, CLASSIC_RECOVERY_PHASE_OFF, "Classic 27.2")
            } else if is_m5 {
                (0x340 + 0x4ad0, 0x340 + 0x4ae0, "M5 HAL300")
            } else if self.spec.is_sksm_v26b123() {
                (
                    v26::STATUS_B_OFF + v26::STATUS_B_RECOVERY_EPOCH_OFF,
                    v26::STATUS_B_OFF + v26::STATUS_B_RECOVERY_PHASE_OFF,
                    "SKSM 26B123",
                )
            } else { (0x340 + 0x48f0, G17P_RECOVERY_PHASE_OFF, "G17P HAL200") };
            // SAFETY: `priv_cluster` covers `phase_off + 64` and stays valid until `shutdown()`.
            let phase_ptr = unsafe { priv_cpu.add(phase_off).cast::<u32>() };
            // SAFETY: `priv_cluster` covers `gen_off + 64` and stays valid until `shutdown()`.
            let gen_ptr = unsafe { priv_cpu.add(gen_off).cast::<u64>() };
            let read_phase = || -> u32 {
                shim::flush_inval_range(phase_ptr.cast::<u8>(), 64);
                // SAFETY: `phase_ptr` is within live `priv_cluster`.
                u32::from_le(unsafe { core::ptr::read_volatile(phase_ptr) })
            };
            let write_phase = |val: u32| {
                // SAFETY: `phase_ptr` is within live `priv_cluster`.
                unsafe { core::ptr::write_volatile(phase_ptr, val.to_le()) };
                shim::clean_range(phase_ptr.cast::<u8>(), 64);
            };
            let budget_ms: u32 = if is_classic { 1000 } else { 10_000 };
            let mut phase = read_phase();
            let mut waited_ms = 0u32;
            while phase == 0 && waited_ms < budget_ms && self.healthy.load(Ordering::Acquire) {
                fsleep(Delta::from_millis(1));
                waited_ms += 1;
                phase = read_phase();
                if phase == 0 && waited_ms >= 50 && !self.any_work_in_flight() { break; }
            }
            if phase == 0 && waited_ms >= budget_ms {
                self.fail_stop("GPU recovery did not reach phase 1 within its budget");
            }
            if phase == 1 && self.healthy.load(Ordering::Acquire) {
                'phase1: {
                    shim::flush_inval_range(gen_ptr.cast::<u8>(), 64);
                // SAFETY: `gen_ptr` is within live `priv_cluster`.
                let fw_gen = u64::from_le(unsafe { core::ptr::read_volatile(gen_ptr) });
                /* Exact Apple UAT fault_info layout:
                 * bits [22:17] = vm_slot (ASID), [16:9] = unit_code, [8:7] = level,
                 * bit 4 = read (1=R, 0=W), [3:1] = reason, addr = fault_addr << 6. */
                let fault_asid = ((finfo >> 17) & 0x3f) as u32;
                let fault_unit = ((finfo >> 9) & 0xff) as u32;
                let fault_level = ((finfo >> 7) & 3) as u32;
                let fault_rw = if (finfo & 0x10) != 0 { "R" } else { "W" };
                let fault_reason = ((finfo >> 1) & 7) as u32;
                let fault_va = faddr << 6;
                if let Some(dev) = self.dev().filter(|_| !is_classic) {
                    dev_warn!(dev,
                        "recovery gen={} blamed_qid={} asid={} unit={:#x} {} L{} rsn={} va={:#x}\n",
                        fw_gen, blamed_qid, fault_asid, fault_unit,
                        fault_rw, fault_level, fault_reason, fault_va,
                    );
                    if is_m5 {
                        // SAFETY: `priv_cluster` covers `0x340 + 0x4aa0 + 0x20` until `shutdown()`.
                        let rec = unsafe { priv_cpu.add(0x340 + 0x4aa0) };
                        shim::flush_inval_range(rec, 0x20);
                        // SAFETY: aligned offsets inside the 0x20-byte M5 recovery record.
                        let (r0, r8, rc, r10, r18) = unsafe {
                            (
                                rd_u32(rec), rd_u32(rec.add(0x08)), rd_u32(rec.add(0x0c)),
                                rd_u64(rec.add(0x10)), rd_u64(rec.add(0x18)),
                            )
                        };
                        dev_warn!(dev,
                            "M5 recovery record gen={} reason={} slots_walked={} slot_word={:#x} detail={:#x} slot_mask={:#x}\n",
                            fw_gen, rc, r0, r8, r10, r18,
                        );
                    }
                    let heaps = crate::cmd::COMPACT_USER_BASE
                        ..target_arena_end(is_m5, self.spec.is_g17p_silicon());
                    if finfo & 1 != 0 && heaps.contains(&fault_va) {
                        self.report_heaps(dev, fault_asid);
                    }
                    if finfo & 1 != 0 && fault_va_in_g17p_wide_pool(is_m5, fault_va) {
                        crate::queue::report_g17p_pools(self, dev, fault_asid, fault_va);
                    }
                }
                let verdict = (!is_classic && !is_m5).then(|| {
                    self.g17p_restart_verdict(fw_gen, blamed_qid, blamed_gen, fault_asid, fault_gen)
                });
                let m5_guilty = if is_m5 {
                    self.m5_restart_verdict(fw_gen, blamed_qid, blamed_gen, fault_asid)
                } else { 0 };
                let mut drained = false;
                for _ in 0..KICK_GATE_DRAIN_MS {
                    if self.kick_in_flight.load(Ordering::Acquire) == 0 {
                        drained = true;
                        break;
                    }
                    fsleep(Delta::from_millis(1));
                }
                if !drained {
                    self.fail_stop("kick publishers did not leave the kick gate for a recovery");
                }
                if !drained || !self.healthy.load(Ordering::Acquire) { break 'phase1; }
                let mut restart_counts = (0usize, 0usize);
                let mut recov_before = 0u64;
                if let Some(v) = verdict.as_ref() {
                    let slots = self.slots.lock();
                    recov_before = self.slot_reg_gen.load(Ordering::Relaxed);
                    for ent in slots.iter().flatten() {
                        let guilty =
                            v.guilty & (1u64 << (ent.asid & 63)) != 0 && ent.reg_gen < v.before;
                        if guilty {
                            ent.slot.note_fault_hardirq(
                                kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT,
                            );
                        }
                        let (failed, kept) = ent.slot.mark_g17p_restart(guilty);
                        restart_counts.0 += failed;
                        restart_counts.1 += kept;
                    }
                }
                if is_classic {
                    /* Firmware may advance cancelled compute stamps at the restart; retire
                     * what already completed, then only ticks prove the rest ran. */
                    let slots = self.slots.lock();
                    Self::retire_all_slots_locked(&slots[..]);
                    for ent in slots.iter().flatten() { ent.slot.mark_classic_restart(); }
                }
                if !is_classic { self.publish_sksm_recovery_targets(); }
                write_phase(2);
                let max_ack_ms: u32 = if is_classic { 500 } else { 10_000 };
                let mut ack_ms = 0u32;
                let mut cur = read_phase();
                while cur != 3 && ack_ms < max_ack_ms && self.healthy.load(Ordering::Acquire) {
                    fsleep(Delta::from_millis(1));
                    ack_ms += 1;
                    cur = read_phase();
                }
                let recovered = cur == 3;
                if recovered {
                    if verdict.is_some() {
                        self.apply_g17p_recovery_table(priv_cpu, fw_gen, recov_before);
                    }
                    write_phase(0);
                    if is_classic {
                        self.classic_doorbell_retry_mask.store(0, Ordering::Release);
                        self.classic_coalesce_err.store(0, Ordering::Release);
                    }
                    let r = self.reset_gen.fetch_add(1, Ordering::AcqRel) + 1;
                    if !is_classic {
                        self.clear_non_posting_idle_fl_slots();
                        self.clear_j813_last_fragment();
                        self.sksm_wedge.lock().reset();
                    }
                    if let Some(dev) = self.dev() {
                        dev_warn!(
                            dev, "{} GPU recovery gen={} (reset={}) resumed\n", kind, fw_gen, r,
                        );
                    }
                } else {
                    if let Some(dev) = self.dev() {
                        dev_err!(
                            dev, "{} GPU recovery timed out waiting for phase 3 (phase={})\n",
                            kind, cur,
                        );
                    }
                    self.fail_stop("GPU recovery did not reach phase 3");
                }
                if !is_classic {
                    let _tx = self.sksm_tx.lock();
                    self.release_m5_gating_hold();
                }
                if recovered {
                    for qid in 0..MAX_QIDS as usize {
                        let slots = self.slots.lock();
                        let Some(ent) = slots[qid].as_ref() else { continue; };
                        ent.slot.end_held_traversal();
                        if let Some(v) = verdict.as_ref() {
                            if v.guilty & (1u64 << (ent.asid & 63)) != 0 && ent.reg_gen < v.before {
                                ent.slot.abort_all(EIO);
                                ent.slot.kick_worker();
                            } else {
                                // SAFETY: as in `retire_qid_hardirq`.
                                let hw_stamp = unsafe { Self::read_user_stamp(ent) };
                                ent.slot.retire_hardirq(hw_stamp, shim::timer_counter());
                            }
                            continue;
                        }
                        let blamed = if is_m5 {
                            m5_guilty & (1u64 << (ent.asid & 63)) != 0 && ent.reg_gen < fault_gen
                        } else {
                            blamed_qid >= 0 && ent.reg_gen == blamed_gen
                                && (qid as u32 == blamed_qid as u32
                                    || ent.aux_qid == blamed_qid as u32)
                        };
                        let guilty = blamed || (fault_asid != 0
                                && ent.asid == fault_asid && ent.reg_gen < fault_gen);
                        // SAFETY: as in `retire_qid_hardirq`.
                        let hw_stamp = unsafe { Self::read_user_stamp(ent) };
                        ent.slot.retire_hardirq(hw_stamp, shim::timer_counter());
                        if guilty {
                            ent.slot.note_fault_hardirq(
                                kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT,
                            );
                            ent.slot.abort_all(EIO);
                        } else { ent.slot.abort_all(ECANCELED); }
                    }
                    if verdict.is_some() && restart_counts != (0, 0) {
                        if let Some(dev) = self.dev() {
                            dev_warn!(dev,
                                "G17P GPU recovery gen {}: {} commands were interrupted and fail; {} renders that had not started run after the restart\n",
                                fw_gen, restart_counts.0, restart_counts.1,
                            );
                        }
                    }
                    self.maybe_clear_pmp_gpu_busy();
                    sksm_recovered = !is_classic;
                }
                }
            }
        }
        self.classic_recovery_active.store(false, Ordering::Release);
        if self.spec.is_classic() {
            self.reclaim_quarantined_classic();
            self.classic_wake_all_waiters();
        } else if sksm_recovered {
            self.reclaim_quarantined_sksm();
        }
        if self.is_healthy() && !self.shutdown_done.load(Ordering::Acquire)
            && !self.sleep_paused.load(Ordering::Acquire)
        {
            if self.spec.is_classic() {
                shim::delayed_work_mod(self.classic_scrub_work(), 1);
            } else if !self.spec.is_tier3() {
                self.arm_sksm_idle_shrink(Delta::from_millis(1));
            }
        }
    }

    fn retire_all_slots_locked(slots: &[Option<SlotEntry>]) {
        for ent in slots.iter().flatten() {
            // SAFETY: as in `retire_qid_hardirq`.
            let hw_stamp = unsafe { Self::read_user_stamp(ent) };
            ent.slot.retire_hardirq(hw_stamp, shim::timer_counter());
        }
    }

    fn is_sksm_render(e: &SlotEntry) -> bool {
        e.watch.as_ref().is_some_and(|w| w.sksm.as_ref().is_some_and(|s| s.render))
    }

    fn log_running_render(
        dev: &kernel::device::Device, tag: &str, gen: u64, qid: usize, e: &SlotEntry, start: u64,
        now_ns: u64,
    ) {
        let age_us =
            now_ns.saturating_sub(shim::counter_to_ns(start, crate::fence::COMMAND_TIMESTAMP_HZ))
                / 1000;
        dev_warn!(dev,
            "{} recovery gen {}: running render of asid {} (queues {}/{}): tiler start {} ({} us before the halt)\n",
            tag, gen, e.asid, e.aux_qid, qid, start, age_us,
        );
    }

    fn log_verdict_line(
        dev: &kernel::device::Device, tag: &str, gen: u64, (blamed_qid, asid): (i32, u32),
        is_guilty: bool, why: &str, m5_suffix: &str,
    ) {
        if is_guilty {
            dev_warn!(
                dev, "{} recovery gen {}: firmware blamed queue {}; asid {} guilty: {}{}\n",
                tag, gen, blamed_qid, asid, why, m5_suffix,
            );
        } else {
            dev_warn!(dev,
                "{} recovery gen {}: firmware blamed queue {}; asid {} collateral, its work discarded and its device kept: {}\n",
                tag, gen, blamed_qid, asid, why,
            );
        }
    }

    fn m5_restart_verdict(
        &self, fw_gen: u64, blamed_qid: i32, blamed_gen: u64, fault_asid: u32,
    ) -> u64 {
        let restart = self.reset_generation();
        let slots = self.slots.lock();
        Self::retire_all_slots_locked(&slots[..]);
        let owner = |(q, e): &(usize, &SlotEntry)| {
            e.reg_gen == blamed_gen && blamed_qid >= 0
                && (*q as i32 == blamed_qid || e.aux_qid as i32 == blamed_qid)
        };
        let blame = m5_restart_blame(
            blamed_qid, slots.iter().enumerate().filter_map(|(q, e)| e.as_ref().map(|e| (q, e)))
            .filter(|(_, e)| e.reg_gen == blamed_gen)
            .map(|(q, e)| (q as u32, e.aux_qid, e.asid, e.slot.in_flight())),
        );
        let suspects = || {
            slots.iter().enumerate().filter_map(|(q, e)| e.as_ref().map(|e| (q, e)))
                .filter(|(_, e)| Self::is_sksm_render(e)).filter_map(move |(q, e)| {
                    let start = e.slot.running_start();
                    let blamed = matches!(blame, M5Blame::Render(_)) && owner(&(q, e));
                    (start.is_some() || blamed).then_some((q, e, start))
                })
        };
        let dev = self.dev();
        let now_ns = shim::counter_to_ns(shim::timer_counter(), shim::timer_freq());
        if let Some(dev) = dev {
            for (qid, e, start) in suspects() {
                if let Some(start) = start {
                    Self::log_running_render(dev, "M5", fw_gen, qid, e, start, now_ns);
                }
            }
        }
        let mut running = 0u64;
        let progress = if fault_asid != 0 {
            None
        } else {
            let v = progress_verdict(suspects().map(|(_, e, start)| {
                if start.is_some() { running |= 1u64 << (e.asid & 63); }
                (e.asid, e.slot.running_before(restart), e.slot.vm_failed())
            }));
            for (_, e, _) in suspects() { e.slot.note_running(restart); }
            v
        };
        drop(slots);
        let guilty = match progress {
            _ if fault_asid != 0 => 1u64 << (fault_asid & 63),
            Some(p) => p.guilty,
            None => 0,
        };
        let Some(dev) = dev else { return guilty };
        let line = |asid, g, why| {
            Self::log_verdict_line(
                dev, "M5", fw_gen, (blamed_qid, asid), g, why, "; its VM's work fails",
            )
        };
        if fault_asid != 0 {
            line(fault_asid, true, "a GPU page fault of its VM");
        } else if let Some(p) = progress {
            for asid in (0..64u32).filter(|a| p.suspects & (1u64 << a) != 0) {
                let bit = 1u64 << asid;
                let why = if p.guilty & bit == 0 {
                    if running & bit != 0 {
                        "its render was running"
                    } else { "its blamed render was in flight" }
                } else if p.failed != 0 {
                    "its VM had failed before this restart"
                } else {
                    "its render pair was a suspect at the previous restart too, and none of its work ran to its end since"
                };
                line(asid, p.guilty & bit != 0, why);
            }
        } else {
            let why = match blame {
                M5Blame::Compute => "a compute queue, which a restart does not fail",
                M5Blame::Unowned => "no queue holds it",
                M5Blame::Idle | M5Blame::Render(_) => "nothing of it was in flight",
            };
            dev_warn!(
                dev, "M5 recovery gen {}: firmware blamed queue {}; no culprit: {}\n",
                fw_gen, blamed_qid, why,
            );
        }
        guilty
    }

    fn g17p_restart_verdict(
        &self, gen: u64, blamed_qid: i32, blamed_gen: u64, fault_asid: u32, fault_gen: u64,
    ) -> G17pVerdict {
        let slots = self.slots.lock();
        let verdict_gen = self.slot_reg_gen.load(Ordering::Relaxed);
        let restart = self.reset_generation();
        Self::retire_all_slots_locked(&slots[..]);
        let blamed = slots.iter()
            .enumerate().filter_map(|(qid, o)| o.as_ref().map(|e| (qid as i32, e)))
            .find(|&(qid, e)| {
                blamed_qid >= 0 && e.reg_gen == blamed_gen
                    && (qid == blamed_qid || e.aux_qid as i32 == blamed_qid)
            }).map(|(_, e)| e);
        let now_ns = shim::counter_to_ns(shim::timer_counter(), shim::timer_freq());
        let running = || {
            slots.iter().enumerate().filter_map(|(qid, o)| o.as_ref().map(|e| (qid, e)))
                .filter(|(_, e)| Self::is_sksm_render(e))
                .filter_map(|(qid, e)| e.slot.running_start().map(|start| (qid, e, start)))
        };
        if let Some(dev) = self.dev() {
            for (qid, e, start) in running() {
                Self::log_running_render(dev, "G17P", gen, qid, e, start, now_ns);
            }
        }
        let progress = g17p_progress_verdict(running().map(|(_, e, start)| {
            (e.asid, start, e.slot.running_before(restart), e.slot.vm_failed())
        }));
        let (verdict, why) = if fault_asid != 0 {
            (Blame::Guilty(fault_asid), "a GPU page fault of its VM")
        } else if let Some(progress) = progress {
            for (_, e, _) in running() {
                e.slot.note_running(restart);
                e.slot.note_collateral();
            }
            (Blame::Running(progress), "")
        } else {
            match blamed {
                None => (Blame::None, "the blamed queue has no owner"),
                Some(e) if !Self::is_sksm_render(e) => (
                    Self::unconfirmed(e.asid, core::iter::once(e)),
                    "the firmware's blame of a compute queue",
                ),
                Some(e) => match e.slot.g17p_front() {
                    Some(crate::fence::G17pFront::Unstarted) => (
                        Self::unconfirmed(e.asid, core::iter::once(e)),
                        "its blamed render reads unstarted",
                    ),
                    Some(crate::fence::G17pFront::Finished) => {
                        (Blame::None, "every render of the blamed pair finished")
                    }
                    Some(crate::fence::G17pFront::Started) | None => (
                        Self::unconfirmed(e.asid, core::iter::once(e)),
                        "the firmware's blame stands",
                    ),
                },
            }
        };
        drop(slots);
        let guilty = match verdict {
            Blame::Guilty(asid) => 1u64 << (asid & 63),
            Blame::Running(p) => p.guilty,
            Blame::Collateral(_) | Blame::None => 0,
        };
        if let Some(dev) = self.dev() {
            let line = |asid, g, why| {
                Self::log_verdict_line(dev, "G17P", gen, (blamed_qid, asid), g, why, "")
            };
            match verdict {
                Blame::Guilty(asid) => line(asid, true, why),
                Blame::Collateral(asid) => line(asid, false, why),
                Blame::Running(p) => {
                    for asid in (0..64u32).filter(|a| p.suspects & (1u64 << a) != 0) {
                        let why = if p.guilty & (1u64 << asid) == 0 {
                            if p.guilty != 0 {
                                "its render was running, behind the guilty VM's"
                            } else { "its render was running" }
                        } else if p.failed != 0 {
                            "its VM had failed before this restart"
                        } else {
                            "its render pair was running at the previous restart too, and none of its work ran to its end since"
                        };
                        line(asid, p.guilty & (1u64 << asid) != 0, why);
                    }
                }
                Blame::None => dev_warn!(
                    dev, "G17P recovery gen {}: firmware blamed queue {}; no culprit: {}\n",
                    gen, blamed_qid, why,
                ),
            }
        }
        G17pVerdict {
            guilty, before: if fault_asid != 0 && fault_gen != 0 { fault_gen } else { verdict_gen },
        }
    }

    fn unconfirmed<'a>(asid: u32, pairs: impl Iterator<Item = &'a SlotEntry> + Clone) -> Blame {
        if pairs.clone().any(|e| e.slot.collateral_before()) { return Blame::Guilty(asid); }
        for e in pairs { e.slot.note_collateral(); }
        Blame::Collateral(asid)
    }

    /// # Safety
    ///
    /// `p` is a live stamp cell.
    pub(super) unsafe fn read_stamp_word(p: *mut u8) -> u32 {
        shim::flush_inval_range(p, 64);
        // SAFETY: as the caller guarantees.
        u32::from_le(unsafe { core::ptr::read_volatile(p.cast::<u32>()) })
    }

    /// Arm the hang-detection watchdog. Strictly detects stalled/hung commands
    /// (never retires fences or polls completion; completion is IRQ-only).
    pub(crate) fn arm_progress_watchdog(&self) {
        let w = load_ptr::<shim::DelayedWorkCtx>(&self.progress_watchdog);
        if !w.is_null() && self.is_healthy() {
            let ms = if self.spec.is_classic_or_tier3() {
                crate::module_parameters::hang_timeout_ms.value().max(1)
            } else { SKSM_POLL_MS };
            shim::delayed_work_arm(w, ms);
        }
    }

    /// For the oldest command of slot `i`: whether an older one of its address space is still in
    /// flight in another watched slot, and when any of those slots last retired one.
    fn classic_same_vm_facts(
        slots: &[Option<SlotEntry>; MAX_QIDS as usize], i: usize,
    ) -> (bool, u64) {
        let Some(e) = slots[i].as_ref() else { return (false, 0); };
        let Some(own) = e.slot.head_published() else { return (false, 0); };
        let mut behind = false;
        let mut retired_at = 0;
        for (j, o) in slots.iter().enumerate() {
            let Some(o) = o.as_ref().filter(|o| {
                j != i && o.asid == e.asid && o.watch.as_ref().is_some_and(|w| w.sksm.is_none())
            }) else { continue; };
            behind |= o.slot.head_published().is_some_and(|p| p < own);
            retired_at = retired_at.max(o.slot.newest_retired().1);
        }
        (behind, retired_at)
    }

    pub(super) fn sksm_recovery_phase(&self) -> u32 {
        let priv_cpu = load_ptr::<u8>(&self.priv_cpu_ptr);
        if priv_cpu.is_null() || self.spec.is_classic_or_tier3() {
            return 0;
        }
        // SAFETY: `priv_cluster` covers `sksm_recovery_phase_off(self.spec) + 64` until
        // `shutdown()`.
        unsafe {
            let p = priv_cpu.add(sksm_recovery_phase_off(self.spec));
            shim::flush_inval_range(p, 64);
            u32::from_le(core::ptr::read_volatile(p.cast::<u32>()))
        }
    }

    pub(super) fn check_progress(&self) {
        if self.spec.is_tier3() {
            let parked = self.reclaim_parked_tier3();
            if self.is_healthy() { self.check_tier3_progress(); }
            if parked { self.arm_progress_watchdog(); }
            return;
        }
        if !self.is_healthy() { return; }
        let now = crate::fence::now_ns();
        let recovering = self.is_classic_recovering();
        let w = load_ptr::<shim::DelayedWorkCtx>(&self.progress_watchdog);
        if !self.spec.is_classic() && !recovering && self.sksm_recovery_phase() != 0 {
            queue_work(&self.classic_recovery_work);
            shim::delayed_work_arm(w, SKSM_POLL_MS);
            return;
        }
        let mut stalled = None;
        let mut timed_out = None;
        let mut timeout_kills: [Option<(u32, Arc<crate::queue::SksmContext>)>;
            SKSM_COMP_GRAPH_SLOTS] = [const { None }; SKSM_COMP_GRAPH_SLOTS];
        let mut timeout_kills_len = 0usize;
        let mut next: Option<u64> = None;
        let last_retire_ns;
        self.settle_failed_heads();
        {
            let mut slots = self.slots.lock();
            let mut facts = RetireFacts::default();
            for e in slots.iter().flatten() {
                let (newest, at) = e.slot.newest_retired();
                if newest > facts.newest {
                    facts.newest = newest;
                    facts.newest_at = at;
                }
                facts.retired_at = facts.retired_at.max(at);
            }
            last_retire_ns = self.sksm_last_retire_ns.load(Ordering::Acquire).max(facts.retired_at);
            for i in 0..slots.len() {
                let is_sksm = match slots[i].as_ref().and_then(|e| e.watch.as_ref()) {
                    Some(w) => w.sksm.is_some(),
                    None => continue,
                };
                if is_sksm {
                    if recovering {
                        let t = now.saturating_add(u64::from(SKSM_POLL_MS) * 1_000_000);
                        next = Some(next.map_or(t, |n| n.min(t)));
                        continue;
                    }
                    match self.check_sksm_head(&mut slots, i, now, facts) {
                        SksmHead::Idle => {}
                        SksmHead::Next(t) => next = Some(next.map_or(t, |n| n.min(t))),
                        SksmHead::TimedOut(t) => {
                            timed_out = Some(t);
                            break;
                        }
                    }
                    continue;
                }
                let (behind, peer_retired_at) = Self::classic_same_vm_facts(&slots, i);
                let Some(e) = slots[i].as_mut() else { continue; };
                let Some(mut w) = e.watch.clone() else { continue; };
                if w.tiling_stamp_cpu != 0 {
                    // SAFETY: a watched tiling stamp cell lives as long as the registration.
                    let t = unsafe { Self::read_stamp_word(w.tiling_stamp_cpu as *mut u8) };
                    if t != e.tiling_seen {
                        e.tiling_seen = t;
                        e.slot.note_progress(now);
                    }
                }
                if e.slot.head_waiting_on_producer() {
                    e.slot.note_progress(now);
                }
                let Some(own_since) = e.slot.progress_since() else { continue; };
                let published = e.slot.head_published().unwrap_or(0);
                let since = classic_wait_since(
                    &mut e.classic_wait, published, own_since, now, behind, peer_retired_at,
                );
                if since != own_since { e.slot.note_progress(since); }
                if let Some(ms) = e.slot.head_timeout_ms() { w.timeout_ms = ms; }
                if e.slot.head_long() { w.timeout_ms = classic_long_deadline_ms(w.timeout_ms); }
                let deadline = since.saturating_add(u64::from(w.timeout_ms) * 1_000_000);
                if now > deadline {
                    stalled = Some((w, e.asid, e.slot.in_flight()));
                    break;
                }
                next = Some(next.map_or(deadline, |n| n.min(deadline)));
            }
            if let Some(t) = timed_out.as_mut() {
                timeout_kills_len = self.fail_sksm_vm(&mut slots, t, &mut timeout_kills);
            }
        }
        if let Some(t) = timed_out.as_ref() {
            self.promote_held_kills(t.asid);
        }
        self.post_held_kills(HeldKillMode::Runtime);
        if let Some(t) = timed_out {
            self.report_sksm_timeout(&t, &timeout_kills[..timeout_kills_len]);
            let action = self.sksm_wedge.lock().note_timeout(
                t.asid, now, last_retire_ns, self.reset_generation(),
            );
            if let SksmWedgeAction::Escalate { distinct_asids, timeouts, elapsed_ms } = action {
                if self.escalate_sksm_wedge(
                    distinct_asids, timeouts, elapsed_ms, now, last_retire_ns,
                ) {
                    return;
                }
            }
            shim::delayed_work_arm(w, 1);
            return;
        }
        if !self.spec.is_classic() {
            self.sksm_wedge.lock().observe_progress(last_retire_ns, self.reset_generation());
        }
        if let Some((watch, asid, in_flight)) = stalled {
            if self.is_classic_recovering() {
                shim::delayed_work_arm(w, watch.timeout_ms.max(1));
                return;
            }
            if self.classic_recovery_phase() != 0 {
                queue_work(&self.classic_recovery_work);
                shim::delayed_work_arm(w, watch.timeout_ms.max(1));
                return;
            }
            if let Some(dev) = self.dev() {
                let what = if watch.tiling_stamp_cpu != 0 { "render pair" } else { "compute pipe" };
                dev_warn!(dev,
                    "{} GPU {} {} command has no completion-stamp progress for {} ms (asid {}, {} in flight); execution may still be active\n",
                    self.spec.name, what, watch.unit, watch.timeout_ms, asid, in_flight,
                );
            }
            self.fail_stop_with(
                ETIMEDOUT,
                "administrative command deadline exceeded without firmware recovery; retaining owners and fail-stop (not proof of quiescence)",
            );
            return;
        }
        if self.spec.is_classic() {
            self.classic_wake_next_waiter();
        }
        if let Some(deadline) = next {
            let ms = deadline.saturating_sub(now).div_ceil(1_000_000).max(1);
            shim::delayed_work_arm(w, u32::try_from(ms).unwrap_or(u32::MAX));
        }
    }

    /// Runs on each watchdog tick and after each acknowledged kill.
    pub(super) fn settle_failed_heads(&self) {
        let (now, rgen) = (crate::fence::now_ns(), self.reset_generation());
        let mut slots = self.slots.lock();
        let on_gpu = |e: &&mut SlotEntry| e.failed.is_some_and(|f| f.gone_at.is_none());
        for e in slots.iter_mut().flatten().filter(on_gpu) {
            let killed = e.watch.as_ref().and_then(|w| w.sksm.as_ref())
                .is_some_and(|w| self.was_cookie_killed(w.ctx.kill_cookie()));
            let hw_stamp = Self::completion_stamp(e);
            e.settle_failed(now, hw_stamp, killed, rgen);
        }
    }

    fn check_sksm_head(
        &self,
        slots: &mut [Option<SlotEntry>; MAX_QIDS as usize],
        i: usize, now: u64,
        facts: RetireFacts,
    ) -> SksmHead {
        const NS_PER_MS: u64 = 1_000_000;
        let poll_ns = SKSM_POLL_NS;
        let live = |at: u64| at != 0 && now.saturating_sub(at) < SKSM_LIVENESS_NS;
        let Some(e) = slots[i].as_ref() else { return SksmHead::Idle; };
        let Some(since) = e.slot.progress_since() else {
            if let Some(e) = slots[i].as_mut() { e.head = HeadWatch::default(); }
            return SksmHead::Idle;
        };
        let mut head = if e.head.since == since {
            e.head
        } else { sksm_head_watch(since, e.slot.take_head_carry(), poll_ns) };
        let decided = if now < head.next_expiry {
            None
        } else {
            let own = e.slot.head_published().unwrap_or(0);
            let asid = e.asid;
            let allowance = sksm_allowance_ms(e.slot.allowance_ms());
            let at_head = now.saturating_sub(head.origin);
            let long = e.slot.head_long();
            let shared = if self.spec.is_m5_family() {
                own != 0 && facts.newest > own && live(facts.newest_at)
            } else {
                live(facts.retired_at) || sksm_head_shares(
                    long,
                    head.shared,
                    slots.iter().enumerate().filter(|&(j, _)| j != i).filter_map(|(_, o)| {
                        let o = o.as_ref()?;
                        let w = o.watch.as_ref()?.sksm.as_ref()?;
                        let other_long = o.slot.head_long();
                        let foreign = o.asid != asid;
                        let other_since = if !foreign && other_long {
                            o.slot.progress_since()
                        } else {
                            None
                        };
                        let in_budget = foreign || other_since.is_some_and(|s| {
                            sksm_head_in_own_budget(
                                &o.head, s, now, sksm_allowance_ms(o.slot.allowance_ms()),
                                other_long,
                            )
                        });
                        let bounded_share = !foreign && !w.render && other_since.is_some_and(|s| {
                            sksm_head_in_bounded_share(&o.head, s, now)
                        });
                        Some(SksmPeerHead {
                            foreign,
                            render: w.render,
                            long: other_long,
                            in_budget,
                            bounded_share,
                        })
                    }),
                )
            };
            let blocker = slots.iter().enumerate().filter(|&(j, _)| j != i)
                .filter_map(|(_, o)| o.as_ref())
                .filter(|o| o.asid != asid && o.watch.as_ref().is_some_and(|w| w.sksm.is_some()))
                .filter_map(|o| Some((o.slot.head_published()?, o)))
                .filter(|&(published, _)| published < own).min_by_key(|&(published, _)| published)
                .map(|(_, o)| {
                    let a = sksm_allowance_ms(o.slot.allowance_ms());
                    let inside = a > SKSM_DEFAULT_ALLOWANCE_MS && o.slot.progress_since()
                            .is_some_and(|s| now.saturating_sub(s) < u64::from(a) * NS_PER_MS);
                    (o.asid, inside)
                });
            let at_head_ms = at_head / NS_PER_MS;
            let mut blocker_asid = blocker.map(|(b, _)| b);
            let renewal = sksm_renewal(
                &mut head, at_head_ms, allowance, long, shared, blocker.map(|(_, inside)| inside),
            ).or_else(|| {
                let (why, b) = sksm_renewal_behind_failed(
                    &mut head, &slots[..], &self.gone_heads.lock(), asid, own, now,
                )?;
                blocker_asid = Some(b);
                Some(why)
            });
            if let Some(why) = renewal {
                head.next_expiry = now.saturating_add(poll_ns);
                e.slot.set_head_watch(head.account());
                if why != Renewal::Allowance {
                    let render = e.watch.as_ref().and_then(|w| w.sksm.as_ref())
                        .is_some_and(|w| w.render);
                    self.log_sksm_renewal(
                        why, render, asid, i, at_head_ms, allowance, &head, blocker_asid,
                    );
                }
                None
            } else {
                let w = e.watch.as_ref().and_then(|w| w.sksm.as_ref());
                Some(SksmTimeout {
                    asid, ev: i as u32, render: w.is_some_and(|w| w.render), at_head_ms,
                    allowance_ms: allowance, shared: head.shared, deferrals: head.deferrals,
                    behind_failed: head.behind_failed, excused: head.excused, failed_commands: 0,
                    failed_render_mask: 0,
                })
            }
        };
        if let Some(e) = slots[i].as_mut() { e.head = head; }
        match decided {
            Some(t) => SksmHead::TimedOut(t),
            None => SksmHead::Next(head.next_expiry),
        }
    }

    fn fail_sksm_vm(
        &self,
        slots: &mut [Option<SlotEntry>; MAX_QIDS as usize],
        t: &mut SksmTimeout,
        kills: &mut [Option<(u32, Arc<crate::queue::SksmContext>)>; SKSM_COMP_GRAPH_SLOTS],
    ) -> usize {
        let kill_count = collect_sksm_timeout_kills(
            t.asid,
            t.ev,
            slots.iter().enumerate().filter_map(|(ev, o)| {
                let o = o.as_ref()?;
                if o.asid != t.asid { return None; }
                let w = o.watch.as_ref()?.sksm.as_ref()?;
                let in_flight = o.slot.in_flight();
                let kill_ctx = (w.watchdog_kill && (in_flight != 0 || ev as u32 == t.ev))
                    .then(|| w.ctx.clone());
                Some((ev as u32, o.asid, in_flight, kill_ctx))
            }),
            Arc::ptr_eq,
            kills,
        );
        let mut marked = false;
        let rgen = self.reset_generation();
        for (qid, o) in slots.iter_mut().enumerate() {
            let Some(o) = o.as_mut() else { continue; };
            let Some(sksm) = o.watch.as_ref().and_then(|w| w.sksm.as_ref()) else { continue; };
            if o.asid != t.asid { continue; }
            sksm.ctx.note_failed();
            if !marked {
                o.slot.note_fault_errno_hardirq(
                    kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT,
                    ETIMEDOUT.to_errno(),
                );
                marked = true;
            }
            if sksm.render {
                self.cancel_idle_fl_for_fs_qid(qid as u32);
                if qid < u128::BITS as usize {
                    t.failed_render_mask |= 1u128 << qid;
                }
            }
            t.failed_commands += o.slot.in_flight();
            o.time_out(ETIMEDOUT, rgen);
            o.slot.kick_worker();
        }
        kill_count
    }

    #[allow(clippy::too_many_arguments)]
    fn log_sksm_renewal(
        &self, why: Renewal, render: bool, asid: u32, qid: usize, at_head_ms: u64,
        allowance_ms: u32, head: &HeadWatch, blocker: Option<u32>,
    ) {
        let Some(dev) = self.dev() else { return };
        let reason = match why {
            Renewal::Allowance => "inside its allowance",
            Renewal::Execution => "it traces rays or builds acceleration structures",
            Renewal::Replayed => "a restart published it again; its renewals are kept",
            Renewal::Shared => "the GPU is shared",
            Renewal::Excused => "behind another VM's older command inside that one's allowance",
            Renewal::Deferred => "behind another VM's older command",
            Renewal::Waiting => {
                "behind another VM's older command, past its deferrals; that one's watchdog settles it"
            }
            Renewal::BehindFailed => "behind another VM's failed command",
        };
        dev_info!(dev,
            "watchdog renewed a {} command of asid {} (QID {}): {} (blocker asid {}); at the head {} ms, allowance {} ms, sharing renewals {}/{}, deferrals {}/{}, behind failed work {}/{}, excused {}/{}\n",
            if render { "render" } else { "compute" }, asid, qid, reason,
            blocker.map_or(-1, i64::from), at_head_ms, allowance_ms,
            head.shared, SKSM_SHARED_RENEWALS, head.deferrals, SKSM_MAX_RENEWALS,
            head.behind_failed, SKSM_MAX_RENEWALS, head.excused, SKSM_EXCUSE_LIMIT,
        );
    }

    fn report_sksm_timeout(
        &self, t: &SksmTimeout, kills: &[Option<(u32, Arc<crate::queue::SksmContext>)>],
    ) {
        self.clear_j813_last_fragment_mask(t.failed_render_mask);
        let dev = self.dev();
        if let Some(dev) = dev {
            dev_warn!(dev,
                "watchdog gave up on a {} command of asid {} (QID {}): at the head {} ms, allowance {} ms, sharing renewals {}/{}, deferrals {}/{}, behind failed work {}/{}, excused {}/{}\n",
                if t.render { "render" } else { "compute" }, t.asid, t.ev, t.at_head_ms,
                t.allowance_ms, t.shared, SKSM_SHARED_RENEWALS, t.deferrals, SKSM_MAX_RENEWALS,
                t.behind_failed, SKSM_MAX_RENEWALS, t.excused, SKSM_EXCUSE_LIMIT,
            );
            dev_warn!(dev,
                "GPU work of a client failed (ETIMEDOUT, asid {}, {} commands in flight); the client sees a lost device\n",
                t.asid, t.failed_commands,
            );
        }
        for (ev, ctx) in kills.iter().flatten() {
            let cookie = SKSM_WATCHDOG_KILL | (u64::from(*ev) + 1) | (t.at_head_ms << 8);
            let Some(killed) = ctx.watchdog_kill(cookie) else { continue };
            if let Some(dev) = dev {
                let st = if killed {
                    "posted"
                } else {
                    "not consumed, left to the queue's teardown"
                };
                dev_warn!(
                    dev,
                    "ContextKill of the timed-out compute context of QID {} (cookie {:#x}): {}\n",
                    ev, cookie, st,
                );
            }
        }
    }

    #[inline(never)]
    fn log_sksm_wedge_diagnostics(
        &self, distinct_asids: u32, timeouts: u32, elapsed_ms: u64, now_ns: u64,
        last_retire_ns: u64, phase: u32,
    ) {
        let Some(dev) = self.dev() else { return };
        let retire_age_ms = if last_retire_ns != 0 {
            now_ns.saturating_sub(last_retire_ns) / 1_000_000
        } else {
            now_ns / 1_000_000
        };
        let last_frag = if self.spec.is_j813_forms() {
            *self.j813_last_fragment.lock()
        } else {
            0
        };
        let pri_ctrl = self.pri_ctrl_state();
        let mut devctl_state = (0u32, 0u32, 0u32);
        let mut busy_rings = [(0usize, 0u32, 0u32, 0u32); 4];
        let mut busy_n = 0usize;
        if self.is_healthy() && !self.sksm_parked.load(Ordering::Acquire) {
            let tx = self.sksm_tx.lock();
            if !self.sksm_parked.load(Ordering::Acquire) {
                if !pri_ctrl.is_null() {
                    shim::flush_inval_range(
                        pri_ctrl.cast::<u8>(),
                        core::mem::size_of::<FwRingState>(),
                    );
                    // SAFETY: `pri_ctrl` is a device-lifetime WC ring state owned by `init_store`.
                    devctl_state = unsafe {
                        (
                            u32::from_le(core::ptr::read_volatile(&raw const (*pri_ctrl).producer)),
                            u32::from_le(core::ptr::read_volatile(&raw const (*pri_ctrl).consumer)),
                            u32::from_le(
                                core::ptr::read_volatile(&raw const (*pri_ctrl).completion),
                            ),
                        )
                    };
                }
                for (idx, &st) in tx.work_states.iter().enumerate() {
                    if st.is_null() { continue; }
                    // SAFETY: `work_states[idx]` points to a live WC `FwRingState` in `init_store`.
                    let (prod, cons, done) = unsafe {
                        (
                            u32::from_le(core::ptr::read_volatile(&raw const (*st).producer)),
                            u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer)),
                            u32::from_le(core::ptr::read_volatile(&raw const (*st).completion)),
                        )
                    };
                    if prod != cons || prod != done {
                        if busy_n < busy_rings.len() {
                            busy_rings[busy_n] = (idx, prod, cons, done);
                        }
                        busy_n += 1;
                    }
                }
            }
        }
        dev_err!(dev,
            "{} SKSM timeout-only global wedge: {} timeouts across {} ASIDs over {} ms with zero completions (last_retire_age={} ms, recovery_phase={}, j813_last_frag={:#x}, devctl p/c/d={}/{}/{}, stalled_work_rings={})\n",
            self.spec.name, timeouts, distinct_asids, elapsed_ms, retire_age_ms, phase, last_frag,
            devctl_state.0, devctl_state.1, devctl_state.2, busy_n,
        );
        for &(idx, prod, cons, done) in busy_rings.iter().take(busy_n.min(busy_rings.len())) {
            dev_err!(dev,
                "{} SKSM wedged work ring {}: prod={} cons={} done={}\n",
                self.spec.name, idx, prod, cons, done,
            );
        }
    }

    #[inline(never)]
    fn escalate_sksm_wedge(
        &self, distinct_asids: u32, timeouts: u32, elapsed_ms: u64, now_ns: u64,
        last_retire_ns: u64,
    ) -> bool {
        if self.is_classic_recovering() {
            return false;
        }
        let phase = self.sksm_recovery_phase();
        if phase != 0 {
            queue_work(&self.classic_recovery_work);
            let w = load_ptr::<shim::DelayedWorkCtx>(&self.progress_watchdog);
            shim::delayed_work_arm(w, SKSM_POLL_MS);
            return true;
        }
        self.log_sksm_wedge_diagnostics(
            distinct_asids, timeouts, elapsed_ms, now_ns, last_retire_ns, phase,
        );
        self.fail_stop_with(
            ETIMEDOUT,
            "SKSM GPU wedged: repeated multi-client timeouts with zero completions and no firmware recovery; retaining owners and fail-stop",
        );
        true
    }

    pub(crate) fn fail_stop(&self, why: &str) { self.fail_stop_with(EIO, why); }

    pub(crate) fn fail_stop_with(&self, err: Error, why: &str) {
        if !self.healthy.swap(false, Ordering::AcqRel) { return; }
        self.clear_non_posting_idle_fl_slots();
        self.unpause_sleep();
        let dev = self.dev();
        if let Some(dev) = dev {
            dev_err!(dev, "{}\n", why);
        }
        if self.spec.is_classic() {
            self.discard_classic_tx_coalesced();
            self.floor_classic_power(err);
        } else if self.spec.is_m5_family() { shim::delayed_work_mod(self.m5_thermal_work(), 0); }
        self.fail_all_slots(err, true);
        if let Some(dev) = dev {
            dev_err!(dev, "fail-stop ({:?}); GPU unusable until reboot\n", err);
        }
        queue_work(&self.wedged_work);
    }

    pub(super) fn report_wedged(&self) {
        let Some(ddev) = self.wedge_target.lock().clone() else { return };
        if let Err(e) = ddev.report_wedged() {
            if let Some(dev) = self.dev() {
                dev_warn!(dev, "could not deliver the wedged uevent ({:?})\n", e);
            }
        }
    }

    pub(crate) fn set_wedge_target(&self, ddev: ARef<crate::driver::AuroraDrmDevice>) {
        *self.wedge_target.lock() = Some(ddev);
    }

    pub(crate) fn abort_all_slots(&self, err: Error) { self.fail_all_slots(err, err == EIO); }

    fn fail_all_slots(&self, err: Error, lost: bool) {
        let mut told = 0u64;
        for i in 0..(MAX_QIDS as usize) {
            let slots = self.slots.lock();
            if let Some(ent) = slots[i].as_ref() {
                if lost {
                    let (in_flight, issued, retired) = ent.slot.flight_snapshot();
                    ent.slot.note_fault_hardirq(
                        kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST,
                    );
                    if in_flight != 0 && told & (1u64 << (ent.asid & 63)) == 0 {
                        told |= 1u64 << (ent.asid & 63);
                        if let Some(dev) = self.dev() {
                            dev_warn!(dev,
                                "GPU work of a client failed ({:?}, asid {}, {} commands in flight on event {}, issued stamp {}, retired stamp {}); the client sees a lost device\n",
                                err, ent.asid, in_flight, i, issued, retired,
                            );
                        }
                    }
                }
                ent.slot.abort_all(err);
                self.clear_slot_if_idle(i as u32, &ent.slot);
            }
        }
        self.force_clear_pmp_gpu_busy();
        self.classic_wake_all_waiters();
    }

    pub(super) fn halt_asc_cpu(&self) {
        if self.asc_base.is_null() || self.asc_size < (regs::ASC_CPU_STATUS + 4) as u64 { return; }
        for _ in 0..50 {
            // SAFETY: `ASC_CPU_STATUS` is within `asc_size`.
            let st = unsafe {
                core::ptr::read_volatile(self.asc_base.add(regs::ASC_CPU_STATUS).cast::<u32>())
            };
            if (st & regs::ASC_CPU_STATUS_DOWN) != 0 { break; }
            fsleep(Delta::from_micros(100));
        }
        // SAFETY: `ASC_CPU_CONTROL` is within `asc_size`.
        unsafe {
            let p = self.asc_base.add(regs::ASC_CPU_CONTROL).cast::<u32>();
            let v1 = core::ptr::read_volatile(p);
            core::ptr::write_volatile(p, v1 & !regs::ASC_CPU_RUN);
            let v2 = core::ptr::read_volatile(p);
            core::ptr::write_volatile(p, v2 & !regs::ASC_CPU_RUN);
        }
        shim::dsb_sy();
    }
}
