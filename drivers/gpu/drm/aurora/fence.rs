// SPDX-License-Identifier: GPL-2.0-only

//! Lock-minimal per-QID hard-IRQ stamp-to-fence retirement ring and
//! avoid-ID hardware flush slot allocator.

use core::sync::atomic::{AtomicPtr, AtomicU32, AtomicU64, AtomicU8, Ordering};
use kernel::bindings;
use kernel::dma_fence::{Fence, FenceContexts, FenceObject, FenceOps, RawDmaFence};
use kernel::drm::gem::{BaseObject, IntoGEMObject};
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::sync::{new_spinlock_irq, Arc, SpinLockIrq};
use kernel::time::{ClockSource, Monotonic};
use kernel::uapi;

use crate::gem::AuroraBo;
use crate::qos::{QosOwner, SksmQos};
use crate::shim;

/// The order in which commands were published, across every queue of the device: each command's
/// ordinal (`StampEntry::published`), for the SKSM watchdog, which tells from it whether a
/// command is being overtaken or waits behind an older one (stock's publication ordinals,
/// g17/timeout.rs `overtaken` and `blocker`).
static PUBLICATIONS: AtomicU64 = AtomicU64::new(0);

/// Monotonic time in ns (stock g16 `now_ns`, g16/recovery.rs:32-35). Any context.
pub(crate) fn now_ns() -> u64 {
    <Monotonic as ClockSource>::ktime_get() as u64
}

/// Pinned kernel vmap of a user timestamp/query BO cell written in hard-IRQ
/// before completion fence signaling and unmapped lazily in task context.
pub(crate) struct TimestampWrite {
    bo: ARef<AuroraBo>,
    cookie: *mut shim::GemVmapCookie,
    cpu: *mut u8,
    offset: usize,
    is_wb: bool,
    /// Which firmware tick the cell takes (`FwTimes::words`): 0 and 1 the first stage's
    /// (tiling or compute) start and end, 2 and 3 the fragment stage's.
    which: usize,
}

// SAFETY: `TimestampWrite` holds an `ARef<AuroraBo>` and an active `drm_gem_shmem_vmap`
// until `Drop` (which runs strictly in task context via `drain_retired_timestamps`).
unsafe impl Send for TimestampWrite {}

impl TimestampWrite {
    pub(crate) fn new(bo: ARef<AuroraBo>, offset: usize, which: usize) -> Result<Self> {
        if offset.checked_add(8).is_none_or(|e| e > bo.size()) || which > 3 {
            return Err(EINVAL);
        }
        let is_wb = (bo.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_WRITEBACK) != 0;
        let (cpu, cookie) = shim::gem_vmap(bo.as_raw()).ok_or(ENOMEM)?;
        Ok(Self {
            bo,
            cookie,
            cpu,
            offset,
            is_wb,
            which,
        })
    }

    #[inline]
    pub(crate) fn write_hardirq(&self, ts: u64) {
        let val = ts.max(1).to_le();
        // SAFETY: `offset + 8 <= bo.size()` was verified in `new()` and `cpu` is vmapped.
        unsafe {
            let p = self.cpu.add(self.offset);
            if ((p as usize) & 7) == 0 {
                core::ptr::write_volatile(p.cast::<u64>(), val);
            } else {
                for (i, b) in val.to_ne_bytes().iter().enumerate() {
                    core::ptr::write_volatile(p.add(i), *b);
                }
            }
            if self.is_wb {
                shim::clean_range(p, 8);
            }
        }
    }
}

impl Drop for TimestampWrite {
    fn drop(&mut self) {
        if !self.cookie.is_null() {
            shim::gem_vunmap(self.bo.as_raw(), self.cookie);
            self.cookie = core::ptr::null_mut();
        }
    }
}

/// Intrusive singly-linked list node owning a command's host timestamp writes so it can be
/// linked onto `TsDropList` under a leaf spinlock with zero allocation and zero capacity limit.
pub(crate) struct TsDropNode {
    pub(crate) writes: KVec<TimestampWrite>,
    next: Option<KBox<TsDropNode>>,
}

impl TsDropNode {
    pub(crate) fn new(writes: KVec<TimestampWrite>) -> Result<KBox<Self>> {
        Ok(KBox::new(Self { writes, next: None }, GFP_KERNEL)?)
    }
}

/// Unbounded O(1) LIFO list of `KBox<TsDropNode>`s: pushing never allocates or fails, and
/// draining swaps the head pointer and drops nodes iteratively in sleepable task context.
pub(crate) struct TsDropList {
    head: Option<KBox<TsDropNode>>,
}

impl TsDropList {
    pub(crate) const fn new() -> Self {
        Self { head: None }
    }

    pub(crate) fn push(&mut self, mut node: KBox<TsDropNode>) {
        node.next = self.head.take();
        self.head = Some(node);
    }

    pub(crate) fn take_all(&mut self) -> Self {
        Self {
            head: self.head.take(),
        }
    }
}

impl Drop for TsDropList {
    fn drop(&mut self) {
        let mut cur = self.head.take();
        while let Some(mut node) = cur {
            cur = node.next.take();
            drop(node);
        }
    }
}

/// Where a command's start and end ticks come from: a record the queue owns, keeps mapped
/// while the command can retire, and zeroes before each use (stock
/// g17/queue/render/memory.rs:799-829), or, for SKSM compute, the firmware's completion record.
#[derive(Clone, Copy)]
pub(crate) enum FwTimes {
    /// None: the command's user timestamp cells get the retirement time.
    None,
    /// M5 compute: `[start, end]` of its compute completion record, zero until
    /// `StampSlot::note_compute_record` hands it over (stock takes M5 compute execution times
    /// from that record, g17/queue/compute.rs:1550-1582).
    M5Compute([u64; 2]),
    /// G17P compute: as M5 compute (stock takes G17P's from the same ring, with the same
    /// retirement).
    G17pCompute([u64; 2]),
    /// G17P render: the pass's `[start, end]`, stock's `[start, start, start, end]`.
    G17pRender(*const u64),
    /// M5 render: `[tiling start, tiling end, fragment start, fragment end]`.
    M5Render(*const u64),
    /// Classic compute: the work's `[start, end]`, 4-byte aligned (stock 26B123 `work_ticks`,
    /// g16/fw/work/compute.rs:104-126, read as g16/poll.rs:1057-1084 reads them).
    ClassicCompute(*const u8),
    /// Classic render: the pass's TA `[start, end]` and, 0x20 on, its FS `[start, end]` in its
    /// scene (stock g16/poll.rs:2125-2131).
    ClassicRender(*const u8),
}

impl FwTimes {
    /// Whether each stage of `t` (`words`), the first (tiling or compute) and the fragment, has
    /// a start and ends after it. Compute has only the first stage. A G17P render's stages are
    /// one pass, so they stand or fall together.
    fn stages(self, t: &[u64; 4]) -> [bool; 2] {
        let stage_ok = |s: u64, e: u64| s != 0 && e >= s;
        match self {
            Self::None => [false, false],
            Self::M5Compute(_) | Self::G17pCompute(_) | Self::ClassicCompute(_) => {
                [stage_ok(t[0], t[1]), false]
            }
            Self::G17pRender(_) => {
                let ok = stage_ok(t[0], t[1]) && stage_ok(t[2], t[3]);
                [ok, ok]
            }
            Self::M5Render(_) | Self::ClassicRender(_) => {
                [stage_ok(t[0], t[1]), stage_ok(t[2], t[3])]
            }
        }
    }

    /// Whether every stage of `t` (`words`) has a start and ends after it (`stages`).
    fn valid(self, t: &[u64; 4]) -> bool {
        match (self, self.stages(t)) {
            (Self::M5Compute(_) | Self::G17pCompute(_) | Self::ClassicCompute(_), [first, _]) => {
                first
            }
            (_, [first, fragment]) => first && fragment,
        }
    }

    /// The ns each user timestamp cell (`TimestampWrite::which`) of a command that completed
    /// gets, from its ticks `t` (`words`) and its retirement time `retired_ns`. A stage with its
    /// own start and end (`stages`) keeps them, as stock publishes each stage's ticks; firmware
    /// need not write a render's tiling end. A stage without them gets the retirement time,
    /// held in order with the other stage: a tiling stage at or before the fragment start, a
    /// fragment stage at or after the tiling end. A tiling stage without its end still keeps a
    /// written start at or before the fragment start, as Borealis reads a render's begin from
    /// it; its end is then the retirement time held between that start and the fragment start.
    /// Each stage's start is then at or before its end, and the tiling start at or before the
    /// fragment start and end, so a span from the tiling start to the fragment end is never
    /// negative.
    pub(crate) fn user_ns(self, t: Option<&[u64; 4]>, retired_ns: u64) -> [u64; 4] {
        let Some(t) = t else {
            return [retired_ns; 4];
        };
        /* Only a stage `stages` accepted is converted, and a tiling start at or before an
         * accepted fragment start: the conversion is monotonic, so it is no later than that
         * stage's. */
        let ns = |tick| shim::counter_to_ns(tick, COMMAND_TIMESTAMP_HZ);
        match self.stages(t) {
            [true, true] => [ns(t[0]), ns(t[1]), ns(t[2]), ns(t[3])],
            [true, false] => {
                let (start, end) = (ns(t[0]), ns(t[1]));
                let fragment = retired_ns.max(end);
                [start, end, fragment, fragment]
            }
            [false, true] => {
                let (start, end) = (ns(t[2]), ns(t[3]));
                let ts = if t[0] != 0 && t[0] <= t[2] {
                    ns(t[0])
                } else {
                    retired_ns.min(start)
                };
                let te = retired_ns.min(start).max(ts);
                [ts, te, start, end]
            }
            [false, false] => [retired_ns; 4],
        }
    }

    /// Whether firmware finished the command of `t` (`words`) by the ticks it wrote: its last
    /// stage, a render's fragment stage or a G17P compute command's completion record, has a
    /// start and ends after it. Firmware need not write a render's tiling end. An M5 compute
    /// command never counts by its record: stock retires one only at its stamp
    /// (`StampSlot::front_finished`).
    fn finished(self, t: &[u64; 4]) -> bool {
        let stage_ok = |s: u64, e: u64| s != 0 && e >= s;
        match self {
            Self::None | Self::M5Compute(_) => false,
            Self::G17pCompute(_) | Self::ClassicCompute(_) => stage_ok(t[0], t[1]),
            _ => stage_ok(t[2], t[3]),
        }
    }

    /// `[first stage start, end, fragment start, end]` in timer ticks as firmware left them, a
    /// stage it did not write included. Compute fills only the first stage.
    fn words(self) -> Option<[u64; 4]> {
        /* An SKSM render's record and a Classic scene are write-combined; a Classic compute
         * command's work image is write-back, which firmware wrote behind the CPU cache and the
         * kick left clean. */
        let (p, offs, cached): (*const u8, &[usize], bool) = match self {
            Self::None => return None,
            Self::M5Compute([start, end]) | Self::G17pCompute([start, end]) => {
                return Some([start, end, 0, 0]);
            }
            Self::G17pRender(p) => (p.cast(), &[0, 8], false),
            Self::M5Render(p) => (p.cast(), &[0, 8, 0x10, 0x18], false),
            Self::ClassicCompute(p) => (p, &[0, 8], true),
            Self::ClassicRender(p) => (p, &[0, 8, 0x20, 0x28], false),
        };
        if cached {
            shim::flush_inval_range(p, offs[offs.len() - 1] + 8);
        } else if matches!(self, Self::ClassicRender(_)) {
            /* After the stamp read that found the pass done (stock g16's `rmb` and `r64`,
             * g16/poll.rs:1544, g16/object.rs:292-334). */
            shim::dsb_ld();
        } else {
            /* After the stamp read that found the command done (stock `fence(Acquire)`,
             * g17/port.rs:1022-1028). */
            core::sync::atomic::fence(Ordering::Acquire);
        }
        let mut w = [0u64; 4];
        for (v, &o) in w.iter_mut().zip(offs) {
            /* In halves: Classic compute ticks are only 4-byte aligned. */
            // SAFETY: the record holds the u64 at `o` and stays mapped while the command can
            // retire.
            let (lo, hi) = unsafe {
                (
                    core::ptr::read_volatile(p.add(o).cast::<u32>()),
                    core::ptr::read_volatile(p.add(o + 4).cast::<u32>()),
                )
            };
            *v = u64::from(u32::from_le(lo)) | (u64::from(u32::from_le(hi)) << 32);
        }
        Some(match self {
            Self::G17pRender(_) => [w[0], w[0], w[0], w[1]],
            _ => w,
        })
    }

    /// Whether `ticks` (`words`, `valid`) are the zero-length record G17P firmware leaves for a
    /// command it retired without running it, as on a QID it still has killed (stock
    /// `retirement::unexecuted`, g17/queue/compute.rs:2497-2507). Only G17P records are judged.
    fn unexecuted(self, ticks: Option<&[u64; 4]>) -> bool {
        match (self, ticks) {
            (Self::G17pCompute(_), Some(t)) => t[0] == t[1],
            (Self::G17pRender(_), Some(t)) => t[0] == t[3],
            _ => false,
        }
    }
}

/// The rate of the firmware's command ticks (`FwTimes`), the 24 MHz system counter (stock
/// `cfg::COMMAND_TIMESTAMP_HZ`): a constant, so retirement makes no call to read it. The CPU's
/// counter counts the same time base at CNTFRQ_EL0, 1 GHz on M5 and A18 Pro (stock
/// g17/mod.rs:2414-2422), so a firmware tick becomes CPU time only through ns.
pub(crate) const COMMAND_TIMESTAMP_HZ: u64 = 24_000_000;

/// Engines of a DRM file's busy time (`EngineTime`).
pub(crate) const ENGINE_TILING: usize = 0;
pub(crate) const ENGINE_RENDER: usize = 1;
pub(crate) const ENGINE_COMPUTE: usize = 2;

/// A DRM file's busy time per engine in ns, charged at retirement from the firmware ticks of
/// each command that completed (stock usage.rs `Client::add`), as each queue's union of them
/// (`charge`).
pub(crate) struct EngineTime {
    ns: [core::sync::atomic::AtomicU64; 3],
}

impl EngineTime {
    pub(crate) const fn new() -> Self {
        Self {
            ns: [const { core::sync::atomic::AtomicU64::new(0) }; 3],
        }
    }

    pub(crate) fn ns(&self, engine: usize) -> u64 {
        self.ns[engine].load(core::sync::atomic::Ordering::Relaxed)
    }

    fn add(&self, engine: usize, start: u64, end: u64) {
        let freq = COMMAND_TIMESTAMP_HZ;
        if end <= start {
            return;
        }
        let ticks = end - start;
        let ns = (ticks / freq) * 1_000_000_000 + (ticks % freq) * 1_000_000_000 / freq;
        self.ns[engine].fetch_add(ns, core::sync::atomic::Ordering::Relaxed);
    }

    /// Charge a retired command's `ticks` (`FwTimes::words`), each stage that has its own start
    /// and end (`add_union`), for the queue whose marks are
    /// `covered`. Firmware runs several commands of a queue at once, and the sum of their
    /// overlapping stages exceeds the time the engine was busy (three seconds of compute per
    /// second at depth 4). A queue's stages retire in the order they started, so, as stock's
    /// per-queue `Lane` does (usage.rs:144-173), each engine is charged only the part of a stage
    /// after the latest end charged so far. Queues of one file still add up, one union each.
    fn charge(&self, is_compute: bool, t: &[u64; 4], covered: &mut [u64; 3]) {
        if is_compute {
            self.add_union(ENGINE_COMPUTE, t[0], t[1], covered);
        } else {
            self.add_union(ENGINE_TILING, t[0], t[1], covered);
            self.add_union(ENGINE_RENDER, t[2], t[3], covered);
        }
    }

    /// Charge the part of `start..end` after `covered[engine]`, which moves to `end`. A mark
    /// more than `DISCONTINUITY_S` past `start` means the ticks jumped: the mark restarts at
    /// the stage instead of holding back every later charge (stock `union_mark`).
    fn add_union(&self, engine: usize, start: u64, end: u64, covered: &mut [u64; 3]) {
        if start == 0 || end <= start {
            return;
        }
        let mark = &mut covered[engine];
        let limit = COMMAND_TIMESTAMP_HZ * DISCONTINUITY_S;
        let from = if mark.saturating_sub(start) > limit {
            start
        } else {
            start.max(*mark)
        };
        if from >= end {
            return;
        }
        *mark = end;
        self.add(engine, from, end);
    }
}

/// Seconds a queue's busy-time mark may lie past a stage's start before the ticks are taken to
/// have jumped (stock usage.rs `DISCONTINUITY_S`).
const DISCONTINUITY_S: u64 = 60;

pub(crate) const STAMP_RING_SIZE: usize = 64;
const STAMP_RING_MASK: usize = STAMP_RING_SIZE - 1;

pub(crate) struct AuroraFenceData {
    pub(crate) is_compute: bool,
    /// The committed kick another queue of the VM may wait for in firmware instead of on this
    /// fence (`export_source`): `FwSource::dep_word` with `SOURCE_RENDER` and `SOURCE_VALID`,
    /// then the VM and the reset generation it was committed in. Zero when there is none.
    source: [AtomicU64; 3],
}

/// The `dma_fence_ops` of `AuroraFenceData` fences, which tell them apart from other drivers'
/// (`fw_source`). Every fence of a slot comes from `StampSlot::prepare` or `ended_fence`.
static AURORA_FENCE_OPS: AtomicPtr<bindings::dma_fence_ops> = AtomicPtr::new(core::ptr::null_mut());

const SOURCE_VALID: u64 = 1 << 63;
const SOURCE_RENDER: u64 = 1 << 62;
const SOURCE_HOST_TS: u64 = 1 << 61;

/// A committed kick another queue of the same VM may wait for in firmware, through a KickEntry
/// dependency on `(qid, ts)`, instead of on its fence on the host (stock
/// `sync_input::source_eligibility`, g17/sync_input.rs:628-662).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct FwSource {
    /// The firmware QID whose completion of kick `ts` the fence signals after: a compute QID,
    /// or a render pair's fragment QID (`render`).
    pub(crate) qid: u32,
    pub(crate) ts: u64,
    pub(crate) render: bool,
    pub(crate) vm: u32,
    /// `Firmware::reset_generation` when the kick was committed: a recovery since may have
    /// killed it.
    pub(crate) gen: u64,
    /// The producer slot had pending host-written retirement timestamps when this kick was
    /// exported: safe for firmware adoption only when the consumer does not access queries.
    pub(crate) has_host_ts: bool,
}

impl FwSource {
    /// The KickEntry dependency word, as `cmd::encode_sksm_kick_entry` writes it: the QID
    /// (below `chip::MAX_QIDS`) in bits 40..48.
    pub(crate) const fn dep_word(&self) -> u64 {
        (self.ts & ((1 << 40) - 1)) | (((self.qid & 0xff) as u64) << 40)
    }
}

/// The `AuroraFenceData` of `raw`, or `None` for another driver's fence.
///
/// # Safety
///
/// `raw` is a live fence the caller holds a reference to.
unsafe fn aurora_data<'a>(raw: *mut bindings::dma_fence) -> Option<&'a AuroraFenceData> {
    let ops = AURORA_FENCE_OPS.load(Ordering::Relaxed);
    // SAFETY: `raw` is live (caller); `ops` is set once a fence is initialized.
    if ops.is_null() || unsafe { (*raw).ops } != ops.cast_const() {
        return None;
    }
    // SAFETY: a fence with these ops is the first field of a `#[repr(C)] FenceObject` that
    // `FenceContexts::new_fence::<AuroraFenceData>` allocated, alive while `raw` is.
    Some(unsafe { &**raw.cast::<FenceObject<AuroraFenceData>>() })
}

/// Let another queue of the VM wait for `fence`'s command in firmware: `src` is its committed
/// kick. Called once, before the fence reaches any syncobj.
pub(crate) fn export_source(fence: &Fence, src: FwSource) {
    // SAFETY: `fence` holds a reference.
    if let Some(d) = unsafe { aurora_data(fence.raw()) } {
        d.source[1].store(u64::from(src.vm), Ordering::Relaxed);
        d.source[2].store(src.gen, Ordering::Relaxed);
        let render = if src.render { SOURCE_RENDER } else { 0 };
        let host_ts = if src.has_host_ts { SOURCE_HOST_TS } else { 0 };
        d.source[0].store(
            src.dep_word() | render | host_ts | SOURCE_VALID,
            Ordering::Release,
        );
    }
}

/// The firmware kick `raw` signals after, when it is an exported `AuroraFenceData` fence.
///
/// # Safety
///
/// `raw` is a live fence the caller holds a reference to.
pub(crate) unsafe fn fw_source(raw: *mut bindings::dma_fence) -> Option<FwSource> {
    // SAFETY: as the caller guarantees.
    let d = unsafe { aurora_data(raw) }?;
    let word = d.source[0].load(Ordering::Acquire);
    if word & SOURCE_VALID == 0 {
        return None;
    }
    Some(FwSource {
        qid: ((word >> 40) & 0xff) as u32,
        ts: word & ((1 << 40) - 1),
        render: word & SOURCE_RENDER != 0,
        vm: d.source[1].load(Ordering::Relaxed) as u32,
        gen: d.source[2].load(Ordering::Relaxed),
        has_host_ts: word & SOURCE_HOST_TS != 0,
    })
}

impl AuroraFenceData {
    const fn new(is_compute: bool) -> Self {
        Self {
            is_compute,
            source: [const { AtomicU64::new(0) }; 3],
        }
    }
}

#[vtable]
impl FenceOps for AuroraFenceData {
    fn get_driver_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        c"aurora-agx"
    }

    fn get_timeline_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        if self.is_compute {
            c"aurora-compute"
        } else {
            c"aurora-render"
        }
    }
}

struct StampEntry {
    stamp_value: u64,
    fence: Option<Fence>,
    /// Firmware reported this command failed and stores no stamp for it (`fail_entry`).
    failed: Option<Error>,
    timestamps: Option<KBox<TsDropNode>>,
    is_compute: bool,
    fw_times: FwTimes,
    /// The firmware kick timestamp of an SKSM command (`set_kick`), which a compute command's
    /// completion record names and a later kick's firmware dependency waits for; 0 until set.
    kick: u64,
    /// Its place in the device's publication order (`PUBLICATIONS`), from 1.
    published: u64,
    /// Monotonic timestamp (`now_ns`) when the entry was committed to the slot.
    published_ns: u64,
    /// G17P: pending, unstarted, at a firmware restart (`mark_g17p_restart`). Firmware runs it
    /// as usual afterwards, or retires it without running it: once retired it is held, with
    /// what comes after it, until its queue decides (`restart_set`) whether its set runs again
    /// (`take_set`), fails (`abort_all`) or retires as before (`release_kept`): then, retired
    /// without its pass record, it did not run and ends with ENODATA, never success (stock's
    /// `classify_unexecuted`, g17/replay.rs:41-46).
    unstarted_at_restart: bool,
    /// SKSM: the queues the command was published on in the QoS table (`set_qos`), the first
    /// `qos_owners` of them; they complete when the entry leaves the ring.
    qos: [QosOwner; 2],
    qos_owners: u8,
    /// Its queue's decision lets it retire as before (`release_kept`).
    released: bool,
    /// How many times a restart dropped it unexecuted and it was published again (`take_set`).
    replays: u8,
    /// G17P compute: its `[start, end]` timestamp words, which firmware writes as it runs it
    /// (`set_ticks`); null until set.
    ticks: *const u64,
    /// The SKSM watchdog's account of it while it is the oldest pending command
    /// (`set_head_watch`). It goes with the command when a restart takes it to publish it again
    /// (`take_set`), as stock keeps a job's renewals across its replay (`Job::timeout_data`,
    /// g17/job.rs:605-616).
    watch: Option<WatchAccount>,
    /// Published again with the account it had (`prepare_replay`), which the watchdog takes up
    /// once (`take_head_carry`).
    watch_carried: bool,
    /// G17P: a command of the queue's other engine waits for it in firmware
    /// (`note_firmware_consumer`): dropped by a restart, it is never published again, since that
    /// wait ended when firmware retired it (stock `has_firmware_consumer`,
    /// g17/completion.rs:808-815).
    firmware_consumer: bool,
    /// G17P: firmware-waited producer fences (`set_producer`): local render or foreign compute
    /// producer plus an optional same-QID producer fence. If any fails, this command fails at
    /// retirement too, though firmware ran it (stock `check_firmware_producers`, g17/job.rs:292-302).
    producers: [Option<Fence>; 2],
    /// Classic: a render that runs InitBM, counted in flight until it leaves the ring
    /// (`note_initbm`).
    initbm: bool,
    /// The command traces rays or builds acceleration structures: the watchdog gives it the
    /// execution renewals (`set_ray`, stock `Validated::long_job`).
    long: bool,
    /// G17P compute: the command runs with ray-traversal scratch (`set_ray`), and so is never
    /// killed while it runs (stock `active_traversal`, g17/queue/compute/exit.rs:100-115).
    traversal: bool,
}

/// What the SKSM watchdog has granted a command (`fw::HeadWatch`): when it first reached the head
/// of its queue, from which its allowance counts, and the renewals it had.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct WatchAccount {
    pub(crate) origin: u64,
    pub(crate) shared: u8,
    pub(crate) deferrals: u8,
    pub(crate) excused: u32,
    /// The execution renewals a long job had (stock `execution_renewals`).
    pub(crate) execution: u8,
}

impl StampEntry {
    const fn empty() -> Self {
        Self {
            stamp_value: 0,
            fence: None,
            failed: None,
            timestamps: None,
            is_compute: false,
            fw_times: FwTimes::None,
            kick: 0,
            published: 0,
            published_ns: 0,
            unstarted_at_restart: false,
            qos: [QosOwner::NONE; 2],
            qos_owners: 0,
            released: false,
            replays: 0,
            ticks: core::ptr::null(),
            watch: None,
            watch_carried: false,
            firmware_consumer: false,
            producers: [None, None],
            initbm: false,
            long: false,
            traversal: false,
        }
    }
}

/// The oldest fresh render of a G17P pair at a firmware restart (`StampSlot::g17p_front`),
/// stock's `Front` (g17/queue/render.rs:4961-4971).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum G17pFront {
    /// Its tiler start or fragment end is written.
    Started,
    /// Neither is written. On G17P both are written once its vertex stage completes, so a
    /// render whose vertex stage hangs reads so too.
    Unstarted,
    /// Every pending render finished both.
    Finished,
}

/// A G17P render's pass record `[tiler start, fragment end]`, 0 while unwritten (stock
/// `Memory::pass`, g17/queue/render/memory.rs:803-813), in write-combined memory.
fn g17p_pass(p: *const u64) -> [u64; 2] {
    core::sync::atomic::fence(Ordering::Acquire);
    // SAFETY: a G17P render's pass record is two u64s, mapped while the command can retire.
    unsafe {
        [
            u64::from_le(core::ptr::read_volatile(p)),
            u64::from_le(core::ptr::read_volatile(p.add(1))),
        ]
    }
}

/// One pending command in a G17P queue's decision on the work a firmware restart dropped
/// (stock `replay::Group`, g17/replay.rs:7-25). Stock's `blamed` is not kept: a restart's
/// collateral blame is no guilt, so its work stays replayable.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct ReplayGroup {
    /// Not failed: no restart found it guilty or interrupted it, nothing failed it since.
    pub(crate) innocent: bool,
    /// Retired by firmware without running, and none of it ran: it may run again.
    pub(crate) abandoned: bool,
    /// Already published again as often as it may be.
    pub(crate) exhausted: bool,
    /// Retired by firmware after running to its end.
    pub(crate) ran: bool,
    /// Retired by firmware without running to its end, but not to run again: it may have run
    /// partly, or it was not pending at the restart.
    pub(crate) lost: bool,
}

/// What a G17P queue does with the work a firmware restart dropped (stock `replay::Decision`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ReplayDecision {
    Replay,
    /// Something may still run: look again once it retired.
    Wait,
    /// Never publish this set again: it retires as before (`StampSlot::release_kept`).
    Refuse,
    /// Firmware retired it all, but what it dropped cannot run again in order: it all fails.
    Fail,
}

/// Stock's `replay::decide` (g17/replay.rs:39-87), its groups read in publication order and the
/// first that decides stopping the walk. After a restart the firmware retires the groups it had
/// started without running them, while those it had not run as usual. A set is published again
/// only whole, so that nothing of it runs after a later command: a command that ran after a
/// dropped one, or a dropped one that started or was not pending at the restart, fails the set;
/// one that ran before every dropped one is left to retire. An exhausted front is replayed (its
/// republication fails it, and the rest with it); an exhausted successor refuses the set.
pub(crate) fn decide_replay(groups: impl Iterator<Item = ReplayGroup>) -> ReplayDecision {
    let mut front_exhausted = None;
    let mut successor_exhausted = false;
    let mut dropped = false;
    let mut unordered = false;
    for group in groups {
        if !group.innocent {
            return ReplayDecision::Refuse;
        }
        if group.ran {
            if !dropped {
                return ReplayDecision::Wait;
            }
            unordered = true;
            continue;
        }
        if group.lost {
            dropped = true;
            unordered = true;
            continue;
        }
        if !group.abandoned {
            return ReplayDecision::Wait;
        }
        dropped = true;
        match front_exhausted {
            None => front_exhausted = Some(group.exhausted),
            Some(_) => successor_exhausted |= group.exhausted,
        }
    }
    if unordered {
        return ReplayDecision::Fail;
    }
    match front_exhausted {
        Some(true) => ReplayDecision::Replay,
        Some(false) if !successor_exhausted => ReplayDecision::Replay,
        _ => ReplayDecision::Refuse,
    }
}

/// The record a pending G17P command is judged by after a restart (`restart_group`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum RestartRecord {
    /// A render's pass `[tiler start, fragment end]` (`g17p_pass`).
    Render([u64; 2]),
    /// A compute command's timestamp words `[start, end]` (`StampEntry::ticks`).
    Compute([u64; 2]),
    /// Neither, or not readable: it is never published again.
    None,
}

/// How often a command firmware dropped unexecuted is published again (stock `MAX_REPLAYS`,
/// g17/completion.rs:452-453): a set whose oldest command reached it fails with ENODATA.
pub(crate) const MAX_REPLAYS: u8 = 3;

/// Ticks a G17P compute record of a command a restart cancelled spans at most: stock reads one
/// that ends no later as unexecuted, but publishes again only one whose words are equal (`CANCELLED_TICKS` and `unexecuted`,
/// g17/queue/compute/retirement.rs:150-162).
const CANCELLED_TICKS: u64 = 1;

/// A pending G17P command as `decide_replay` takes it, after a restart: its `record`, whether
/// its stamp covers it (firmware retired it), whether the restart kept it to run after it
/// (`StampEntry::unstarted_at_restart`), whether it failed, and how often it was published
/// again (`MAX_REPLAYS`). A render ran when both its tiler
/// start and fragment end are written (stock `Snapshot::executed`, g17/queue/render/
/// retirement.rs:122-124); a compute command did not when its words start and end together
/// (stock `retirement::unexecuted`). Only one the restart kept, with nothing of it written since,
/// may run again: a render whose pass reads `[0, 0]` (stock `untouched`), a compute command whose
/// words read unexecuted.
pub(crate) fn restart_group(
    record: RestartRecord,
    covered: bool,
    kept: bool,
    failed: bool,
    replays: u8,
) -> ReplayGroup {
    let mut group = ReplayGroup {
        innocent: !failed,
        exhausted: replays >= MAX_REPLAYS,
        ..ReplayGroup::default()
    };
    if failed || !covered {
        return group;
    }
    let (ran, untouched) = match record {
        RestartRecord::Render([start, end]) => (start != 0 && end != 0, start == 0 && end == 0),
        /* A record a tick long is the restart's cancellation record of a command firmware was
         * running: it never ran to its end, but it may have started, so it is dropped and never
         * published again. Only words equal to each other prove the command never started;
         * stock publishes a compute command again only then (`replay_witness_words`,
         * g17/queue/compute.rs:1622-1633, g17/completion.rs:777-781), and fails the rest of what
         * a recovery dropped with ENODATA, its VM spared (`unexecuted`, `classify_unexecuted`,
         * g17/queue/compute/retirement.rs:150-162, g17/queue/compute.rs:1529-1559). */
        RestartRecord::Compute([start, end]) => {
            let unexecuted =
                start == end || (start != 0 && end >= start && end - start <= CANCELLED_TICKS);
            (!unexecuted && start != 0 && end > start, start == end)
        }
        RestartRecord::None => (false, false),
    };
    if ran {
        group.ran = true;
    } else if kept && untouched {
        group.abandoned = true;
    } else {
        group.lost = true;
    }
    group
}

/// `group` of a command another engine's command waits for in firmware (`consumer`): dropped,
/// it is lost, never published again, since the consumer's wait ended when firmware retired it
/// and the consumer may have read what it never wrote (stock `replay_abandoned`, `lost = ... ||
/// has_firmware_consumer()`, g17/queue/render.rs:3086-3096; compute's replay candidate,
/// g17/queue/compute.rs:1726-1736).
pub(crate) fn consumed(mut group: ReplayGroup, consumer: bool) -> ReplayGroup {
    if consumer && group.abandoned {
        group.abandoned = false;
        group.lost = true;
    }
    group
}

/// One pending command of a G17P slot in its queue's decision after a restart (`restart_set`).
#[derive(Clone, Copy, Debug)]
pub(crate) struct SetMember {
    /// Its place in the device's publication order: its queue's slots merge by it.
    pub(crate) published: u64,
    pub(crate) stamp: u64,
    pub(crate) group: ReplayGroup,
    /// A compute command a restart kept that firmware has not retired (`fail_kept_compute`).
    pub(crate) kept_compute: bool,
    /// Its queue let it retire as before (`release_kept`); it is about to.
    pub(crate) released: bool,
    /// A G17P compute command's `[start, end]` words when the set was taken, for the log.
    pub(crate) words: Option<[u64; 2]>,
}

/// A command a restart dropped, taken from its slot to be published again (`take_set`).
pub(crate) struct Parked {
    pub(crate) stamp: u64,
    pub(crate) fence: Fence,
    pub(crate) timestamps: Option<KBox<TsDropNode>>,
    /// Its republications so far.
    pub(crate) replays: u8,
    /// The watchdog's account of it, if it was the oldest pending command (`set_head_watch`).
    pub(crate) watch: Option<WatchAccount>,
}

/// `[start, end]` of a G17P compute command's timestamp words, 0 while unwritten.
fn g17p_ticks(p: *const u64) -> [u64; 2] {
    g17p_pass(p)
}

/// A stamp slot entry's fence allocated before the kick gate (`StampSlot::prepare`).
pub(crate) struct StampPrep {
    fence: Option<Fence>,
    is_compute: bool,
    /// A command published again after a restart dropped it (`prepare_replay`): its
    /// republications, this one included; 0 for a new command.
    replays: u8,
    /// And the watchdog's account it had (`Parked::watch`).
    watch: Option<WatchAccount>,
    /// The command's barriers on earlier work of its queue, for `aurora_publish`
    /// (`ring::barrier_bits`).
    pub(crate) barriers: u8,
}

struct StampSlotInner {
    next_stamp: u64,
    retired_stamp: u64,
    head: usize,
    tail: usize,
    ring: [StampEntry; STAMP_RING_SIZE],
    retired_ts: TsDropList,
    vm_status_ptr: *mut uapi::drm_aurora_vm_status_page,
    /// The owning file's busy time, charged from firmware ticks (`set_usage`).
    usage: Option<Arc<EngineTime>>,
    /// The newest entry that ended failed and that no later entry has retired after yet.
    failed_unsettled: u64,
    /// Per engine, the latest stage end charged to `usage` (`EngineTime::charge`).
    covered: [u64; 3],
    /// The newest entry whose timestamps the host writes when it retires.
    host_ts_through: u64,
    /// Kicks of SKSM compute commands that retired before their completion record was handed
    /// over (`note_compute_record`), newest last: a record that arrives after its stamp still
    /// charges the file's busy time.
    late_kicks: [u64; LATE_KICKS],
    late_next: usize,
    /// SKSM: the QoS table this slot's commands were published in (`set_qos`).
    qos: Option<Arc<SksmQos>>,
    /// The backlog worker of the queue this slot belongs to (`shim::Backlog::as_raw`), kicked
    /// when work a restart kept needs its queue's decision (`restart_set`); null for none.
    worker: *mut core::ffi::c_void,
    /// When the last restart kept work of this slot to run after it (`now_ns`); 0 for none.
    kept_at: u64,
    /// Its queue waits for work of this slot to retire before it decides on what a restart
    /// kept (`watch_restart`): each retirement tells `worker`.
    watch: bool,
    /// The QoS owners of commands the watchdog failed while firmware still held them
    /// (`time_out_all`), `held_qos_len` of them: they complete once firmware retires them, or
    /// when the slot goes (`complete_held_qos`).
    held_qos: [HeldQos; STAMP_RING_SIZE],
    held_qos_len: usize,
    /// Classic: the device's count of InitBM renders in flight (`note_initbm`), once this slot
    /// had one.
    initbm_live: Option<Arc<AtomicU32>>,
    /// The newest command with ray-traversal scratch the watchdog failed while firmware still
    /// ran it (`time_out_all`), 0 for none: it still runs until firmware retires it, or a GPU
    /// restart discards it (`end_held_traversal`), as stock keeps such a command among its
    /// queue's active ones after its watchdog failed it (`active_traversal`,
    /// g17/queue/compute/exit.rs:100-115).
    held_traversal: u64,
}

/// A failed command's QoS owners (`StampSlotInner::held_qos`): the stamp it retires at, and
/// `n` owners.
#[derive(Copy, Clone)]
struct HeldQos {
    stamp: u64,
    qos: [QosOwner; 2],
    n: u8,
}

impl HeldQos {
    const NONE: Self = Self {
        stamp: 0,
        qos: [QosOwner::NONE; 2],
        n: 0,
    };
}

impl Drop for StampSlotInner {
    /// Commands still pending when the slot goes end with it: their QoS owners complete, and so
    /// do those the watchdog kept (`held_qos`); InitBM renders among them no longer count in
    /// flight.
    fn drop(&mut self) {
        while self.tail != self.head {
            self.leaves(self.tail & STAMP_RING_MASK);
            self.tail = self.tail.wrapping_add(1);
        }
        self.complete_held_qos(None);
    }
}

impl StampSlotInner {
    /// Complete the QoS owners of the entry at `idx`, which leaves the ring.
    /// Entry `idx` leaves the ring, retired, failed, aborted, taken or rolled back: its QoS owners
    /// complete, and a render that runs InitBM no longer counts in flight (`note_initbm`).
    fn leaves(&mut self, idx: usize) {
        let n = core::mem::take(&mut self.ring[idx].qos_owners);
        if n != 0 {
            if let Some(qos) = self.qos.as_ref() {
                qos.complete(&self.ring[idx].qos[..usize::from(n)]);
            }
        }
        if core::mem::take(&mut self.ring[idx].initbm) {
            if let Some(live) = self.initbm_live.as_ref() {
                live.fetch_sub(1, Ordering::AcqRel);
            }
        }
    }

    /// Keep the QoS owners of the entry at `idx`, which leaves the ring failed while firmware
    /// still holds its command, until firmware retires it (`complete_held_qos`). With every
    /// place taken they complete now.
    fn hold_qos(&mut self, idx: usize) {
        let n = core::mem::take(&mut self.ring[idx].qos_owners);
        if n == 0 {
            return;
        }
        let held = HeldQos {
            stamp: self.ring[idx].stamp_value,
            qos: self.ring[idx].qos,
            n,
        };
        if let Some(h) = self.held_qos.get_mut(self.held_qos_len) {
            *h = held;
            self.held_qos_len += 1;
        } else if let Some(qos) = self.qos.as_ref() {
            qos.complete(&held.qos[..usize::from(n)]);
        }
    }

    /// Complete the held QoS owners (`hold_qos`) of the commands firmware retired, those up to
    /// stamp `upto`, or all of them with `None`.
    fn complete_held_qos(&mut self, upto: Option<u64>) {
        let mut i = 0;
        while i < self.held_qos_len {
            let Some(h) = self.held_qos.get(i).copied() else {
                break;
            };
            if upto.is_some_and(|s| h.stamp > s) {
                i += 1;
                continue;
            }
            if let Some(qos) = self.qos.as_ref() {
                qos.complete(&h.qos[..usize::from(h.n)]);
            }
            self.held_qos_len -= 1;
            let last = self.held_qos.get(self.held_qos_len).copied();
            if let (Some(slot), Some(last)) = (self.held_qos.get_mut(i), last) {
                *slot = last;
            }
        }
    }
}

/// SKSM compute commands remembered after retiring without their completion record.
const LATE_KICKS: usize = 16;

/// How long an event's noted completion keeps the stamps read again (`needs_rescan`): stock's
/// `RENDER_EVENT_MASK_GRACE_NS`, ten 50 us rescans (g17/runtime/render/observe.rs:10-13).
const EVENT_NOTED_GRACE_NS: u64 = 500_000;

/// The low byte belongs to the wire format. Never round a partial stamp down.
const fn stamp_covers(raw: u32, published: u64) -> bool {
    let delta = raw.wrapping_sub((published as u32) << 8);
    delta & 0xff == 0 && delta < 0x8000_0000
}

/// Observe the complete wire word before using any data the kick produced.
#[inline]
pub(crate) fn m5_stamp_covers(raw: u32, published: u64) -> bool {
    if !stamp_covers(raw, published) {
        return false;
    }
    core::sync::atomic::fence(Ordering::Acquire);
    true
}

/// Keep the last retired prefix when the CDM stamp is stale or partial.
#[inline]
pub(crate) fn m5_compute_stamp(raw: u32, retired: u64) -> u64 {
    if m5_stamp_covers(raw, retired.wrapping_add(1)) {
        u64::from(raw >> 8)
    } else {
        retired & 0x00ff_ffff
    }
}

/// Newest contiguous prefix covered by both M5 stages, in 24-bit stamp units.
/// An event can precede either store. Keep the previous frontier until both
/// words are valid and cover at least the first outstanding command.
pub(crate) fn m5_render_stamp(ta: u32, fs: u32, retired: u64) -> u64 {
    let next = retired.wrapping_add(1);
    if !stamp_covers(ta, next) || !stamp_covers(fs, next) {
        return retired & 0x00ff_ffff;
    }
    let common = if stamp_newer(ta, fs) { fs } else { ta };
    // Order the pass timestamps and fence publication after both stamp loads.
    core::sync::atomic::fence(Ordering::Acquire);
    u64::from(common >> 8)
}

/// Raw completion stamp `a` is newer than `b` (stock `retirement::stamp_newer`,
/// g17/queue/compute/retirement.rs:56-59).
pub(crate) const fn stamp_newer(a: u32, b: u32) -> bool {
    let delta = a.wrapping_sub(b);
    delta != 0 && delta < 0x8000_0000
}

// SAFETY: `vm_status_ptr` points to a pinned shmem vmap detached under `SpinLockIrq` before drop;
// `FwTimes` records and `ticks` words stay mapped while their entries can retire; `worker` is
// cleared under `SpinLockIrq` before its backlog is stopped.
unsafe impl Send for StampSlotInner {}

/// Per-QID O(1) retirement state.
///
/// Locked strictly by a leaf `SpinLockIrq` — NEVER acquires VM, GEM, or
/// control-plane locks, so raw hard-IRQ retirement runs in <1 us with zero
/// contention against unrelated queues.
#[pin_data]
pub(crate) struct StampSlot {
    qid: u32,
    fence_ctx: FenceContexts,
    #[pin]
    inner: SpinLockIrq<StampSlotInner>,
    /// Every entry up to this stamp ended without firmware counting its completion: aborted
    /// (a recovery cancelled it), or failed with a later entry since retired after it. Their
    /// WorkNodes go back without waiting for a count that never comes (`Vm`'s leases).
    settled_unfinished: AtomicU64,
    /// `StampSlotInner::retired_stamp`, readable without the IRQ-off lock (`retired_lockless`).
    retired_mirror: AtomicU64,
    /// When the slot's oldest pending command last made progress (`now_ns`): the first command
    /// pushed to an idle slot starts about then, the next one when a command ahead of it
    /// retires (stock renews its deadlines then, g16/engine.rs:3757-3765, g16/poll.rs:
    /// 1894-1901). Zero while nothing is pending. The progress watchdog reads it.
    progress_ns: AtomicU64,
    /// The latest publication ordinal among the commands this slot retired, and when it last
    /// retired one (`now_ns`): what the SKSM watchdog asks of the device's other work.
    newest_retired: AtomicU64,
    retired_at_ns: AtomicU64,
    /// SKSM: the watchdog allowance of the queue this slot belongs to, ms (`set_allowance`).
    allowance_ms: AtomicU32,
    /// SKSM compute: the stamp of the newest command the firmware reported failed
    /// (`note_compute_fault`), with bit 32 set; 0 for none.
    compute_fault: AtomicU64,
    /// G17P render pair: a firmware restart blamed its work as collateral while
    /// `newest_executed` read `mark - 1` (`note_collateral`); 0 for none.
    collateral: AtomicU64,
    /// G17P render pair: the last firmware restart it had a running render at, by the number of
    /// recoveries before it, and `newest_executed + 1` then (`note_running`); 0 for none.
    running_restart: AtomicU64,
    running_mark: AtomicU64,
    /// The latest publication ordinal among the commands this slot retired after running them:
    /// failed, cancelled and unexecuted ones do not count (stock clears a pair's collateral mark
    /// only on an executed retirement, g17/queue/render.rs:2976-2998).
    newest_executed: AtomicU64,
    /// The run of heavy commands among those retired with their execution times (`heavy_run` for
    /// compute, `render_heavy_run` for renders), read without the lock as stock reads its
    /// channels' and pairs' (`sustained`).
    heavy_run: AtomicU8,
    /// EWMA of recent retired compute execution duration in microseconds (50% step,
    /// stock `QueueState::compute_ewma_us`, linux#5575 / linux#5589).
    compute_ewma_us: AtomicU32,
    /// Start of the bounded stamp watch, cleared when the slot drains.
    noted_ns: AtomicU64,
}

/// Update a queue's compute execution duration EWMA (microseconds) using stock's symmetric 50%
/// step clamped to `1..=100_000` us (`QueueState::note_compute_us`, g16/queue.rs).
pub(crate) const fn note_compute_ewma_us(prev: u32, us: u32) -> u32 {
    let clamped = if us < 1 {
        1
    } else if us > 100_000 {
        100_000
    } else {
        us
    };
    if prev == 0 {
        clamped
    } else {
        prev.saturating_add(clamped) / 2
    }
}

/// A compute kick's execution time from which it is worth a sibling channel, in command ticks:
/// stock's `SIBLING_EXECUTION_NS`, 100 us, where the 5 us of firmware arbitration between QIDs
/// falls to 5 % of the kick (g17/pairs.rs:93-107).
const SIBLING_EXECUTION_TICKS: u64 = 100_000 * COMMAND_TIMESTAMP_HZ / 1_000_000_000;
/// Consecutive heavy kicks after which a channel runs sustained heavy work (stock
/// `SIBLING_SUSTAINED_KICKS`, g17/pairs.rs:110-113).
const SIBLING_SUSTAINED_KICKS: u8 = 2;

/// Fold a retired compute kick's execution `[start, end]` into `run`, as stock does (`heavy_run`,
/// g17/pairs.rs:137-150): a heavy kick adds one, up to twice `SIBLING_SUSTAINED_KICKS`, a short
/// one takes one away, and a backwards record resets it.
pub(crate) fn heavy_run(run: u8, start: u64, end: u64) -> u8 {
    if end < start {
        0
    } else if end - start >= SIBLING_EXECUTION_TICKS {
        run.saturating_add(1).min(SIBLING_SUSTAINED_KICKS * 2)
    } else {
        run.saturating_sub(1)
    }
}

/// A render's execution time from which a queue gains from its second render pair, in command
/// ticks: stock's `RENDER_SIBLING_EXECUTION_NS`, 20 us (g17/pairs.rs:158-169).
const RENDER_SIBLING_EXECUTION_TICKS: u64 = 20_000 * COMMAND_TIMESTAMP_HZ / 1_000_000_000;

/// Fold a retired render's execution `[start, end]` (its tiling start and fragment end) into
/// `run`, as stock does (`render_heavy_run`, g17/pairs.rs:171-178): a heavy render adds one, and
/// a short one or one without a start ends the run.
pub(crate) fn render_heavy_run(run: u8, start: u64, end: u64) -> u8 {
    if start == 0 || end.saturating_sub(start) < RENDER_SIBLING_EXECUTION_TICKS {
        0
    } else {
        run.saturating_add(1)
    }
}

// SAFETY: All interior state is synchronized by `SpinLockIrq`.
unsafe impl Sync for StampSlot {}
// SAFETY: Owned by a queue or device slot table.
unsafe impl Send for StampSlot {}

impl StampSlot {
    pub(crate) fn new(
        qid: u32,
        vm_status_ptr: *mut uapi::drm_aurora_vm_status_page,
    ) -> impl PinInit<Self, Error> {
        Self::new_with_base(qid, 0, vm_status_ptr)
    }

    pub(crate) fn new_with_base(
        qid: u32,
        base_stamp: u64,
        vm_status_ptr: *mut uapi::drm_aurora_vm_status_page,
    ) -> impl PinInit<Self, Error> {
        try_pin_init!(Self {
            qid,
            fence_ctx: FenceContexts::new(1, c"aurora-qid", kernel::static_lock_class!())?,
            inner <- new_spinlock_irq!(StampSlotInner {
                next_stamp: base_stamp,
                retired_stamp: base_stamp,
                head: 0,
                tail: 0,
                ring: [const { StampEntry::empty() }; STAMP_RING_SIZE],
                retired_ts: TsDropList::new(),
                vm_status_ptr,
                usage: None,
                failed_unsettled: 0,
                covered: [0; 3],
                host_ts_through: 0,
                late_kicks: [0; LATE_KICKS],
                late_next: 0,
                qos: None,
                worker: core::ptr::null_mut(),
                kept_at: 0,
                watch: false,
                held_qos: [HeldQos::NONE; STAMP_RING_SIZE],
                held_qos_len: 0,
                initbm_live: None,
                held_traversal: 0,
            }),
            settled_unfinished: AtomicU64::new(0),
            retired_mirror: AtomicU64::new(base_stamp),
            progress_ns: AtomicU64::new(0),
            newest_retired: AtomicU64::new(0),
            retired_at_ns: AtomicU64::new(0),
            allowance_ms: AtomicU32::new(0),
            compute_fault: AtomicU64::new(0),
            collateral: AtomicU64::new(0),
            running_restart: AtomicU64::new(0),
            running_mark: AtomicU64::new(0),
            newest_executed: AtomicU64::new(0),
            heavy_run: AtomicU8::new(0),
            compute_ewma_us: AtomicU32::new(0),
            noted_ns: AtomicU64::new(0),
        })
    }

    /// Recent retired compute execution duration EWMA in microseconds (0 before any completion).
    pub(crate) fn compute_ewma_us(&self) -> u32 {
        self.compute_ewma_us.load(Ordering::Relaxed)
    }

    /// Monotonic timestamp (`now_ns`) when this slot last retired a command (0 before any).
    pub(crate) fn retired_at_ns(&self) -> u64 {
        self.retired_at_ns.load(Ordering::Relaxed)
    }

    /// Watch for a stamp that can arrive on either side of its notification.
    /// Only the hardware stamp can advance retirement.
    pub(crate) fn request_rescan(&self, now: u64) {
        self.noted_ns.store(now.max(1), Ordering::Relaxed);
    }

    /// Recheck a finished command or a pending slot within the same ten
    /// rescan ticks of its notification or latency-sensitive publication.
    pub(crate) fn needs_rescan(&self, hw_stamp: u64, now: u64) -> bool {
        let noted = self.noted_ns.load(Ordering::Relaxed);
        // A watched slot needs no speculative read of the firmware timestamps.
        if noted != 0 && now.saturating_sub(noted) < EVENT_NOTED_GRACE_NS {
            return self.in_flight() != 0;
        }
        self.front_finished(hw_stamp)
    }

    /// A fence of this slot's context that has already ended with `err`.
    pub(crate) fn ended_fence(&self, err: Error) -> Result<Fence> {
        let fobj = self.fence_ctx.new_fence(0, AuroraFenceData::new(true))?;
        let fence = Fence::from_fence(&fobj);
        fence.set_error(err);
        fence.signal();
        Ok(fence)
    }

    #[inline]
    pub(crate) fn current_stamp(&self) -> u64 {
        self.inner.lock().next_stamp
    }

    /// The newest stamp retired, without taking the slot's IRQ-off lock: a value
    /// `StampSlotInner::retired_stamp` had, never ahead of it.
    #[inline]
    pub(crate) fn retired_lockless(&self) -> u64 {
        self.retired_mirror.load(Ordering::Acquire)
    }

    /// Whether the entry with `stamp` ended without firmware counting its completion (see
    /// `settled_unfinished`), so its WorkNode can go back.
    #[inline]
    pub(crate) fn settled_unfinished(&self, stamp: u64) -> bool {
        self.settled_unfinished.load(Ordering::Acquire) >= stamp
    }

    /// Charge the firmware ticks of this slot's retired commands to `usage`.
    pub(crate) fn set_usage(&self, usage: Arc<EngineTime>) {
        self.inner.lock().usage = Some(usage);
    }

    /// Synchronize with hard-IRQ handlers and detach the pinned VM status page before drop.
    pub(crate) fn detach_pages(&self) {
        self.inner.lock().vm_status_ptr = core::ptr::null_mut();
    }

    #[inline]
    pub(crate) fn set_base(&self, base_stamp: u64) {
        let mut g = self.inner.lock();
        if g.head == g.tail && base_stamp > g.next_stamp {
            g.next_stamp = base_stamp;
            g.retired_stamp = base_stamp;
            self.retired_mirror.store(base_stamp, Ordering::Release);
        }
    }

    /// Record a GPU fault or device loss in the RO VM status page, in any context: its status,
    /// and the errno of the VM's first failure (DRM_AURORA_FEAT_VM_STATUS_ERROR), which stays,
    /// as stock keeps a VM's first error (g17/status.rs:155-165). Both are stored before the
    /// caller ends any fence of the failed job.
    pub(crate) fn note_fault_hardirq(&self, vm_status: u32) {
        let errno = if vm_status == uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST {
            ENODEV.to_errno()
        } else {
            EIO.to_errno()
        };
        self.note_fault_errno_hardirq(vm_status, errno);
    }

    /// As `note_fault_hardirq`, with the failure's own `errno`: stock records the error a VM
    /// failed with (`fail_vm`, g17/runtime/backend.rs:701-702), ETIMEDOUT for a timeout.
    pub(crate) fn note_fault_errno_hardirq(&self, vm_status: u32, errno: i32) {
        let g = self.inner.lock();
        let ptr = g.vm_status_ptr;
        if !ptr.is_null() {
            // SAFETY: `vm_status_ptr` is valid while attached under `SpinLockIrq`, held here; its
            // `error` is an aligned 32-bit word that other slots of the VM also update atomically.
            unsafe {
                let _ = core::sync::atomic::AtomicI32::from_ptr(&raw mut (*ptr).error)
                    .compare_exchange(0, errno, Ordering::Release, Ordering::Relaxed);
                core::ptr::write_volatile(&raw mut (*ptr).status, vm_status);
            }
        }
        drop(g);
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn push(&self, is_compute: bool) -> Result<(Fence, u64)> {
        let mut prep = self.prepare(is_compute)?;
        self.push_full(&mut prep, None, FwTimes::None)
    }

    /// What `push_full` needs that allocates, taken before the kick gate (stock allocates
    /// before its commit, g17/mod.rs:955-975): the entry's fence.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn prepare(&self, is_compute: bool) -> Result<StampPrep> {
        self.prepare_with_flags(is_compute, GFP_KERNEL)
    }

    pub(crate) fn prepare_with_flags(
        &self,
        is_compute: bool,
        flags: kernel::alloc::Flags,
    ) -> Result<StampPrep> {
        let fobj =
            self.fence_ctx
                .new_fence_with_flags(0, AuroraFenceData::new(is_compute), flags)?;
        // SAFETY: `fobj` is a live, initialized fence.
        let ops = unsafe { (*fobj.raw()).ops };
        AURORA_FENCE_OPS.store(ops.cast_mut(), Ordering::Relaxed);
        Ok(StampPrep {
            fence: Some(Fence::from_fence(&fobj)),
            is_compute,
            replays: 0,
            watch: None,
            barriers: 0,
        })
    }

    /// What `push_full` takes to publish again, under its own `fence`, a command a restart
    /// dropped unexecuted (`take_set`), for the `replays`th time, with the watchdog's account it
    /// had (`watch`). Allocates nothing.
    pub(crate) fn prepare_replay(
        &self,
        fence: &Fence,
        is_compute: bool,
        replays: u8,
        watch: Option<WatchAccount>,
    ) -> StampPrep {
        StampPrep {
            fence: Some(fence.clone()),
            is_compute,
            replays,
            watch,
            barriers: 0,
        }
    }

    /// Queue a command with the fence `prep` holds; `fw_times` is where firmware writes its
    /// ticks, if it does. Neither allocates nor sleeps: timestamp vmaps a retired entry still
    /// held (the retired list was full when it retired) go to `prep`, released with it after
    /// the kick gate.
    pub(crate) fn push_full(
        &self,
        prep: &mut StampPrep,
        timestamps: Option<KBox<TsDropNode>>,
        fw_times: FwTimes,
    ) -> Result<(Fence, u64)> {
        let fence = prep.fence.take().ok_or(EINVAL)?;
        let is_compute = prep.is_compute;
        let mut g = self.inner.lock();
        if g.head.wrapping_sub(g.tail) >= STAMP_RING_SIZE {
            return Err(ENOSPC);
        }
        g.next_stamp = g.next_stamp.wrapping_add(1);
        let stamp = g.next_stamp;
        if timestamps.is_some() {
            g.host_ts_through = stamp;
        }
        if g.head == g.tail {
            self.progress_ns.store(now_ns(), Ordering::Relaxed);
        }
        let idx = g.head & STAMP_RING_MASK;
        let mut old = core::mem::replace(
            &mut g.ring[idx],
            StampEntry {
                stamp_value: stamp,
                fence: Some(fence.clone()),
                failed: None,
                timestamps,
                is_compute,
                fw_times,
                kick: 0,
                published: PUBLICATIONS.fetch_add(1, Ordering::Relaxed) + 1,
                published_ns: now_ns(),
                unstarted_at_restart: false,
                qos: [QosOwner::NONE; 2],
                qos_owners: 0,
                released: false,
                replays: prep.replays,
                ticks: core::ptr::null(),
                watch: prep.watch,
                watch_carried: prep.watch.is_some(),
                firmware_consumer: false,
                producers: [None, None],
                initbm: false,
                long: false,
                traversal: false,
            },
        );
        g.head = g.head.wrapping_add(1);
        if let Some(ts) = old.timestamps.take() {
            g.retired_ts.push(ts);
        }
        drop(g);
        shim::trace_publish(u8::from(is_compute), self.qid, stamp, &fence, prep.barriers);
        Ok((fence, stamp))
    }

    /// Undo the `push_full()` that returned `stamp` when its work never reached firmware, so the
    /// next submission reuses the stamp instead of this entry later retiring as a success. The
    /// entry's fence is signaled with `err`. Does nothing, and returns false, unless `stamp` is
    /// still the newest pending entry (for example after `abort_all()` took it).
    pub(crate) fn rollback(&self, stamp: u64, err: Error) -> bool {
        let (fence, replayed) = {
            let mut g = self.inner.lock();
            if g.head == g.tail || g.next_stamp != stamp {
                return false;
            }
            let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
            if g.ring[idx].stamp_value != stamp {
                return false;
            }
            let fence = g.ring[idx].fence.take();
            if let Some(ts) = g.ring[idx].timestamps.take() {
                g.retired_ts.push(ts);
            }
            g.leaves(idx);
            let replayed = g.ring[idx].replays != 0;
            g.head = g.head.wrapping_sub(1);
            g.next_stamp = g.next_stamp.wrapping_sub(1);
            if g.head == g.tail {
                self.progress_ns.store(0, Ordering::Relaxed);
            }
            (fence, replayed)
        };
        /* A command published again keeps its fence in its queue's replay (`prepare_replay`),
         * which ends it. */
        if let Some(f) = fence.filter(|_| !replayed) {
            f.set_error(err);
            f.signal();
        }
        true
    }

    /// Link a timestamp write node onto `retired_ts` for sleepable task-context release in
    /// `drain_retired_timestamps()` (O(1), unbounded, never allocates, never fails).
    pub(crate) fn defer_timestamps(&self, ts: KBox<TsDropNode>) {
        self.inner.lock().retired_ts.push(ts);
    }

    /// Release retired timestamp BO vmaps strictly in sleepable task context.
    pub(crate) fn drain_retired_timestamps(&self) {
        let drops = self.inner.lock().retired_ts.take_all();
        drop(drops);
    }

    /// The fence of the command with `stamp` while it is pending.
    pub(crate) fn pending_fence(&self, stamp: u64) -> Option<Fence> {
        let g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.stamp_value == stamp {
                return e.fence.clone();
            }
            i = i.wrapping_add(1);
        }
        None
    }

    /// Name the firmware kick of the newest command, `stamp`, before its kick is published, so
    /// that its completion record finds it (`note_compute_record`) and a later kick can wait for
    /// it after a GPU recovery (`surviving_kick`).
    pub(crate) fn set_kick(&self, stamp: u64, kick: u64) {
        let mut g = self.inner.lock();
        if g.head == g.tail {
            return;
        }
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.ring[idx].stamp_value == stamp {
            g.ring[idx].kick = kick;
        }
    }

    /// Mark the newest command, `stamp`, before its kick is published: it is a `long` job (it
    /// traces rays or builds acceleration structures, or comes in the same submission as one,
    /// stock `select_submission`, g17/timeout.rs:43-48), and it runs with ray-traversal scratch
    /// (`traversal`).
    pub(crate) fn set_ray(&self, stamp: u64, long: bool, traversal: bool) {
        let mut g = self.inner.lock();
        if g.head == g.tail {
            return;
        }
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.ring[idx].stamp_value == stamp {
            g.ring[idx].long = long;
            g.ring[idx].traversal = traversal;
        }
    }

    /// Whether the oldest pending command is a long job (`set_ray`).
    pub(crate) fn head_long(&self) -> bool {
        let g = self.inner.lock();
        g.head != g.tail && g.ring[g.tail & STAMP_RING_MASK].long
    }

    /// Whether a pending command runs with ray-traversal scratch and firmware has not reported
    /// it failed (stock `active_traversal`, g17/queue/compute/exit.rs:100-115: a traversal the
    /// firmware reported failed no longer runs).
    ///
    /// One the watchdog failed still runs while firmware holds it (`held_traversal`): its fence
    /// has ended, so it holds no other client out of the GPU (`admission`), but it is never
    /// killed. Killing one on the A18 Pro crashed the firmware 7 ms later (the J700 hang row).
    pub(crate) fn traversal_running(&self) -> bool {
        let g = self.inner.lock();
        if g.held_traversal != 0 {
            return true;
        }
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.traversal && e.failed.is_none() {
                return true;
            }
            i = i.wrapping_add(1);
        }
        false
    }

    /// The newest command, `stamp`, was published in `qos` on `owners` (at most two): they
    /// complete when it leaves the ring, retired, failed, aborted or rolled back. False, with
    /// nothing kept, when `stamp` is no longer the newest pending entry.
    pub(crate) fn set_qos(&self, stamp: u64, qos: &Arc<SksmQos>, owners: &[QosOwner]) -> bool {
        let mut g = self.inner.lock();
        if g.head == g.tail || owners.len() > 2 {
            return false;
        }
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.ring[idx].stamp_value != stamp {
            return false;
        }
        if g.qos.is_none() {
            g.qos = Some(qos.clone());
        }
        g.ring[idx].qos[..owners.len()].copy_from_slice(owners);
        g.ring[idx].qos_owners = owners.len() as u8;
        true
    }

    /// The firmware kick (`set_kick`) of the newest command a G17P restart kept to run after it
    /// (`unstarted_at_restart`) that is still pending and that nothing failed since: after a GPU
    /// recovery, the newest kick of this slot firmware still runs, which a later kick's firmware
    /// dependency names. Every other command pending at a recovery was failed by it
    /// (`mark_g17p_restart`, `abort_all`) or ran to its end; one that retired is gone. Stock
    /// waits for every retained command whose fence has not signalled, whatever recovery came
    /// between (`collect_dependencies` and `Frontier::include`,
    /// g17/queue/render/dependencies.rs:123-141, g17/dependency.rs:302-320); firmware completes
    /// a QID's kicks in order, so the newest one covers the rest.
    pub(crate) fn surviving_kick(&self) -> Option<u64> {
        let g = self.inner.lock();
        let mut i = g.head;
        while i != g.tail {
            i = i.wrapping_sub(1);
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.failed.is_none() && e.unstarted_at_restart && e.kick != 0 {
                return Some(e.kick);
            }
        }
        None
    }

    /// The backlog worker of this slot's queue (`shim::Backlog::as_raw`), or null once it goes:
    /// work a restart kept is held for its queue's decision only while there is one.
    pub(crate) fn set_replay_worker(&self, worker: *mut core::ffi::c_void) {
        self.inner.lock().worker = worker;
    }

    /// Tell the backlog worker of this slot's queue (G17P, `set_replay_worker`) that the queue's
    /// VM failed as its own: the worker closes the queue for its client, which still holds it
    /// (`Queue::close_for_open_client`). Nothing without a worker. Any context.
    pub(crate) fn kick_worker(&self) {
        let g = self.inner.lock();
        if !g.worker.is_null() {
            // SAFETY: a set `worker` is its queue's live backlog, cleared under this lock before
            // it is stopped.
            unsafe { shim::backlog_kick_raw(g.worker) };
        }
    }

    /// While `on`, tell the queue's worker of each retirement of this slot: its queue's decision
    /// on what a restart kept waits for work here (`restart_set`).
    pub(crate) fn watch_restart(&self, on: bool) {
        self.inner.lock().watch = on;
    }

    /// G17P compute: the `[start, end]` timestamp words firmware writes for the newest command,
    /// `stamp`, as it runs it, which a restart reads (`mark_g17p_restart`, `restart_set`).
    /// Classic: the newest command, `stamp`, is a render that runs InitBM. `live`, the device's
    /// count of such renders in flight, counts it until it leaves the ring, as stock's live flights
    /// carrying `InitBM` keep cross-engine barriers holding (g16/engine.rs:4364-4371).
    pub(crate) fn note_initbm(&self, stamp: u64, live: &Arc<AtomicU32>) {
        let mut g = self.inner.lock();
        if g.head == g.tail {
            return;
        }
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.ring[idx].stamp_value != stamp || g.ring[idx].initbm {
            return;
        }
        if g.initbm_live.is_none() {
            g.initbm_live = Some(live.clone());
        }
        g.ring[idx].initbm = true;
        live.fetch_add(1, Ordering::AcqRel);
    }

    pub(crate) fn set_ticks(&self, stamp: u64, ticks: *const u64) {
        let mut g = self.inner.lock();
        if g.head == g.tail {
            return;
        }
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.ring[idx].stamp_value == stamp {
            g.ring[idx].ticks = ticks;
        }
    }

    /// Give the newest command, `stamp`, published again after a restart (`prepare_replay`),
    /// the timestamp cells it had (`take_set`), before its kick is published. Returns them when
    /// it is not the newest command.
    pub(crate) fn attach_timestamps(
        &self,
        stamp: u64,
        timestamps: Option<KBox<TsDropNode>>,
    ) -> Option<KBox<TsDropNode>> {
        let timestamps = timestamps?;
        let mut g = self.inner.lock();
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.head == g.tail || g.ring[idx].stamp_value != stamp {
            return Some(timestamps);
        }
        g.ring[idx].timestamps = Some(timestamps);
        g.host_ts_through = stamp;
        None
    }

    /// When the last restart kept work of this slot to run after it (`now_ns`), while some of
    /// it is pending and its queue has not decided on it (`restart_set`).
    pub(crate) fn kept_since(&self) -> Option<u64> {
        let g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.unstarted_at_restart && !e.released && e.failed.is_none() {
                return Some(g.kept_at);
            }
            i = i.wrapping_add(1);
        }
        None
    }

    /// G17P: every pending command of the slot as its queue's decision on the work a restart
    /// kept takes it (`restart_group`), oldest first, into `out`, which has room for
    /// `STAMP_RING_SIZE` more. Firmware stores a command's records before its stamp, so a
    /// covered command's are final.
    pub(crate) fn restart_set(&self, out: &mut KVec<SetMember>) {
        let g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            i = i.wrapping_add(1);
            let covered = e.stamp_value <= g.retired_stamp;
            let record = match e.fw_times {
                FwTimes::G17pRender(p) => RestartRecord::Render(g17p_pass(p)),
                FwTimes::G17pCompute(_) if !e.ticks.is_null() => {
                    RestartRecord::Compute(g17p_ticks(e.ticks))
                }
                _ => RestartRecord::None,
            };
            let kept = e.unstarted_at_restart && !e.released;
            let words = match record {
                RestartRecord::Compute(w) => Some(w),
                _ => None,
            };
            let member = SetMember {
                published: e.published,
                stamp: e.stamp_value,
                words,
                group: consumed(
                    restart_group(record, covered, kept, e.failed.is_some(), e.replays),
                    e.firmware_consumer,
                ),
                kept_compute: kept
                    && !covered
                    && e.failed.is_none()
                    && matches!(e.fw_times, FwTimes::G17pCompute(_)),
                released: e.released,
            };
            if out.push_within_capacity(member).is_err() {
                break;
            }
        }
    }

    /// Let the commands a restart kept, published no later than `through` (the device's
    /// publication order), retire as before: their queue decided not to publish them again.
    /// Any context.
    pub(crate) fn release_kept(&self, through: u64) {
        {
            let mut g = self.inner.lock();
            let mut i = g.tail;
            while i != g.head {
                let e = &mut g.ring[i & STAMP_RING_MASK];
                i = i.wrapping_add(1);
                if e.unstarted_at_restart && e.published <= through {
                    e.released = true;
                }
            }
        }
        self.retire_to(None, shim::timer_counter(), &mut |_, _| {});
    }

    /// Take every pending command out of the slot to publish it again (`prepare_replay`), oldest
    /// first, into `out`, which has room for `STAMP_RING_SIZE` more: its queue decided that
    /// firmware retired them all without running them (`decide_replay`). Their WorkNodes go
    /// back, as for commands a recovery cancelled.
    pub(crate) fn take_set(&self, out: &mut KVec<Parked>) {
        let mut g = self.inner.lock();
        while g.tail != g.head {
            let idx = g.tail & STAMP_RING_MASK;
            let Some(fence) = g.ring[idx].fence.take() else {
                g.leaves(idx);
                g.tail = g.tail.wrapping_add(1);
                continue;
            };
            let e = &mut g.ring[idx];
            let parked = Parked {
                stamp: e.stamp_value,
                fence,
                timestamps: e.timestamps.take(),
                replays: e.replays,
                watch: e.watch,
            };
            e.unstarted_at_restart = false;
            e.released = false;
            /* It leaves the ring: its QoS owners complete, as at a retirement; its
             * republication takes its own (`set_qos`). */
            g.leaves(idx);
            self.settled_unfinished
                .fetch_max(parked.stamp, Ordering::AcqRel);
            if let Err(back) = out.push_within_capacity(parked) {
                /* No room: it stays, failed, to retire as before. */
                let back = back.0;
                let e = &mut g.ring[idx];
                e.fence = Some(back.fence);
                e.timestamps = back.timestamps;
                e.failed = Some(ENODATA);
                break;
            }
            g.tail = g.tail.wrapping_add(1);
        }
        g.kept_at = 0;
        if g.tail == g.head {
            self.progress_ns.store(0, Ordering::Relaxed);
        }
    }

    /// Give the pending SKSM compute command whose kick timestamp ends in the 40 bits `kick` the
    /// `[start, end]` of its completion record. A record of a command that already retired
    /// without it (its stamp came first) still charges the file's busy time. Runs in any
    /// context.
    pub(crate) fn note_compute_record(&self, kick: u64, start: u64, end: u64) {
        let mut g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &mut g.ring[i & STAMP_RING_MASK];
            if e.kick & 0xff_ffff_ffff == kick {
                match e.fw_times {
                    FwTimes::M5Compute(_) => e.fw_times = FwTimes::M5Compute([start, end]),
                    FwTimes::G17pCompute(_) => e.fw_times = FwTimes::G17pCompute([start, end]),
                    _ => {}
                }
                return;
            }
            i = i.wrapping_add(1);
        }
        let inner = &mut *g;
        if kick == 0 || start == 0 || end < start {
            return;
        }
        if let Some(late) = inner.late_kicks.iter_mut().find(|k| **k == kick) {
            *late = 0;
            if let Some(usage) = inner.usage.as_ref() {
                usage.charge(true, &[start, end, 0, 0], &mut inner.covered);
            }
        }
    }

    /// Whether the 24-bit hardware stamp `hw_stamp` (`raw / 0x100`) covers a pending SKSM compute
    /// command whose completion record has not been handed over (`note_compute_record`): stock
    /// then reads the whole completion ring once (`resync_compute_completions`). Runs in any
    /// context.
    pub(crate) fn awaits_compute_record(&self, hw_stamp: u64) -> bool {
        let g = self.inner.lock();
        let delta = (hw_stamp as u32).wrapping_sub(g.retired_stamp as u32) & 0x00ff_ffff;
        if delta == 0 || delta >= 0x0080_0000 {
            return false;
        }
        let target = g.retired_stamp.wrapping_add(u64::from(delta));
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.stamp_value > target {
                break;
            }
            if e.failed.is_none()
                && matches!(
                    e.fw_times,
                    FwTimes::M5Compute([0, _]) | FwTimes::G17pCompute([0, _])
                )
            {
                return true;
            }
            i = i.wrapping_add(1);
        }
        false
    }

    /// Whether a queued command of this slot has timestamps the host writes when it retires:
    /// a firmware wait on a later command could end before they are written (stock
    /// `Refusal::ProducerPending`).
    pub(crate) fn host_timestamps_pending(&self) -> bool {
        let g = self.inner.lock();
        g.host_ts_through > g.retired_stamp
    }

    /// The fence of the newest queued command whose timestamps the host writes when it retires,
    /// while one has not retired (`host_timestamps_pending`). Once it signals, the host has
    /// written its timestamps and those of every earlier command of the slot: the slot retires
    /// in stamp order and writes each command's timestamps before it signals any fence. A
    /// command a recovery cancelled ends without them, and so would any later one. Should that
    /// command have left the ring unretired (a restart's replay takes it, `take_set`), the
    /// newest pending command's fence, which signals after its replay's, as before this asked
    /// for nothing but that; `None` with nothing pending.
    pub(crate) fn host_timestamps_writer(&self) -> Option<Fence> {
        let g = self.inner.lock();
        if g.host_ts_through <= g.retired_stamp || g.head == g.tail {
            return None;
        }
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.stamp_value == g.host_ts_through {
                if let Some(f) = e.fence.as_ref() {
                    return Some(f.clone());
                }
                break;
            }
            i = i.wrapping_add(1);
        }
        g.ring[g.head.wrapping_sub(1) & STAMP_RING_MASK]
            .fence
            .clone()
    }

    pub(crate) fn in_flight(&self) -> usize {
        let g = self.inner.lock();
        g.head.wrapping_sub(g.tail)
    }

    /// When the oldest pending command last made progress (`progress_ns`), or `None` while
    /// nothing is pending.
    pub(crate) fn progress_since(&self) -> Option<u64> {
        let g = self.inner.lock();
        let since = self.progress_ns.load(Ordering::Relaxed);
        (g.head != g.tail && since != 0).then_some(since)
    }

    /// The publication ordinal of the oldest pending command, or `None` while nothing is pending.
    pub(crate) fn head_published(&self) -> Option<u64> {
        let g = self.inner.lock();
        (g.head != g.tail).then(|| g.ring[g.tail & STAMP_RING_MASK].published)
    }

    /// The SKSM watchdog's account of the oldest pending command, kept with it
    /// (`StampEntry::watch`).
    pub(crate) fn set_head_watch(&self, account: WatchAccount) {
        let mut g = self.inner.lock();
        if g.head != g.tail {
            let idx = g.tail & STAMP_RING_MASK;
            g.ring[idx].watch = Some(account);
        }
    }

    /// The account the oldest pending command was published again with after a restart
    /// (`prepare_replay`), once: the watchdog takes it up instead of starting a new one.
    pub(crate) fn take_head_carry(&self) -> Option<WatchAccount> {
        let mut g = self.inner.lock();
        if g.head == g.tail {
            return None;
        }
        let idx = g.tail & STAMP_RING_MASK;
        let e = &mut g.ring[idx];
        if !core::mem::take(&mut e.watch_carried) {
            return None;
        }
        e.watch
    }

    /// The latest publication ordinal among the commands this slot retired, and when it last
    /// retired one (0 for never).
    pub(crate) fn newest_retired(&self) -> (u64, u64) {
        (
            self.newest_retired.load(Ordering::Relaxed),
            self.retired_at_ns.load(Ordering::Relaxed),
        )
    }

    /// SKSM render pair: the tiler start of its running render, the oldest pending one whose
    /// tiler started and whose fragment end is unwritten, skipping the ones that have not
    /// started and those a restart failed (stock `running` and `running_start`,
    /// g17/queue/render.rs:2704-2725). The pass is G17P's record, or the tiler start and the
    /// fragment end 24 bytes on of M5's (stock `Memory::pass`,
    /// g17/queue/render/memory.rs:803-813). `None` without one, or for a slot that is no SKSM
    /// render pair. Read while firmware is halted.
    pub(crate) fn running_start(&self) -> Option<u64> {
        let g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            let [start, end] = match e.fw_times {
                FwTimes::G17pRender(p) => g17p_pass(p),
                FwTimes::M5Render(_) => match e.fw_times.words() {
                    Some([start, _, _, end]) => [start, end],
                    None => [0, 0],
                },
                _ => return None,
            };
            if e.failed.is_none() && start != 0 && end == 0 {
                return Some(start);
            }
            i = i.wrapping_add(1);
        }
        None
    }

    /// G17P render pair: the state of its oldest pending render that a restart did not fail and
    /// that did not finish both stages, or `Finished` when every such render did (stock
    /// `front_untouched`, g17/queue/render.rs:2678-2702, 4977-5001). `None` when nothing such is
    /// pending or the slot is no G17P render pair. Read while firmware is halted.
    pub(crate) fn g17p_front(&self) -> Option<G17pFront> {
        let g = self.inner.lock();
        let mut fresh = false;
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            let FwTimes::G17pRender(p) = e.fw_times else {
                return None;
            };
            i = i.wrapping_add(1);
            if e.failed.is_some() {
                continue;
            }
            fresh = true;
            match g17p_pass(p) {
                [0, 0] => return Some(G17pFront::Unstarted),
                [s, e] if s != 0 && e != 0 => {}
                _ => return Some(G17pFront::Started),
            }
        }
        fresh.then_some(G17pFront::Finished)
    }

    /// At a G17P firmware restart, while firmware is halted and before it resumes: what each
    /// pending command becomes, so that none reports success unless it runs afterwards (stock
    /// marks the commands in flight before the firmware resumes, g17/recovery.rs:391-397).
    /// - A guilty VM's (`guilty`) fails with EIO.
    /// - A render whose tiler started and whose fragment end is unwritten was interrupted: the
    ///   restart drops it, and it may have run partly, so it fails with ECANCELED and is never
    ///   run again (stock `settle_interrupted_front`, g17/queue/render.rs:3236-3241).
    /// - A render that has not started runs as usual after the restart (g17/replay.rs:41-46),
    ///   or firmware retires it without running it (`unstarted_at_restart`).
    /// - A compute command whose timestamp words show it never ran (stock's
    ///   `retirement::unexecuted`, start and end together) is kept so too. Its queue fails it
    ///   with ECANCELED, as before, unless firmware retires it soon (`KEPT_COMPUTE_NS`).
    /// - A render that finished both stages ran; it retires with its stamp.
    /// - Any other command (a G17P compute command that started) fails with ECANCELED.
    ///
    /// What was kept is held, once retired, for its queue's decision (`restart_set`); its
    /// queue's worker is told. The failed ones end once every command before them retired
    /// (`retire_hardirq`). Returns how many failed and how many were kept to run.
    pub(crate) fn mark_g17p_restart(&self, guilty: bool) -> (usize, usize) {
        let mut g = self.inner.lock();
        let (mut failed, mut kept) = (0, 0);
        let mut i = g.tail;
        while i != g.head {
            let e = &mut g.ring[i & STAMP_RING_MASK];
            i = i.wrapping_add(1);
            if e.failed.is_some() {
                continue;
            }
            let keep = match (guilty, e.fw_times) {
                (true, _) => Err(EIO),
                (false, FwTimes::G17pRender(p)) => match g17p_pass(p) {
                    [0, 0] => Ok(true),
                    [s, e] if s != 0 && e != 0 => Ok(false),
                    _ => Err(ECANCELED),
                },
                (false, FwTimes::G17pCompute(_)) if !e.ticks.is_null() => {
                    match restart_group(
                        RestartRecord::Compute(g17p_ticks(e.ticks)),
                        true,
                        true,
                        false,
                        0,
                    ) {
                        ReplayGroup {
                            abandoned: true, ..
                        } => Ok(true),
                        _ => Err(ECANCELED),
                    }
                }
                (false, _) => Err(ECANCELED),
            };
            match keep {
                Ok(true) => {
                    e.unstarted_at_restart = true;
                    e.released = false;
                    kept += 1;
                }
                Ok(false) => {}
                Err(err) => {
                    e.failed = Some(err);
                    failed += 1;
                }
            }
        }
        if kept != 0 {
            g.kept_at = now_ns();
            if !g.worker.is_null() {
                // SAFETY: a set `worker` is its queue's live backlog, cleared under this lock
                // before it is stopped.
                unsafe { shim::backlog_kick_raw(g.worker) };
            }
        }
        (failed, kept)
    }

    /// Fail with `err` the compute commands a restart kept (`mark_g17p_restart`) that firmware
    /// has not retired, which end then as they did before compute was kept. Any context.
    pub(crate) fn fail_kept_compute(&self, err: Error) {
        {
            let mut g = self.inner.lock();
            let retired = g.retired_stamp;
            let mut i = g.tail;
            while i != g.head {
                let e = &mut g.ring[i & STAMP_RING_MASK];
                i = i.wrapping_add(1);
                if e.unstarted_at_restart
                    && !e.released
                    && e.failed.is_none()
                    && e.stamp_value > retired
                    && matches!(e.fw_times, FwTimes::G17pCompute(_))
                {
                    e.failed = Some(err);
                }
            }
        }
        self.retire_to(None, shim::timer_counter(), &mut |_, _| {});
    }

    /// G17P render pair: a firmware restart blamed its work as collateral (stock
    /// `note_collateral`, g17/recovery.rs:176-182). An executed retirement of its work clears
    /// the mark.
    pub(crate) fn note_collateral(&self) {
        let newest = self.newest_executed.load(Ordering::Acquire);
        self.collateral.store(newest + 1, Ordering::Release);
    }

    /// Whether an earlier restart blamed this pair's work as collateral and none of its work
    /// ran to its end since (stock `collateral_before`, g17/recovery.rs:171-175, and
    /// g17/queue/render.rs:2604-2611): its work hung the GPU again, so the hang is its own.
    pub(crate) fn collateral_before(&self) -> bool {
        let mark = self.collateral.load(Ordering::Acquire);
        mark != 0 && self.newest_executed.load(Ordering::Acquire) + 1 == mark
    }

    /// G17P render pair: it has a running render at the firmware restart `restart` (the number
    /// of recoveries before it), read while firmware is halted (`running_before`).
    pub(crate) fn note_running(&self, restart: u64) {
        let newest = self.newest_executed.load(Ordering::Acquire);
        self.running_restart.store(restart, Ordering::Relaxed);
        self.running_mark.store(newest + 1, Ordering::Release);
    }

    /// Whether this pair had a running render at the restart before `restart` too, and none of
    /// its work ran to its end since (`note_running`): the work it runs makes no progress across
    /// restarts. An executed retirement clears it, as it clears the collateral mark.
    pub(crate) fn running_before(&self, restart: u64) -> bool {
        let mark = self.running_mark.load(Ordering::Acquire);
        mark != 0
            && self.running_restart.load(Ordering::Relaxed).wrapping_add(1) == restart
            && self.newest_executed.load(Ordering::Acquire) + 1 == mark
    }

    /// Whether the VM of this slot's work has failed already, its status no longer OK
    /// (`note_fault_hardirq`): a restart, a fault or the watchdog found it guilty before.
    pub(crate) fn vm_failed(&self) -> bool {
        let g = self.inner.lock();
        let ptr = g.vm_status_ptr;
        // SAFETY: `vm_status_ptr` is valid while attached under `SpinLockIrq`, held here.
        !ptr.is_null()
            && unsafe { core::ptr::read_volatile(&raw const (*ptr).status) }
                != uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_OK
    }

    /// SKSM: the watchdog allowance of this slot's queue, ms.
    pub(crate) fn set_allowance(&self, ms: u32) {
        self.allowance_ms.store(ms, Ordering::Relaxed);
    }

    pub(crate) fn allowance_ms(&self) -> u32 {
        self.allowance_ms.load(Ordering::Relaxed)
    }

    /// The firmware failed the command of this compute slot whose raw completion stamp is
    /// `stamp` (`Event::ComputeFault`, or a `ChannelError` of the compute engine). The newest
    /// such stamp is kept, as stock keeps its queue's (`Queue::note_fault`,
    /// g17/queue/compute.rs:987-998, from `compute_fault`, g17/runtime/events.rs:108-116 and
    /// g17/event.rs:82-97). Any context.
    pub(crate) fn note_compute_fault(&self, stamp: u32) {
        let new = (1u64 << 32) | u64::from(stamp);
        let mut old = self.compute_fault.load(Ordering::Acquire);
        while old == 0 || stamp_newer(stamp, old as u32) {
            match self.compute_fault.compare_exchange_weak(
                old,
                new,
                Ordering::AcqRel,
                Ordering::Acquire,
            ) {
                Ok(_) => return,
                Err(seen) => old = seen,
            }
        }
    }

    /// The raw stamp of the newest command of this slot the firmware reported failed
    /// (`note_compute_fault`), if any.
    pub(crate) fn compute_fault(&self) -> Option<u32> {
        let v = self.compute_fault.load(Ordering::Acquire);
        (v != 0).then_some(v as u32)
    }

    /// A stage of the oldest pending command moved (a render's tiling stamp): it made progress
    /// at `now`, as stock's progress pass renews the deadline (g16/poll.rs:2071-2091).
    pub(crate) fn note_progress(&self, now: u64) {
        let g = self.inner.lock();
        if g.head != g.tail {
            self.progress_ns.store(now, Ordering::Relaxed);
        }
    }

    /// Whether the commands of this slot run sustained heavy work, the only work stock spreads
    /// over sibling compute channels or a second render pair (`sustained`, g17/pairs.rs:152-156).
    pub(crate) fn sustained(&self) -> bool {
        self.heavy_run.load(Ordering::Relaxed) >= SIBLING_SUSTAINED_KICKS
    }

    /// Whether firmware finished the oldest pending command but no retirement has seen it, as
    /// stock polls (`front_finished`, g17/queue/compute.rs:1340-1360; `render_needs_rescan`,
    /// g17/runtime/render.rs:1842-1867): a render or G17P compute command by the ticks or
    /// completion record firmware wrote for it (`FwTimes::finished`); an M5 compute command only
    /// once `hw_stamp`, the 24-bit hardware stamp (`raw / 0x100`) read after the retirement,
    /// covers it. Stock retires an M5 compute command only at its stamp (`poll`,
    /// g17/queue/compute/retirement.rs:176-205). Runs in any context.
    pub(crate) fn front_finished(&self, hw_stamp: u64) -> bool {
        let g = self.inner.lock();
        if g.head == g.tail {
            return false;
        }
        let e = &g.ring[g.tail & STAMP_RING_MASK];
        /* Work a restart kept waits for its queue's decision, not for a retirement. */
        if e.failed.is_some() || (e.unstarted_at_restart && !e.released && !g.worker.is_null()) {
            return false;
        }
        match e.fw_times {
            FwTimes::M5Compute(_) => {
                let delta = (hw_stamp as u32).wrapping_sub(g.retired_stamp as u32) & 0x00ff_ffff;
                delta != 0
                    && delta < 0x0080_0000
                    && g.retired_stamp.wrapping_add(u64::from(delta)) >= e.stamp_value
            }
            t => t.words().is_some_and(|w| t.finished(&w)),
        }
    }

    pub(crate) fn oldest_pending(&self) -> Option<Fence> {
        let g = self.inner.lock();
        if g.head == g.tail {
            return None;
        }
        g.ring[g.tail & STAMP_RING_MASK].fence.clone()
    }

    pub(crate) fn latest_pending(&self) -> Option<Fence> {
        let g = self.inner.lock();
        if g.head == g.tail {
            return None;
        }
        g.ring[g.head.wrapping_sub(1) & STAMP_RING_MASK]
            .fence
            .clone()
    }

    /// G17P: the pending command with fence `producer` has a consumer, a command of the queue's
    /// other engine that waits for it in firmware and was published (`StampEntry::
    /// firmware_consumer`; stock marks it once the consumer is visible, g17/queue/compute.rs:
    /// 3020, 4325-4333). Nothing when it retired already.
    pub(crate) fn note_firmware_consumer(&self, producer: &Fence) {
        let mut g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let idx = i & STAMP_RING_MASK;
            if g.ring[idx]
                .fence
                .as_ref()
                .is_some_and(|f| f.raw() == producer.raw())
            {
                g.ring[idx].firmware_consumer = true;
                return;
            }
            i = i.wrapping_add(1);
        }
    }

    /// G17P: pending command `stamp` waits in firmware for `producer` (`StampEntry::producers`),
    /// which its retirement checks. Up to two distinct producer fences (e.g. foreign/render +
    /// same-QID compute) are retained per entry.
    pub(crate) fn set_producer(&self, stamp: u64, producer: &Fence) {
        let mut g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let idx = i & STAMP_RING_MASK;
            if g.ring[idx].stamp_value == stamp {
                let slot = &mut g.ring[idx].producers;
                if slot.iter().flatten().any(|p| p.raw() == producer.raw()) {
                    return;
                }
                for dst in slot.iter_mut() {
                    if dst.is_none() {
                        *dst = Some(producer.clone());
                        return;
                    }
                }
                return;
            }
            i = i.wrapping_add(1);
        }
    }

    /// Retire every pending entry up to the 24-bit hardware stamp `hw_stamp` (`raw / 0x100`),
    /// in any context. Returns the number of fences retired.
    pub(crate) fn retire_hardirq(&self, hw_stamp: u64, gpu_ts: u64) -> u32 {
        self.retire_to(Some(hw_stamp), gpu_ts, &mut |_, _| {})
    }

    /// Like `retire_hardirq`, reporting each completed pass's `(start, end)` firmware ticks
    /// (`COMMAND_TIMESTAMP_HZ`) to `on_pass` for lock-free host-refill feed tracking.
    pub(crate) fn retire_hardirq_with_feed(
        &self,
        hw_stamp: u64,
        gpu_ts: u64,
        mut on_pass: impl FnMut(u64, u64),
    ) -> u32 {
        self.retire_to(Some(hw_stamp), gpu_ts, &mut on_pass)
    }

    /// The command whose 24-bit hardware stamp would be `hw_stamp` failed with `err`: firmware
    /// stores no stamp for it (stock g17/fw/channels.rs `ComputeFault`/`ChannelError`). Its fence
    /// ends with `err` once every earlier entry has retired, now or when their stamps arrive;
    /// nothing earlier is retired here, as it may still run (a tiling error while the previous
    /// fragment pass runs). Any context. Returns whether the command was pending.
    pub(crate) fn fail_entry(&self, hw_stamp: u64, err: Error) -> bool {
        {
            let mut g = self.inner.lock();
            let delta = (hw_stamp as u32).wrapping_sub(g.retired_stamp as u32) & 0x00ff_ffff;
            if delta == 0 || delta >= 0x0080_0000 {
                return false;
            }
            let target = g.retired_stamp.wrapping_add(u64::from(delta));
            let mut i = g.tail;
            loop {
                if i == g.head {
                    return false;
                }
                let idx = i & STAMP_RING_MASK;
                if g.ring[idx].stamp_value == target {
                    g.ring[idx].failed = Some(err);
                    break;
                }
                i = i.wrapping_add(1);
            }
        }
        self.retire_to(None, 0, &mut |_, _| {});
        true
    }

    fn retire_to(
        &self,
        hw_stamp: Option<u64>,
        gpu_ts: u64,
        on_pass: &mut dyn FnMut(u64, u64),
    ) -> u32 {
        let mut retired = 0u32;
        let mut newest = 0u64;
        let mut executed = 0u64;
        let retired_hw: u64;
        let trace_on = shim::trace_complete_enabled();
        let mut to_signal: [Option<Fence>; STAMP_RING_SIZE] = [const { None }; STAMP_RING_SIZE];
        let mut to_trace: [(u64, u64, u64); STAMP_RING_SIZE] = [(0, 0, 0); STAMP_RING_SIZE];

        {
            let mut g = self.inner.lock();
            /* Extend 24-bit hardware stamp (`raw / 0x100`) monotonically across wraps. */
            if let Some(hw) = hw_stamp {
                let delta = (hw as u32).wrapping_sub(g.retired_stamp as u32) & 0x00ff_ffff;
                if delta != 0 && delta < 0x0080_0000 {
                    g.retired_stamp = g.retired_stamp.wrapping_add(u64::from(delta));
                }
            }

            /* In order: an entry retires once its stamp was reached, or, failed, once every
             * entry before it retired. */
            while g.tail != g.head {
                let idx = g.tail & STAMP_RING_MASK;
                let stamp = g.ring[idx].stamp_value;
                let e = &g.ring[idx];
                if e.failed.is_none() && stamp > g.retired_stamp {
                    break;
                }
                /* Work a G17P restart kept, which firmware has retired: held, with what comes
                 * after it, until its queue decides whether it runs again (`restart_set`). */
                if e.failed.is_none()
                    && e.unstarted_at_restart
                    && !e.released
                    && !g.worker.is_null()
                {
                    // SAFETY: a set `worker` is its queue's live backlog, cleared under this lock
                    // before it is stopped.
                    unsafe { shim::backlog_kick_raw(g.worker) };
                    break;
                }
                let mut failed = g.ring[idx].failed.take();
                /* A completed command's firmware ticks go, stage by stage, to its user timestamp
                 * cells and its file's busy time; a stage without them gets the retirement time
                 * in its cells (`FwTimes::user_ns`). A G17P command firmware retired without
                 * running it never reports success: it ends with ENODATA, as stock's retirement
                 * poll reports it (`classify_unexecuted`). */
                let fw_times = g.ring[idx].fw_times;
                let words = if failed.is_none() {
                    fw_times.words()
                } else {
                    None
                };
                let mut ticks = words.filter(|t| fw_times.valid(t));
                if fw_times.unexecuted(ticks.as_ref())
                    || (failed.is_none() && ticks.is_none() && g.ring[idx].unstarted_at_restart)
                {
                    failed = Some(ENODATA);
                    ticks = None;
                }
                /* The other engine's command it waited for in firmware failed: it fails too,
                 * with ECANCELED, though firmware ran it (stock `check_firmware_producers` and
                 * `PRODUCER_FAILED`, g17/job.rs:292-302, g17/dependency.rs:25). */
                if failed.is_none()
                    && g.ring[idx]
                        .producers
                        .iter()
                        .flatten()
                        .any(|p| shim::fence_error(p.raw()) < 0)
                {
                    failed = Some(ECANCELED);
                    ticks = None;
                }
                if stamp > g.retired_stamp {
                    g.retired_stamp = stamp;
                }
                /* A failed command never reaches its WorkNode completion count; once a later
                 * command retired, firmware has moved past it. */
                if failed.is_some() {
                    g.failed_unsettled = stamp;
                } else if g.failed_unsettled != 0 && stamp > g.failed_unsettled {
                    self.settled_unfinished
                        .fetch_max(g.failed_unsettled, Ordering::AcqRel);
                    g.failed_unsettled = 0;
                }
                let is_compute = g.ring[idx].is_compute;
                /* A completed command's execution times extend the slot's run of heavy commands
                 * (stock `heavy_run` on retirement, g17/pairs.rs:137-150). A completed render's
                 * tiling start and fragment end count as stock reads them, its tiling end
                 * unwritten or not (`render_heavy_run`, g17/queue/render.rs:2956-2965). */
                let run = self.heavy_run.load(Ordering::Relaxed);
                let run = match (is_compute, ticks.as_ref(), words.as_ref()) {
                    (true, Some(t), _) => Some(heavy_run(run, t[0], t[1])),
                    (false, _, Some(t)) if failed.is_none() => {
                        Some(render_heavy_run(run, t[0], t[3]))
                    }
                    _ => None,
                };
                if let Some(run) = run {
                    self.heavy_run.store(run, Ordering::Relaxed);
                }
                let inner = &mut *g;
                /* Each stage with its own start and end is charged, as stock charges vertex and
                 * fragment apart (g17/completion.rs:1066-1074): firmware need not write the
                 * tiling end (stock's `diagnostic_ta_timestamp_upper`). */
                if let (Some(t), Some(usage)) = (words.as_ref(), inner.usage.as_ref()) {
                    if failed.is_none() {
                        usage.charge(is_compute, t, &mut inner.covered);
                    }
                }
                if failed.is_none() {
                    let pass = match (is_compute, ticks.as_ref(), words.as_ref()) {
                        (true, Some(t), _) if t[0] != 0 && t[1] > t[0] => Some((t[0], t[1])),
                        (false, _, Some(t)) if t[0] != 0 && t[3] > t[0] => Some((t[0], t[3])),
                        (false, _, Some(t)) if t[2] != 0 && t[3] > t[2] => Some((t[2], t[3])),
                        _ => None,
                    };
                    if let Some((start, end)) = pass {
                        on_pass(start, end);
                    }
                    if is_compute {
                        let dur_us = match pass {
                            Some((start, end)) => {
                                (shim::counter_to_ns(end - start, shim::timer_freq()) / 1000)
                                    .min(u64::from(u32::MAX)) as u32
                            }
                            None => {
                                let started = inner.ring[idx]
                                    .published_ns
                                    .max(self.retired_at_ns.load(Ordering::Relaxed));
                                if started != 0 {
                                    (now_ns().saturating_sub(started) / 1000)
                                        .min(u64::from(u32::MAX)) as u32
                                } else {
                                    0
                                }
                            }
                        };
                        if dur_us != 0 {
                            let prev = self.compute_ewma_us.load(Ordering::Relaxed);
                            self.compute_ewma_us
                                .store(note_compute_ewma_us(prev, dur_us), Ordering::Relaxed);
                        }
                    }
                }
                if failed.is_none()
                    && inner.ring[idx].kick != 0
                    && matches!(
                        inner.ring[idx].fw_times,
                        FwTimes::M5Compute([0, _]) | FwTimes::G17pCompute([0, _])
                    )
                {
                    let at = inner.late_next % LATE_KICKS;
                    inner.late_kicks[at] = inner.ring[idx].kick & 0xff_ffff_ffff;
                    inner.late_next = inner.late_next.wrapping_add(1);
                }
                if let Some(ts_node) = g.ring[idx].timestamps.take() {
                    if failed.is_none() {
                        /* In ns, as GET_TIME (stock `ticks_to_ns`, g17/completion.rs:95-100). */
                        let ts_val = shim::counter_to_ns(gpu_ts, shim::timer_freq());
                        let ns = fw_times.user_ns(words.as_ref(), ts_val);
                        for tw in ts_node.writes.iter() {
                            tw.write_hardirq(ns[tw.which]);
                        }
                    }
                    g.retired_ts.push(ts_node);
                }
                let fence = g.ring[idx].fence.take();
                if let (Some(f), Some(err)) = (fence.as_ref(), failed) {
                    f.set_error(err);
                }
                if trace_on {
                    let (gs, ge) = match (is_compute, words.as_ref()) {
                        (true, Some(t)) => (t[0], t[1]),
                        (false, Some(t)) => (t[0], t[3]),
                        _ => (0, 0),
                    };
                    if let Some(slot) = to_trace.get_mut(retired as usize) {
                        *slot = (stamp, gs, ge);
                    }
                }
                to_signal[retired as usize] = fence;
                newest = newest.max(g.ring[idx].published);
                if failed.is_none() {
                    executed = executed.max(g.ring[idx].published);
                }
                g.ring[idx].unstarted_at_restart = false;
                g.leaves(idx);
                g.tail = g.tail.wrapping_add(1);
                retired += 1;
            }
            /* Commands the watchdog failed that firmware has now retired give up their QoS
             * owners (`time_out_all`), and a traversal among them runs no more. */
            if g.held_qos_len != 0 {
                let upto = g.retired_stamp;
                g.complete_held_qos(Some(upto));
            }
            retired_hw = g.retired_stamp;
            if g.held_traversal != 0 && g.held_traversal <= g.retired_stamp {
                g.held_traversal = 0;
            }
            self.retired_mirror
                .store(g.retired_stamp, Ordering::Release);
            if retired != 0 && g.watch && !g.worker.is_null() {
                // SAFETY: a set `worker` is its queue's live backlog, cleared under this lock
                // before it is stopped.
                unsafe { shim::backlog_kick_raw(g.worker) };
            }
            if retired != 0 {
                let now = now_ns();
                let since = if g.head == g.tail {
                    /* Nothing pending owes a noted completion: stock clears it once the pair is
                     * empty (g17/runtime/render/observe.rs:292-303). */
                    self.noted_ns.store(0, Ordering::Relaxed);
                    0
                } else {
                    now
                };
                self.progress_ns.store(since, Ordering::Relaxed);
                self.newest_retired.fetch_max(newest, Ordering::Relaxed);
                self.newest_executed.fetch_max(executed, Ordering::Release);
                self.retired_at_ns.store(now, Ordering::Relaxed);
            }
        }

        if trace_on && retired != 0 {
            let n = retired as usize;
            for (f, &(stamp, gs, ge)) in to_signal.iter().take(n).zip(to_trace.iter().take(n)) {
                shim::trace_complete(self.qid, stamp, retired_hw, gs, ge, f.as_ref());
            }
        }

        /* Signal dma_fences outside our leaf lock, completing the kicks' output fences they
         * end in this pass. */
        shim::signal_draining(&mut to_signal[..retired as usize]);
        retired
    }

    pub(crate) fn abort_all(&self, err: Error) {
        self.abort(err, false);
    }

    /// The watchdog failed every pending command with `err` while firmware still holds them: as
    /// `abort_all`, but each command's QoS owners stay in the table, its queue's row naming its
    /// owner, until firmware retires the command or the slot goes (`hold_qos`). Stock fails a
    /// timed-out command's completion at once but completes its QoS owner only when the command
    /// is witnessed retired, or settled after its context's kill (`Queue::timeout` and
    /// `quarantine`, g17/queue/compute.rs:2857-2884, 1384-1433, which complete no owner;
    /// `qos_pending` cleared and `complete_qos` called in `retire`, compute.rs:1551-1555,
    /// `release_witnessed_inner`, compute.rs:1756-1760, and `settle_exit` after the kill's
    /// acknowledgement, g17/queue/compute/exit.rs:284-354).
    pub(crate) fn time_out_all(&self, err: Error) {
        self.abort(err, true);
    }

    /// A GPU restart discarded every command firmware held: a traversal the watchdog failed runs
    /// no more (`held_traversal`), as stock's recovery ends one (g17/recovery.rs:391-425).
    pub(crate) fn end_held_traversal(&self) {
        self.inner.lock().held_traversal = 0;
    }

    fn abort(&self, err: Error, hold_qos: bool) {
        let mut count = 0usize;
        let mut to_signal: [Option<Fence>; STAMP_RING_SIZE] = [const { None }; STAMP_RING_SIZE];
        {
            let mut g = self.inner.lock();
            while g.tail != g.head {
                let idx = g.tail & STAMP_RING_MASK;
                if let Some(ts_node) = g.ring[idx].timestamps.take() {
                    g.retired_ts.push(ts_node);
                }
                /* A traversal the watchdog fails still runs until firmware retires it; one
                 * firmware reported failed no longer runs. */
                if hold_qos && g.ring[idx].traversal && g.ring[idx].failed.is_none() {
                    g.held_traversal = g.held_traversal.max(g.ring[idx].stamp_value);
                }
                /* A command firmware reported failed keeps its own error. */
                let e = g.ring[idx].failed.take().unwrap_or(err);
                /* Cancelled: firmware never counts its WorkNode completions. */
                self.settled_unfinished
                    .fetch_max(g.ring[idx].stamp_value, Ordering::AcqRel);
                if let Some(f) = g.ring[idx].fence.take() {
                    f.set_error(e);
                    to_signal[count] = Some(f);
                }
                if hold_qos {
                    g.hold_qos(idx);
                }
                g.leaves(idx);
                g.tail = g.tail.wrapping_add(1);
                count += 1;
            }
            self.progress_ns.store(0, Ordering::Relaxed);
        }
        for f in to_signal[..count].iter_mut() {
            if let Some(fence) = f.take() {
                fence.signal();
            }
        }
    }
}
