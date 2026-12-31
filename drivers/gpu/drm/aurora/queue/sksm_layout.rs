// SPDX-License-Identifier: GPL-2.0-only

//! SKSM compute/render/pool layouts, TVB growth and shrink policies, and freelist settling.

use super::*;

pub(super) const SKSM_COMP_WINDOW: usize = 64;
pub(super) const SKSM_COMP_DESC_SLOTS: usize = SKSM_COMP_WINDOW;
pub(super) const SKSM_COMP_REC_SLOTS: usize = 64;
pub(super) const SKSM_COMP_DESC_STRIDE: usize = 0x4000;
pub(super) const SKSM_COMP_REC_STRIDE: usize = 0x2000;
pub(crate) const SKSM_COMP_PRED_OFF: usize = 0x400;
pub(crate) const SKSM_COMP_ANN_OFF: usize = 0x800;
pub(crate) const SKSM_QUEUE_CONFIG_BYTES: usize = 0xc0;
pub(crate) const SKSM_COMP_CFG_STRIDE: usize = 0x1000;
pub(crate) const SKSM_COMP_CFG_BYTES: usize = SKSM_COMP_REC_SLOTS * SKSM_COMP_CFG_STRIDE;
const _: () = assert!(
    SKSM_QUEUE_CONFIG_BYTES <= SKSM_COMP_CFG_STRIDE && SKSM_QUEUE_CONFIG_BYTES <= SKSM_COMP_PRED_OFF
    && SKSM_COMP_CFG_BYTES % crate::chip::PAGE_SIZE == 0
);

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum CompCfgAt {
    Cached(usize),
    Records(usize),
}

pub(crate) const fn sksm_comp_cfg_at(is_m5: bool, rslot: usize) -> CompCfgAt {
    if is_m5 {
        CompCfgAt::Cached(rslot * SKSM_COMP_CFG_STRIDE)
    } else { CompCfgAt::Records(rslot * SKSM_COMP_REC_STRIDE) }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum ConsumeWait {
    Proceed,
    KeepForWorker,
    RetryLater,
    TimedOut,
}

pub(crate) const fn consume_wait(
    consumed: bool, from_kick: bool, waited_ns: u64, limit_ns: u64,
) -> ConsumeWait {
    if consumed {
        ConsumeWait::Proceed
    } else if from_kick { ConsumeWait::KeepForWorker } else if waited_ns >= limit_ns {
        ConsumeWait::TimedOut
    } else { ConsumeWait::RetryLater }
}

pub(crate) const SLOT_REUSE_LIMIT_NS: u64 = 500_000_000;
pub(crate) const RING_ROOM_LIMIT_NS: u64 = 10_000_000;
pub(crate) const fn classic_room_rings(is_compute: bool) -> (SubmitRing, Option<SubmitRing>) {
    if is_compute {
        (SubmitRing::Classic(2), None)
    } else { (SubmitRing::Classic(1), Some(SubmitRing::Classic(0))) }
}

pub(crate) const ADMISSION_SLICE_NS: u64 = 10_000_000;
pub(crate) const fn install_slice_ns(waited_ns: u64, limit_ns: u64) -> u64 {
    let left = limit_ns.saturating_sub(waited_ns);
    if left < ADMISSION_SLICE_NS { left } else { ADMISSION_SLICE_NS }
}

#[derive(Debug, PartialEq, Eq)]
pub(crate) enum PoolWait<F> {
    Grow,
    KeepForWorker,
    Retire(F),
}

pub(crate) fn pool_wait<F>(from_kick: bool, retire: Option<F>) -> PoolWait<F> {
    match (from_kick, retire) {
        (true, _) => PoolWait::KeepForWorker,
        (false, Some(f)) => PoolWait::Retire(f),
        (false, None) => PoolWait::Grow,
    }
}

pub(crate) fn compute_pool_covers(
    is_hal400: bool,
    pool_blocks: usize,
    g18_hwm: Option<hal400::ComputePoolHwm>,
    cmd: &DecodedCmd,
    need: usize,
) -> bool {
    if is_hal400 && cmd.has_resources {
        let req = cmd.compute_plan.g18_hwm();
        g18_hwm.is_some_and(|cur| cur.covers(&req) && pool_blocks >= cur.blocks)
    } else {
        pool_blocks >= need
    }
}

/// Whether a compute dispatch must wait for its stamp slot to drain before growing or
/// reconfiguring an SKSM compute pool. Classic queues have no SKSM compute graph or
/// dynamic compute pool, so they never block on `KeepReason::Pool`.
pub(crate) fn compute_pool_retire<F>(
    spec: &ChipSpec,
    need: impl FnOnce() -> Result<usize>,
    covers: impl FnOnce(usize) -> Result<bool>,
    latest_pending: impl FnOnce() -> Option<F>,
) -> Result<Option<Option<F>>> {
    if spec.is_classic() {
        return Ok(None);
    }
    let need = need()?;
    let covered = covers(need).is_ok_and(|ok| ok);
    Ok((!covered).then(latest_pending))
}

pub(crate) fn pool_keep<F>(
    from_kick: bool,
    pool_retire: Option<Option<F>>,
) -> Option<(Option<F>, KeepReason)> {
    let retire = pool_retire?;
    match pool_wait(from_kick, retire) {
        PoolWait::Grow => None,
        PoolWait::KeepForWorker => Some((None, KeepReason::Pool)),
        PoolWait::Retire(f) => Some((Some(f), KeepReason::Pool)),
    }
}

/// Whether render graphs of this GPU grow their USC render pool to the GPU-shape floor instead
/// of keeping the fixed 44-block pool in their slot: G17P parts with more than two clusters
/// (T6041). Four-cluster tiling runs vertex work on every cluster beside fragment work; with 44
/// blocks the firmware restarts the GPU on small depth/stencil passes that make no progress
/// (reason 0), and stock sizes the pool at three blocks per enabled core
/// (`render_rt::base_blocks`, g17/fw/render_rt.rs:70-88).
pub(crate) const fn g17p_wide_render_pools(spec: &crate::chip::ChipSpec, clusters: u32) -> bool {
    spec.is_sksm_v26b123() && clusters > 2
}

/// The two G17P pool windows of this GPU (`target::G17P_POOL_WINDOW`, or
/// `target::G17P_WIDE_POOL_WINDOW` with [`g17p_wide_render_pools`]).
pub(crate) fn g17p_pool_window(
    spec: &crate::chip::ChipSpec, clusters: u32,
) -> [core::ops::Range<u64>; 2] {
    if g17p_wide_render_pools(spec, clusters) {
        crate::target::G17P_WIDE_POOL_WINDOW
    } else {
        crate::target::G17P_POOL_WINDOW
    }
}

/// Dynamic SKSM pool VA windows for `spec`: one 48 GiB unified arena on M5/M6
/// (`target::M5_POOL_ARENA`), the two G17P lower-window gaps on G17P (`g17p_pool_window`), and
/// empty ranges on Classic/Tier 3.
pub(crate) fn sksm_pool_windows(
    spec: &crate::chip::ChipSpec, clusters: u32,
) -> [core::ops::Range<u64>; 2] {
    if spec.is_m5_family() {
        [crate::target::M5_POOL_ARENA, 0..0]
    } else if spec.is_classic_or_tier3() {
        [0..0, 0..0]
    } else {
        g17p_pool_window(spec, clusters)
    }
}

/// Render pairs one render pool serves (`rt::g17p_render_blocks`): every pair of a queue on M5,
/// one on G17P, where each render pair's graph has a pool of its own.
pub(crate) fn g17p_pool_pairs(spec: &crate::chip::ChipSpec) -> Result<u8> {
    if spec.is_m5_family() { u8::try_from(spec.render_pairs()).map_err(|_| EINVAL) } else { Ok(1) }
}

pub(crate) fn g17p_pool_fits(blocks: usize) -> Result {
    let total = u64::try_from(SksmPoolLayout::g17p_with_blocks(false, 0, blocks).total)
        .map_err(|_| E2BIG)?;
    if total > crate::target::G17P_POOL_MAX_BYTES { return Err(E2BIG); }
    Ok(())
}

/// Idle window after which an open G17P compute queue's grown lower-VA pool is vacated.
pub(crate) const COMPUTE_OPEN_IDLE_NS: u64 = 30_000_000_000;
/// How long a G17P pool placement that found the pool window full waits for another client's
/// render pool to become free to give back (`vacate_open_g17p_render_pools`) before it fails
/// with ENOSPC.
pub(crate) const G17P_PRESSURE_WAIT_NS: u64 = 1_000_000_000;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum OpenPoolVacate {
    Skip,
    VacateNow,
    Wait(u64),
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct OpenComputePoolVacateState {
    pub(crate) has_grown_pool: bool,
    pub(crate) open: bool,
    pub(crate) claimed: bool,
    pub(crate) has_backlog: bool,
    pub(crate) drained: bool,
    pub(crate) pool_settled: bool,
    pub(crate) killed: bool,
    pub(crate) channel_ack_pending: bool,
    pub(crate) traversal_running: bool,
    pub(crate) restart_pending: bool,
}

pub(crate) const fn g17p_open_compute_pool_vacate_due(
    s: OpenComputePoolVacateState, now_ns: u64, last_pub_ns: u64, require_idle: bool,
) -> OpenPoolVacate {
    if !s.has_grown_pool || !s.open || s.claimed || s.has_backlog || !s.drained || !s.pool_settled
        || s.killed || s.channel_ack_pending || s.traversal_running || s.restart_pending {
        return OpenPoolVacate::Skip;
    }
    if !require_idle { return OpenPoolVacate::VacateNow; }
    let elapsed = now_ns.saturating_sub(last_pub_ns);
    if elapsed >= COMPUTE_OPEN_IDLE_NS {
        OpenPoolVacate::VacateNow
    } else {
        OpenPoolVacate::Wait(COMPUTE_OPEN_IDLE_NS - elapsed)
    }
}

pub(super) enum Awaited<T> {
    Ready(T),
    Pending(Option<Fence>),
}

pub(super) enum Install {
    Ready,
    Recovered,
    Pending(Option<Fence>),
}

pub(crate) const fn sksm_render_slots(is_m5: bool) -> usize {
    if is_m5 { 64 } else { 36 }
}
pub(crate) const SKSM_RENDER_SLOTS_MAX: usize = sksm_render_slots(true);
pub(super) const SKSM_RENDER_REC_SLOTS: usize = 64;
pub(super) const SKSM_RENDER_DESC_STRIDE: usize = 0x8000;
pub(super) const SKSM_RENDER_REC_STRIDE: usize = 0x4000;
pub(super) const SKSM_REC_TS_OFF: usize = 0x1000;
const _: () = assert!(SKSM_RENDER_SLOTS_MAX <= SKSM_RENDER_REC_SLOTS);
const _: () = assert!(
    sksm_render_slots(false) <= SKSM_RENDER_SLOTS_MAX
        && sksm_render_slots(false) <= SKSM_G17P_PB_SCRATCH_SLOTS
        && SKSM_PB_FIRST_SCENE + sksm_render_slots(false) <= SKSM_PB_SCENES
        && SKSM_RENDER_SLOTS_MAX <= template::RING_SLOTS_MAX
);
const _: () = assert!(SKSM_COMP_WINDOW <= SKSM_COMP_REC_SLOTS);
const _: () = assert!(SKSM_RENDER_SLOTS_MAX <= crate::fence::STAMP_RING_SIZE);
const _: () = assert!(SKSM_COMP_WINDOW <= crate::fence::STAMP_RING_SIZE);
const _: () = assert!(CL_WORK_SLOTS <= crate::fence::STAMP_RING_SIZE);
const _: () = assert!(
    (4 * SKSM_COMP_WINDOW) as u32 <= SKSM_ITEM_RING_ENTRIES
        && (4 * SKSM_RENDER_SLOTS_MAX) as u32 <= SKSM_ITEM_RING_ENTRIES
);
pub(super) const SKSM_STATE_SLOT_STRIDE: usize = 0x18000;
pub(super) const SKSM_STATE_SLOT_STRIDE_HAL400: usize = 0x24000;
pub(super) const CL_COMPUTE_TICKS_OFF: usize = 0x7ec;
pub(super) const fn sksm_state_slot_stride(is_hal400: bool) -> usize {
    if is_hal400 { SKSM_STATE_SLOT_STRIDE_HAL400 } else { SKSM_STATE_SLOT_STRIDE }
}
pub(super) const fn sksm_state_pages(_is_m5: bool, clusters: u32) -> (usize, usize, usize) {
    let n = if clusters >= 4 { clusters as usize } else { 2 };
    let aux = (0x20 + 0x40 * n + 63) & !63;
    let stream = aux + ((0x2e0 * (n + 1) + 63) & !63);
    let extent = stream + 0x680 * n + 0x800;
    let status = (extent + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
    (status, status + PAGE_SIZE, status + 2 * PAGE_SIZE)
}
pub(super) const fn sksm_state_pages_for(
    is_m5: bool, is_hal400: bool, clusters: u32,
) -> (usize, usize, usize) {
    if is_hal400 {
        (0xc000, 0x10000, 0x14000)
    } else {
        sksm_state_pages(is_m5, clusters)
    }
}

const _: () = {
    assert!(matches!(sksm_state_pages(true, 2), (0x4000, 0x8000, 0xc000)));
    assert!(matches!(sksm_state_pages(true, 4), (0x4000, 0x8000, 0xc000)));
    assert!(matches!(sksm_state_pages(true, 8), (0x8000, 0xc000, 0x10000)));
    assert!(matches!(sksm_state_pages(false, 1), (0x4000, 0x8000, 0xc000)));
    assert!(sksm_state_pages(true, 8).2 + 0x8000 <= SKSM_STATE_SLOT_STRIDE);
    assert!(
        sksm_state_pages_for(true, true, 2).2 + hal400::AUX_FB_BYTES
            <= SKSM_STATE_SLOT_STRIDE_HAL400
    );
    assert!(
        0x0008_0000 + (sksm_render_slots(true) as u64) * (SKSM_STATE_SLOT_STRIDE_HAL400 as u64)
            <= 0x0098_0000
    );
    assert!(
        0x0098_0000
            + (sksm_render_slots(true) as u64) * DEFAULT_RECORD_STRIDE
            + TpcGeometry::default_for(true).bytes(true)
            <= 0x01c0_0000
    );
};
pub(super) const SKSM_PB_AUX_BYTES: usize = 0x18000;
pub(super) const SKSM_PB_CLUSTER_AFFINITY_OFF: usize = 0x10;
pub(super) const SKSM_GRAPH_CURSORS_OFF: usize = 0x8000;
pub(super) const SKSM_GRAPH_ITEMS_OFF: usize = 0x4000;
pub(super) const SKSM_SUPPORT_STAMP_OFF: usize = 0x300;
pub(super) const M5_USAGE_BYTES: usize = 64;
pub(super) const M5_USAGE_BASE: usize = PAGE_SIZE / 2;
const _: () = {
    assert!(SKSM_SUPPORT_STAMP_OFF + 64 <= M5_USAGE_BASE);
    assert!(M5_USAGE_BASE + SKSM_RENDER_SLOTS_MAX * 2 * M5_USAGE_BYTES <= PAGE_SIZE);
};

pub(super) fn m5_render_usage(support: u64, slot: usize) -> (usize, [u64; 2]) {
    let offset = M5_USAGE_BASE + slot * 2 * M5_USAGE_BYTES;
    let ta = support + offset as u64;
    (offset, [ta, ta + M5_USAGE_BYTES as u64])
}

pub(super) const M5_RENDER_CTRL_END: u64 = 0x81_0000_0000 + 32 * 0x0800_0000;

pub(crate) fn m5_render_pool_fits(geometry: &PoolGeometry) -> Result {
    if geometry.backing_bytes()? as u64
        > crate::target::M5_POOL_ARENA.end - crate::target::M5_POOL_ARENA.start
    {
        return Err(ENOMEM);
    }
    Ok(())
}

const _: () = {
    assert!(crate::target::M5_DEFAULT_POOLS >= M5_RENDER_CTRL_END);
    assert!(crate::target::M5_POOL_ARENA.start == crate::target::M5_POOL_ARENA_START);
    assert!(crate::target::M5_POOL_ARENA.end == M5_CANONICAL_RESV_END);
    assert!(crate::target::M5_POOL_ARENA.start < crate::target::M5_POOL_ARENA.end);
    let max = SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J716C, false, 0, DEFAULT_POOL_BLOCKS);
    let pro = SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J714, false, 0, DEFAULT_POOL_BLOCKS);
    let ultra =
        SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J775D, false, 0, DEFAULT_POOL_BLOCKS);
    let air = SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J813, false, 0, DEFAULT_POOL_BLOCKS);
    let mbp = SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J704, false, 0, DEFAULT_POOL_BLOCKS);
    assert!(max.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
    assert!(pro.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
    assert!(ultra.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
    assert!(air.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
    assert!(mbp.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
};

/// How G17P queues with two render pairs place and order their renders (debugfs `cached_pool`),
/// so that a trial shows the second pair takes renders, why a render went where it did, and
/// what the pairs wait on each other for. A wait counts only when the kick it names has not yet
/// retired: one on finished work is not emitted at all.
pub(crate) struct G17pPairStats {
    pub(crate) kicks: [AtomicU64; RENDER_PAIRS_MAX],
    pub(crate) spread: AtomicU64,
    pub(crate) place_overlap: AtomicU64,
    pub(crate) place_prefix: AtomicU64,
    pub(crate) place_load: AtomicU64,
    pub(crate) ta_waits: AtomicU64,
    pub(crate) ta_prefix: AtomicU64,
    pub(crate) ta_overlap: AtomicU64,
    pub(crate) ta_partial: AtomicU64,
    pub(crate) prefix_none: AtomicU64,
    pub(crate) prefix_ta_prev: AtomicU64,
    pub(crate) prefix_ta_exact: AtomicU64,
    pub(crate) prefix_frag_prev: AtomicU64,
    pub(crate) prefix_frag_exact: AtomicU64,
    pub(crate) siblings: AtomicU64,
    pub(crate) sibling_light: AtomicU64,
    pub(crate) sibling_no_room: AtomicU64,
    pub(crate) sibling_dropped: AtomicU64,
    pub(crate) sibling_unused: AtomicU64,
    pub(crate) sibling_no_demand: AtomicU64,
}

pub(crate) static G17P_PAIR_STATS: G17pPairStats = G17pPairStats {
    kicks: [const { AtomicU64::new(0) }; RENDER_PAIRS_MAX],
    spread: AtomicU64::new(0),
    place_overlap: AtomicU64::new(0),
    place_prefix: AtomicU64::new(0),
    place_load: AtomicU64::new(0),
    ta_waits: AtomicU64::new(0),
    ta_prefix: AtomicU64::new(0),
    ta_overlap: AtomicU64::new(0),
    ta_partial: AtomicU64::new(0),
    prefix_none: AtomicU64::new(0),
    prefix_ta_prev: AtomicU64::new(0),
    prefix_ta_exact: AtomicU64::new(0),
    prefix_frag_prev: AtomicU64::new(0),
    prefix_frag_exact: AtomicU64::new(0),
    siblings: AtomicU64::new(0),
    sibling_light: AtomicU64::new(0),
    sibling_no_room: AtomicU64::new(0),
    sibling_dropped: AtomicU64::new(0),
    sibling_unused: AtomicU64::new(0),
    sibling_no_demand: AtomicU64::new(0),
};

pub(super) fn bump(a: &AtomicU64) { a.fetch_add(1, Ordering::Relaxed); }

impl G17pPairStats {
    pub(crate) fn rows(&self) -> [(&'static str, u64); 21] {
        let ld = |a: &AtomicU64| a.load(Ordering::Relaxed);
        [
            ("render_pair0_kicks", ld(&self.kicks[0])), ("render_pair1_kicks", ld(&self.kicks[1])),
            ("render_pair_spread", ld(&self.spread)),
            ("render_pair_place_overlap", ld(&self.place_overlap)),
            ("render_pair_place_prefix", ld(&self.place_prefix)),
            ("render_pair_place_load", ld(&self.place_load)),
            ("render_pair_ta_waits", ld(&self.ta_waits)),
            ("render_pair_ta_prefix", ld(&self.ta_prefix)),
            ("render_pair_ta_overlap", ld(&self.ta_overlap)),
            ("render_pair_ta_partial", ld(&self.ta_partial)),
            ("render_prefix_none", ld(&self.prefix_none)),
            ("render_prefix_ta_prev", ld(&self.prefix_ta_prev)),
            ("render_prefix_ta_exact", ld(&self.prefix_ta_exact)),
            ("render_prefix_frag_prev", ld(&self.prefix_frag_prev)),
            ("render_prefix_frag_exact", ld(&self.prefix_frag_exact)),
            ("render_pair_siblings", ld(&self.siblings)),
            ("render_pair_sibling_light", ld(&self.sibling_light)),
            ("render_pair_sibling_no_room", ld(&self.sibling_no_room)),
            ("render_pair_sibling_dropped", ld(&self.sibling_dropped)),
            ("render_pair_sibling_unused", ld(&self.sibling_unused)),
            ("render_pair_sibling_no_demand", ld(&self.sibling_no_demand)),
        ]
    }

    pub(super) fn note_kick(&self, pair: usize) {
        if let Some(n) = self.kicks.get(pair) { bump(n); }
    }

    pub(super) fn note_prefix(&self, cmd: &DecodedCmd) {
        let r = &cmd.render;
        let kind = |back: u64, prev: &AtomicU64, exact: &AtomicU64| match back {
            0 => {}
            b if b == 1 || b >= cmd.rseq => bump(prev),
            _ => bump(exact),
        };
        if r.ta_prior_render == 0 && r.frag_prior_render == 0 { bump(&self.prefix_none); }
        kind(r.ta_prior_render, &self.prefix_ta_prev, &self.prefix_ta_exact);
        kind(r.frag_prior_render, &self.prefix_frag_prev, &self.prefix_frag_exact);
    }
}

/// How long a G17P second render pair may sit idle before it is given back, with its render pool.
pub(crate) const G17P_SIBLING_IDLE_NS: u64 = 250_000_000;

/// What a render of a G17P queue with two render pairs waits for on the other pair.
#[derive(Clone, Copy, Default)]
pub(super) struct G17pCrossPair {
    pub(super) ta_fs: [Option<(u32, u64)>; 2],
    pub(super) other_stamp: Option<u64>,
}

/// Of two render prefixes counted back from the render with sequence `rseq` (0 none, a count past
/// the start of the queue every earlier render), the one that names more renders.
pub(crate) fn wider_prefix(a: u64, b: u64, rseq: u64) -> u64 {
    match (a, b) {
        (0, x) | (x, 0) => x,
        (a, _) if a >= rseq => a,
        (_, b) if b >= rseq => b,
        (a, b) => a.min(b),
    }
}

/// The waits of `cmd` on `other_pair` ([`G17pCrossPair`]). Combines explicit tiling/fragment
/// prefixes (keeping partial renders ordered behind `frag_prior_render` on the TA kick) with live
/// attachment-overlap / omitted-attachment safety via [`hal200_fragment_wait`], and returns the
/// latest depended-on stamp on `other_pair` for restart-replay producer tracking.
pub(super) fn g17p_other_newest_stamp(
    q: &Queue, g: &QueueInner, other_pair: usize, other_retired: u64,
) -> Option<u64> {
    g.render_log.newest_live(other_pair, other_retired).map(|m| m.stamp).or_else(|| {
        let st = if other_pair == 0 {
            q.render_stamp_slot.current_stamp()
        } else {
            g.render_sibling.as_ref()?.slot.current_stamp()
        };
        (st > other_retired).then_some(st)
    })
}

#[allow(clippy::too_many_arguments)]
pub(super) fn g17p_cross_pair_prefix(
    render_log: &RenderLog, last: Option<(u32, u64)>,
    other_newest_stamp: impl FnOnce() -> Option<u64>,
    rseq: u64, back: u64, other_pair: usize, other_retired: u64, is_replay: bool,
) -> Option<((u32, u64), Option<u64>)> {
    let prior = rseq.saturating_sub(1);
    if back == 0 || prior == 0 { return None; }
    let target = if back >= rseq { prior } else { rseq - back };
    if target == 0 { return None; }
    match render_log.through(target, other_pair) {
        Through::At(m) if m.stamp <= other_retired => None,
        Through::At(m) => fs_kick_through(last, Through::At(m)).map(|k| (k, Some(m.stamp))),
        Through::Newest if is_replay => None,
        Through::Newest => last.map(|k| (k, other_newest_stamp())),
        Through::Nothing => None,
    }
}

#[allow(clippy::too_many_arguments)]
pub(super) fn g17p_fallback_cross_wait(
    render_log: &RenderLog, last: Option<(u32, u64)>,
    other_newest_stamp: impl FnOnce() -> Option<u64>,
    rseq: u64, other_pair: usize, other_busy: bool, other_retired: u64, is_replay: bool,
) -> (Option<(u32, u64)>, Option<u64>) {
    let prior = rseq.saturating_sub(1);
    if !other_busy || prior == 0 {
        return (None, None);
    }
    if is_replay {
        match render_log.through(prior, other_pair) {
            Through::At(m) if m.stamp > other_retired => {
                let kick = fs_kick_through(last, Through::At(m));
                (kick, kick.map(|_| m.stamp))
            }
            _ => (None, None),
        }
    } else {
        (last, last.and_then(|_| other_newest_stamp()))
    }
}

#[allow(clippy::too_many_arguments)]
pub(super) fn g17p_cross_pair_overlap(
    render_log: &RenderLog,
    other_live: Option<&[Option<LiveRender>]>,
    last: Option<(u32, u64)>,
    other_newest_stamp: impl FnOnce() -> Option<u64>,
    rseq: u64,
    other_pair: usize,
    other_busy: bool,
    other_retired: u64,
    live_forgotten: u64,
    is_replay: bool,
    fp: &Footprint,
) -> (Option<(u32, u64)>, Option<u64>) {
    let prior = rseq.saturating_sub(1);
    if !other_busy || prior == 0 {
        return (None, None);
    }
    if other_retired < live_forgotten {
        return g17p_fallback_cross_wait(
            render_log, last, other_newest_stamp, rseq, other_pair, other_busy, other_retired,
            is_replay,
        );
    }
    let Some(other_live) = other_live else {
        return (None, None);
    };
    match hal200_fragment_wait(other_live, other_retired, 0, prior, fp) {
        Some((kick, stamp)) => (Some(kick), Some(stamp)),
        None => (None, None),
    }
}

#[allow(clippy::too_many_arguments)]
pub(super) fn g17p_cross_pair_waits(
    q: &Queue, g: &QueueInner, cmd: &DecodedCmd, other_pair: usize, other_busy: bool,
    other_retired: u64, is_replay: bool, fp: &Footprint,
) -> G17pCrossPair {
    let mut w = G17pCrossPair::default();
    let prior = cmd.rseq.saturating_sub(1);
    if !other_busy || prior == 0 { return w; }
    let last = g.last_fs_kick[other_pair];
    let through = |back: u64| {
        g17p_cross_pair_prefix(
            &g.render_log, last, || g17p_other_newest_stamp(q, g, other_pair, other_retired),
            cmd.rseq, back, other_pair, other_retired, is_replay,
        )
    };
    let mut note_stamp = |st: Option<u64>| {
        if let Some(st) = st {
            w.other_stamp = Some(w.other_stamp.map_or(st, |cur| cur.max(st)));
        }
    };
    let ta_only = through(cmd.render.ta_prior_render);
    let ta_pref = through(wider_prefix(
        cmd.render.ta_prior_render, cmd.render.frag_prior_render, cmd.rseq,
    ));
    if let Some((kick, st)) = ta_pref {
        w.ta_fs[0] = Some(kick);
        note_stamp(st);
    }
    let partial = w.ta_fs[0].is_some() && ta_only.is_none();
    let other_live = g.render_live.as_ref().and_then(|live| {
        let per_pair = live.len().checked_div(q.render_pairs).filter(|&n| n != 0)?;
        live.get(other_pair * per_pair..(other_pair + 1) * per_pair)
    });
    let (ov_kick, ov_stamp) = g17p_cross_pair_overlap(
        &g.render_log,
        other_live,
        last,
        || g17p_other_newest_stamp(q, g, other_pair, other_retired),
        cmd.rseq,
        other_pair,
        other_busy,
        other_retired,
        g.render_live_forgotten[other_pair],
        is_replay,
        fp,
    );
    if let Some(kick) = ov_kick {
        w.ta_fs[1] = Some(kick);
        note_stamp(ov_stamp);
    }
    let s = &G17P_PAIR_STATS;
    if w.ta_fs[0].is_some() { bump(&s.ta_prefix); }
    if partial { bump(&s.ta_partial); }
    if w.ta_fs[1].is_some() { bump(&s.ta_overlap); }
    if w.ta_fs.iter().any(Option::is_some) { bump(&s.ta_waits); }
    w
}

pub(super) fn render_wait_on_compute_class(is_m5: bool) -> u64 {
    if is_m5 && !crate::chip::m5_board().g17d_forms { 1 } else { 2 }
}

pub(super) struct GrownPool {
    pub(super) obj: GrownObj,
    pub(super) blocks: usize,
    /// Free-list generation this pool was installed or last used under.
    pub(super) fl_gen: u64,
    /// When a kick last needed a pool of this size, see [`pool_needed_ns`].
    pub(super) needed_ns: u64,
}

impl GrownPool {
    pub(super) fn new(obj: GrownObj, blocks: usize, fl_gen: u64) -> Self {
        Self { obj, blocks, fl_gen, needed_ns: shim::coarse_now_ns() }
    }
    pub(super) fn note_need(&mut self, blocks: usize) {
        self.needed_ns =
            pool_needed_ns(self.needed_ns, self.blocks, blocks, shim::coarse_now_ns());
    }
}

#[inline]
pub(super) fn pages_span(pages: &[u64]) -> u64 { (pages.len() as u64) * (PAGE_SIZE as u64) }
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum ClientPerm {
    None,
    Rw,
    Ro,
    FwRw,
    PoolSplit,
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum LowerMap {
    None,
    SharedRw,
    PoolSplit,
}

#[derive(Copy, Clone)]
pub(crate) struct GraphMap<O> {
    pub(crate) obj: O,
    pub(super) m5: ClientPerm,
    pub(super) g17p: ClientPerm,
    pub(crate) lower: bool,
    pub(crate) bulk: bool,
}

impl<O: Copy> GraphMap<O> {
    pub(super) const fn retained(obj: O, m5: ClientPerm, g17p: ClientPerm, lower: bool) -> Self {
        Self { obj, m5, g17p, lower, bulk: false }
    }
    pub(super) const fn bulk(obj: O, m5: ClientPerm, g17p: ClientPerm, lower: bool) -> Self {
        Self { obj, m5, g17p, lower, bulk: true }
    }
    #[inline]
    pub(crate) const fn perm(&self, is_m5: bool) -> ClientPerm {
        if is_m5 { self.m5 } else { self.g17p }
    }
    #[inline]
    pub(crate) const fn lower_map(&self, is_m5: bool, need_lower: bool) -> LowerMap {
        if !need_lower {
            LowerMap::None
        } else if matches!(self.perm(is_m5), ClientPerm::PoolSplit) {
            LowerMap::PoolSplit
        } else {
            LowerMap::SharedRw
        }
    }
}

pub(super) fn table_ranges<O: Copy, const N: usize>(
    maps: &[GraphMap<O>; N], is_m5: bool, lower: bool, range: impl Fn(O) -> (u64, u64),
) -> [(u64, u64); N] {
    let mut out = [(0u64, 0u64); N];
    for (r, m) in out.iter_mut().zip(maps.iter()) {
        let used = if lower { m.lower } else { m.perm(is_m5) != ClientPerm::None };
        if used {
            *r = range(m.obj);
        }
    }
    out
}

pub(super) fn bulk_only<O: Copy, const N: usize>(
    maps: &[GraphMap<O>; N], mut ranges: [(u64, u64); N],
) -> [(u64, u64); N] {
    for (r, m) in ranges.iter_mut().zip(maps.iter()) {
        if !m.bulk {
            *r = (0, 0);
        }
    }
    ranges
}

pub(super) enum MapPages<'a> {
    None,
    Pages(&'a [u64]),
    SplitCachedTail { pages: &'a [u64], table_bytes: usize },
    Blocks { pages: &'a [u64], n: usize, blk: usize, stride: u64 },
}

pub(super) fn map_pages_at(
    vm: Option<&Vm>, fw: &Firmware, gva: u64, pages: &[u64], perm: ClientPerm, lower: LowerMap,
) -> Result {
    match perm {
        ClientPerm::None => {}
        ClientPerm::Rw => vm.ok_or(EINVAL)?.map_internal_pages(gva, pages)?,
        ClientPerm::Ro => vm.ok_or(EINVAL)?.map_internal_ro_pages(gva, pages)?,
        ClientPerm::FwRw => vm.ok_or(EINVAL)?.map_internal_fw_pages(gva, pages)?,
        ClientPerm::PoolSplit => return Err(EINVAL),
    }
    match lower {
        LowerMap::None => {}
        LowerMap::SharedRw => fw.map_lower_pages(gva, pages)?,
        LowerMap::PoolSplit => return Err(EINVAL),
    }
    Ok(())
}

pub(super) fn map_graph_range(
    vm: Option<&Vm>, fw: &Firmware, (gva, bytes): (u64, u64), perm: ClientPerm, lower: LowerMap,
    src: MapPages<'_>,
) -> Result {
    if perm == ClientPerm::None && lower == LowerMap::None { return Ok(()); }
    match src {
        MapPages::None => Ok(()),
        MapPages::Pages(pages) => {
            if pages.is_empty() || pages_span(pages) > bytes { return Err(EINVAL); }
            map_pages_at(vm, fw, gva, pages, perm, lower)
        }
        MapPages::SplitCachedTail { pages, table_bytes } => {
            if pages.is_empty() || pages_span(pages) > bytes { return Err(EINVAL); }
            if !matches!(perm, ClientPerm::None | ClientPerm::PoolSplit)
                || !matches!(lower, LowerMap::None | LowerMap::PoolSplit)
            {
                return Err(EINVAL);
            }
            if perm == ClientPerm::PoolSplit {
                vm.ok_or(EINVAL)?.map_internal_split_pool_pages(gva, pages, table_bytes)?;
            }
            if lower == LowerMap::PoolSplit {
                fw.map_lower_split_pool_pages(gva, pages, table_bytes)?;
            }
            Ok(())
        }
        MapPages::Blocks { pages, n, blk, stride } => {
            let span = (n as u64).checked_sub(1)
                .and_then(|k| k.checked_mul(stride)).and_then(|s| s.checked_add(blk as u64))
                .ok_or(EINVAL)?;
            if span > bytes || blk == 0 || blk % PAGE_SIZE != 0 || (blk as u64) > stride {
                return Err(EINVAL);
            }
            let per_blk = blk / PAGE_SIZE;
            let pages = pages.get(..n.checked_mul(per_blk).ok_or(EINVAL)?).ok_or(EINVAL)?;
            for (i, blk_pages) in pages.chunks(per_blk).enumerate() {
                map_pages_at(vm, fw, gva + (i as u64) * stride, blk_pages, perm, lower)?;
            }
            Ok(())
        }
    }
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum CompObj {
    KickRing,
    Descriptors,
    Preempt,
    Usage,
    Operand,
    Pool,
}

pub(crate) const SKSM_COMPUTE_MAPS: [GraphMap<CompObj>; 6] = [
    GraphMap::retained(CompObj::KickRing, ClientPerm::None, ClientPerm::Ro, false),
    GraphMap::retained(CompObj::Descriptors, ClientPerm::None, ClientPerm::Ro, false),
    GraphMap::retained(CompObj::Preempt, ClientPerm::Rw, ClientPerm::FwRw, false),
    GraphMap::retained(CompObj::Usage, ClientPerm::Rw, ClientPerm::FwRw, false),
    GraphMap::retained(CompObj::Operand, ClientPerm::Rw, ClientPerm::FwRw, false),
    GraphMap::bulk(CompObj::Pool, ClientPerm::PoolSplit, ClientPerm::PoolSplit, true),
];

#[derive(Copy, Clone)]
pub(crate) struct SksmComputeLayout {
    pub(super) is_m5: bool,
    pub(super) is_v26b123: bool,
    pub(super) is_hal400: bool,
    pub(super) clusters: u32,
    pub(super) ctrl_base: u64,
    pub(super) user_base: u64,
    pub(super) pool: SksmPoolLayout,
}

impl SksmComputeLayout {
    pub(super) fn bases(is_m5: bool, is_v26b123: bool, clusters: u32, qid: u32) -> (u64, u64, u64) {
        let slot = u64::from(qid) & 31;
        if is_m5 {
            (
                0x80_0400_0000 + slot * 0x0400_0000, 0x11_0400_0000 + slot * 0x0400_0000,
                crate::target::M5_DEFAULT_POOLS + slot * crate::target::M5_DEFAULT_POOL_SLOT,
            )
        } else {
            let b = 0x70_0400_0000 + slot * 0x0200_0000;
            let pool_off = if is_v26b123 && clusters >= 4 { 0x0030_0000 } else { 0x0020_0000 };
            (b, b + 0x0010_0000, b + pool_off)
        }
    }
    pub(crate) fn new_for_spec(
        is_m5: bool, is_v26b123: bool, is_hal400: bool, clusters: u32, uscs: u32, dir_lanes: u32,
        qid: u32,
    ) -> Result<Self> {
        let (ctrl_base, user_base, pool_base) = Self::bases(is_m5, is_v26b123, clusters, qid);
        let pool = if is_hal400 {
            SksmPoolLayout::g18_with_blocks(
                false, pool_base, hal400::DEFAULT_COMPUTE_BLOCKS, uscs, dir_lanes,
            )?
        } else {
            SksmPoolLayout::new(is_m5, false, pool_base)
        };
        Ok(Self { is_m5, is_v26b123, is_hal400, clusters, ctrl_base, user_base, pool })
    }
    #[inline]
    pub(super) fn desc_slots(&self) -> usize { SKSM_COMP_DESC_SLOTS }
    #[inline]
    pub(super) fn operand_bytes(&self) -> u64 {
        if self.is_m5 {
            crate::chip::m5_board().operand.size
        } else if self.is_v26b123 && self.clusters >= 4 {
            0x80000
        } else if self.is_v26b123 { 0x44000 } else { 0x14000 }
    }
    #[inline]
    pub(crate) fn pool(&self) -> SksmPoolLayout { self.pool }
    pub(crate) fn range(&self, obj: CompObj) -> (u64, u64) {
        match obj {
            CompObj::KickRing => (self.ctrl_base, 0x20000),
            CompObj::Descriptors => (
                self.ctrl_base + 0x0004_0000, (self.desc_slots() * SKSM_COMP_DESC_STRIDE) as u64,
            ),
            CompObj::Preempt => (
                self.user_base + 0x0008_0000, if self.is_hal400 { 0xc000 } else { 0x4000 },
            ),
            CompObj::Usage => (self.user_base + 0x0009_0000, PAGE_SIZE as u64),
            CompObj::Operand => (self.user_base + 0x000a_0000, self.operand_bytes()),
            CompObj::Pool => { let p = self.pool(); (p.gva, p.total as u64) }
        }
    }
    pub(crate) fn client_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        table_ranges(&SKSM_COMPUTE_MAPS, self.is_m5, false, |o| self.range(o))
    }
    pub(crate) fn pinned_bytes(&self) -> usize { self.pool().total }
    pub(crate) fn lower_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        table_ranges(&SKSM_COMPUTE_MAPS, self.is_m5, true, |o| self.range(o))
    }
    pub(crate) fn bulk_client_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        bulk_only(&SKSM_COMPUTE_MAPS, self.client_ranges())
    }
    pub(crate) fn bulk_lower_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        bulk_only(&SKSM_COMPUTE_MAPS, self.lower_ranges())
    }
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum RendObj {
    TaKickRing,
    FsKickRing,
    Descriptors,
    State,
    PbPageList,
    Metrics,
    PbScratch,
    PbDiscard,
    Tvb,
    TargetRec,
    Tpc,
    Pool,
}

pub(crate) const SKSM_RENDER_MAPS: [GraphMap<RendObj>; 12] = [
    GraphMap::retained(RendObj::TaKickRing, ClientPerm::Ro, ClientPerm::Ro, false),
    GraphMap::retained(RendObj::FsKickRing, ClientPerm::Ro, ClientPerm::Ro, false),
    GraphMap::retained(RendObj::Descriptors, ClientPerm::Ro, ClientPerm::Ro, false),
    GraphMap::bulk(RendObj::State, ClientPerm::Rw, ClientPerm::Rw, false),
    GraphMap::retained(RendObj::PbPageList, ClientPerm::Rw, ClientPerm::Rw, true),
    GraphMap::retained(RendObj::Metrics, ClientPerm::Rw, ClientPerm::Rw, false),
    GraphMap::bulk(RendObj::PbScratch, ClientPerm::Rw, ClientPerm::Rw, true),
    GraphMap::bulk(RendObj::PbDiscard, ClientPerm::Rw, ClientPerm::Rw, true),
    GraphMap::bulk(RendObj::Tvb, ClientPerm::Rw, ClientPerm::Rw, true),
    GraphMap::bulk(RendObj::TargetRec, ClientPerm::Rw, ClientPerm::Rw, false),
    GraphMap::bulk(RendObj::Tpc, ClientPerm::Rw, ClientPerm::Rw, true),
    GraphMap::bulk(RendObj::Pool, ClientPerm::PoolSplit, ClientPerm::PoolSplit, true),
];

pub(crate) const SKSM_RENDER_COMPACT_BASE: u64 = 0x10_0200_0000;
pub(crate) const fn sksm_render_compact_slice(is_m5: bool, g17p_compact: bool) -> u64 {
    if !is_m5 {
        0x0200_0000
    } else if g17p_compact {
        0x0360_0000
    } else {
        0x0400_0000
    }
}
const _: () = assert!(
    SKSM_RENDER_COMPACT_BASE + 32 * sksm_render_compact_slice(true, false)
        == target_arena_start(true, false)
        && SKSM_RENDER_COMPACT_BASE + 32 * sksm_render_compact_slice(true, true)
            == target_arena_start(true, true)
        && SKSM_RENDER_COMPACT_BASE + 32 * sksm_render_compact_slice(false, true)
            == target_arena_start(false, true)
        && target_arena_start(true, true) < target_arena_end(true, true)
);
const _: () = assert!(crate::fw::SKSM_RENDER_GRAPH_SLOTS == 32);
const _: () = assert!(
    0x01c0_0000 + (cmd::M5_TVB_BLOCKS as u64 - 1) * 0x88000 + 0x80000
        <= sksm_render_compact_slice(true, false)
        && 0x01c0_0000 + (cmd::M5_TVB_BLOCKS as u64 - 1) * 0x88000 + 0x80000
            <= sksm_render_compact_slice(true, true)
        && cmd::M5_TVB_BLOCKS <= 48
        && cmd::G17P_TVB_BLOCKS <= 48
);

pub(super) const G17P_MESH_TVB_BLOCKS: usize = cmd::G17P_PB_NORMAL_BLOCKS;
pub(super) const TVB_EXTENSION_BLOCKS: usize = 64;
pub(super) const TVB_GROWTH_RETRY: Delta = Delta::from_secs(1);
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum TvbStep {
    Hold,
    Defer,
    Grow { idle: bool },
}

pub(crate) const fn tvb_step(
    blocks: usize, required: usize, idle: bool, deferred: bool, admitted: bool,
) -> TvbStep {
    if blocks >= required || (!idle && deferred) {
        TvbStep::Hold
    } else if !idle && !admitted { TvbStep::Defer } else {
        TvbStep::Grow { idle }
    }
}

pub(crate) const fn g17p_tvb_auto_target(
    used_pages: usize, current: usize, max_blocks: usize,
) -> Option<usize> {
    const PAGES: usize = cmd::G17P_PB_BLOCK_PAGES;
    if current >= max_blocks { return None; }
    let need = used_pages.saturating_mul(2).div_ceil(PAGES);
    let need = if need > max_blocks { max_blocks } else { need };
    if need <= current { return None; }
    let target = used_pages.saturating_mul(3).div_ceil(PAGES);
    Some(if target > max_blocks { max_blocks } else { target })
}

/// The share of the device's grown-target arena (`Firmware::alloc_target_va`, one arena for
/// every client) automatic heap growth leaves free, for other clients' heaps and grown targets:
/// a quarter. It is checked before the growth allocates, so clients growing at the same time
/// can each pass it; firmware grow requests and mesh growth are not limited by it.
pub(super) const G17P_TVB_ARENA_RESERVE_DIV: u64 = 4;

/// Measured G17P TVB usage in blocks (`ceil(used_pages / 4)`), clamped to the heap's live
/// capacity `current_blocks` (firmware cannot allocate more pages than the heap holds).
pub(crate) const fn g17p_tvb_used_blocks(used_pages: usize, current_blocks: usize) -> usize {
    let used = used_pages.div_ceil(cmd::G17P_PB_BLOCK_PAGES);
    if used > current_blocks { current_blocks } else { used }
}

/// Upper bound on synchronous G17P TVB presizing inside `presize_new_render_sibling` (on the
/// KICK path). At `G17P_TVB_BLOCKS = 32` and `TVB_EXTENSION_BLOCKS = 64`, adding at most
/// `512 - 32 = 480` blocks caps worst-case single-KICK presize work to 60 MiB backing / 75 MiB
/// VA across at most 8 chunks (8 `sync_and_tlbi_fw` calls); any further growth up to
/// `fair_share` happens incrementally via Pair 1's own `prepare_tvb_unlocked`.
pub(crate) const G17P_SIBLING_PRESIZE_MAX_BLOCKS: usize = 512;

/// Minimum heap divisor for G17P fair-share TVB capping: reserve half the arena for a sibling
/// only when a dual-pair queue holds, has claimed, or recently demanded (`join == None`) a
/// second pair, so serialized single-pair streams keep full arena headroom.
pub(crate) const fn g17p_tvb_min_heaps(
    render_pairs: usize, has_sibling: bool, sibling_claimed: bool, indep_demand_recent: bool,
) -> usize {
    if render_pairs > 1 && (has_sibling || sibling_claimed || indep_demand_recent) { 2 } else { 1 }
}

/// Fair-share automatic G17P TVB cap across `competing_heaps` grown/growing render graphs (at
/// least `min_heaps`). Moving blocks between `free_bytes` and `grown_blocks * stride` leaves
/// `(free_bytes + grown_bytes) - reserve` invariant across live grow/shrink transitions;
/// quarantined graphs have already left `grown_blocks` while still occupying `sksm_target_arena`,
/// which conservatively lowers the share until quarantine drains.
pub(crate) const fn g17p_tvb_fair_share(
    base_blocks: usize, arena_bytes: u64, free_bytes: u64, stride: u64,
    grown_blocks: usize, competing_heaps: usize, min_heaps: usize,
) -> usize {
    if stride == 0 { return usize::MAX; }
    let reserve = arena_bytes / G17P_TVB_ARENA_RESERVE_DIV;
    let heaps = if competing_heaps > min_heaps { competing_heaps } else { min_heaps };
    let heaps = if heaps == 0 { 1 } else { heaps } as u64;
    let grown_bytes = (grown_blocks as u64).saturating_mul(stride);
    let pool_bytes = free_bytes.saturating_add(grown_bytes).saturating_sub(reserve);
    let share = pool_bytes / stride / heaps;
    if share > usize::MAX as u64 {
        usize::MAX
    } else {
        base_blocks.saturating_add(share as usize)
    }
}

/// `target` of an automatic G17P heap growth from `blocks`, cut to chunk-usable free space above
/// the arena reserve (`min(free_bytes - reserve, chunk_free_bytes)`) and to `fair_share` across
/// grown/growing render graphs (matching `drm/asahi` `growth_target`). `G17P_MESH_TVB_BLOCKS`
/// and firmware `reply_tvb` grow requests are not capped here.
#[allow(clippy::too_many_arguments)]
pub(crate) const fn g17p_tvb_host_room(
    target: usize, blocks: usize, base_blocks: usize, arena_bytes: u64,
    free_bytes: u64, chunk_free_bytes: u64, stride: u64,
    grown_blocks: usize, competing_heaps: usize, min_heaps: usize,
) -> usize {
    if target <= blocks || stride == 0 { return target; }
    let reserve = arena_bytes / G17P_TVB_ARENA_RESERVE_DIV;
    let above_reserve = free_bytes.saturating_sub(reserve);
    let usable = if above_reserve < chunk_free_bytes { above_reserve } else { chunk_free_bytes };
    let room = usable / stride;
    let phys = if room > usize::MAX as u64 {
        usize::MAX
    } else {
        blocks.saturating_add(room as usize)
    };
    let fair = g17p_tvb_fair_share(
        base_blocks, arena_bytes, free_bytes, stride, grown_blocks, competing_heaps, min_heaps,
    );
    let cap = if phys < fair { phys } else { fair };
    let capped = if target < cap { target } else { cap };
    if capped < blocks { blocks } else { capped }
}

/// Target TVB block count for a newly claimed G17P sibling pair when Pair 0 has `pair0_blocks`
/// (base `base_blocks`, measured peak `pair0_peak_blocks <= pair0_blocks`).
///
/// - If Pair 0 has not grown (`pair0_blocks <= base_blocks`), returns `Some(base_blocks)`.
/// - Otherwise, verifies that Pair 1's `fair_share` and chunk-usable room above the reserve can
///   support Pair 1 growing to at least `min_healthy = min(floor(4 * est_peak / 3) + 1, pair0_blocks)`
///   (leaving > 25% headroom clear of [`g17p_sibling_tvb_starved`], preventing spawn/drop loops).
/// - Bounds the synchronous KICK-path presize to `min(max(2 * est_peak, base_blocks + 1),
///   pair0_blocks, fair_share, G17P_SIBLING_PRESIZE_MAX_BLOCKS)` so a single KICK allocates at
///   most 60 MiB / 8 chunks, while Pair 1's own automatic growth covers any larger working set
///   incrementally up to `fair_share`.
#[allow(clippy::too_many_arguments)]
pub(crate) const fn g17p_sibling_tvb_target(
    pair0_blocks: usize, pair0_peak_blocks: usize, base_blocks: usize,
    arena_bytes: u64, free_bytes: u64, chunk_free_bytes: u64, stride: u64,
    grown_blocks: usize, next_heaps: usize, min_heaps: usize,
) -> Option<usize> {
    if pair0_blocks <= base_blocks {
        return Some(base_blocks);
    }
    let fair = g17p_tvb_fair_share(
        base_blocks, arena_bytes, free_bytes, stride, grown_blocks, next_heaps, min_heaps,
    );
    let est_peak = if pair0_peak_blocks > 0 {
        if pair0_peak_blocks < pair0_blocks { pair0_peak_blocks } else { pair0_blocks }
    } else {
        pair0_blocks.div_ceil(3)
    };
    let healthy_ceiling = (est_peak.saturating_mul(4) / 3).saturating_add(1);
    let min_healthy = if healthy_ceiling < pair0_blocks { healthy_ceiling } else { pair0_blocks };
    if fair <= base_blocks || fair < min_healthy {
        return None;
    }
    let two_x = est_peak.saturating_mul(2);
    let min_grow = base_blocks.saturating_add(1);
    let need = if two_x > min_grow { two_x } else { min_grow };
    let cap_p0 = if need < pair0_blocks { need } else { pair0_blocks };
    let cap_fair = if cap_p0 < fair { cap_p0 } else { fair };
    let want = if cap_fair < G17P_SIBLING_PRESIZE_MAX_BLOCKS {
        cap_fair
    } else {
        G17P_SIBLING_PRESIZE_MAX_BLOCKS
    };
    if want <= base_blocks {
        return None;
    }
    let check_room = if min_healthy > want { min_healthy } else { want };
    let room = g17p_tvb_host_room(
        check_room, base_blocks, base_blocks, arena_bytes, free_bytes, chunk_free_bytes,
        stride, grown_blocks, next_heaps, min_heaps,
    );
    if room >= check_room { Some(want) } else { None }
}

/// Whether an active G17P sibling pair whose automatic TVB growth could not advance is genuinely
/// TVB-starved behind Pair 0 and should be dropped under `SiblingDrop::Pressure`.
///
/// - A sibling already at or above `pair0_blocks` is not starved behind Pair 0.
/// - A sibling still stuck at `base_blocks` while Pair 0 has grown is starved.
/// - Once grown above `base_blocks`, require >= 75% occupancy (`used_blocks * 4 >= blocks * 3`,
///   leaving < 25% headroom) so transient `Defer`s or small `fair_share` shifts while the sibling
///   still has >= 25% headroom above its measured peak defer cleanly instead of oscillating.
pub(crate) const fn g17p_sibling_tvb_starved(
    blocks: usize, base_blocks: usize, pair0_blocks: usize, used_blocks: usize,
) -> bool {
    if pair0_blocks <= blocks {
        return false;
    }
    if blocks <= base_blocks {
        return true;
    }
    used_blocks.saturating_mul(4) >= blocks.saturating_mul(3)
}

pub(crate) const fn tvb_auto_step(
    blocks: usize, target: usize, idle: bool, deferred: bool, admitted: bool,
) -> TvbStep {
    if blocks >= target || deferred {
        TvbStep::Hold
    } else if !admitted { TvbStep::Defer } else {
        TvbStep::Grow { idle }
    }
}

pub(super) fn should_defer_tvb(installed: &Result, added: usize, want: usize) -> bool {
    matches!(installed, Err(e) if *e != EAGAIN) || added < want
}

pub(crate) fn tvb_chunks(
    want: usize, partial: bool, mut allocate: impl FnMut(usize) -> Result,
) -> Result {
    let mut left = want;
    while left != 0 {
        let n = left.min(TVB_EXTENSION_BLOCKS);
        match allocate(n) {
            Ok(()) => left -= n,
            Err(e) if partial && left < want && (e == ENOMEM || e == ENOSPC) => break,
            Err(e) => return Err(e),
        }
    }
    Ok(())
}

pub(super) struct PendingExtensions<'a> {
    pub(super) vm: &'a Vm,
    pub(super) exts: KVec<GrownObj>,
}

impl PendingExtensions<'_> {
    pub(super) fn commit(&mut self, growth: &mut tvb::Growth, added: usize) {
        while let Some(ext) = self.exts.pop() {
            if let Err(PushError(ext)) = growth.exts.push_within_capacity(ext) {
                core::mem::forget(ext);
            }
        }
        growth.add_grown(added);
    }
}

impl Drop for PendingExtensions<'_> {
    fn drop(&mut self) {
        while let Some(ext) = self.exts.pop() {
            ext.discard(self.vm);
        }
    }
}

/// Idle window after which a drained SKSM render queue shrinks its grown TVB
/// extensions back to the base parameter buffer inventory, or an idle open SKSM
/// compute/render graph releases its bulk memory back to the OS.
pub(crate) const TVB_SHRINK_IDLE_NS: u64 = 5_000_000_000;
pub(crate) const SKSM_BULK_RECLAIM_IDLE_NS: u64 = TVB_SHRINK_IDLE_NS;
pub(super) const TVB_SHRINK_IDLE_MS: u32 = 5_000;
pub(super) const TVB_SHRINK_RETRY_MS: u32 = 1_000;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum BulkReclaimDecision {
    Skip,
    ReclaimNow,
    Wait(u64),
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct BulkReclaimState {
    pub(crate) has_bulk: bool,
    pub(crate) open: bool,
    pub(crate) claimed: bool,
    pub(crate) has_lane_backlog: bool,
    pub(crate) in_flight: bool,
    pub(crate) drained: bool,
    pub(crate) pool_settled: bool,
    pub(crate) healthy: bool,
    pub(crate) killed: bool,
    pub(crate) channel_ack_pending: bool,
    pub(crate) traversal_running: bool,
    pub(crate) restart_pending: bool,
    pub(crate) m5_install_pending: bool,
}

pub(crate) const fn sksm_idle_shrink_deferred(sleep_paused: bool, sksm_parked: bool) -> bool {
    sleep_paused || sksm_parked
}

/// When an engine's graphs last published a job. A kick restores the bulk memory of every graph
/// of its engine, so none of them is idle before the whole engine is.
pub(crate) fn engine_last_pub_ns(
    first: Option<u64>, siblings: impl Iterator<Item = u64>,
) -> u64 {
    siblings.fold(first.unwrap_or(0), u64::max)
}

/// When a kick last needed a grown pool of `pool_blocks` blocks: `now_ns` if this one asks for at
/// least half of them. Smaller steps are not worth a reclaim, which costs the next kick some ms.
pub(crate) const fn pool_needed_ns(
    needed_ns: u64, pool_blocks: usize, blocks: usize, now_ns: u64,
) -> u64 {
    if blocks.saturating_mul(2) >= pool_blocks { now_ns } else { needed_ns }
}

/// When one graph of an engine counts as last used. Its memory stays while the engine works, as
/// the next kick would restore it. But a kick only restores a grown pool in the size it asks for,
/// so a grown pool counts as used only by jobs that need about its size: a shader with a lot of
/// private memory can make it hundreds of MiB per graph.
pub(crate) fn graph_last_use_ns(engine_ns: u64, needed_ns: Option<u64>) -> u64 {
    needed_ns.unwrap_or(engine_ns)
}

pub(crate) const fn sksm_bulk_reclaim_due(
    s: BulkReclaimState,
    now_ns: u64,
    last_pub_ns: u64,
    pressed: bool,
) -> BulkReclaimDecision {
    if !s.has_bulk || !s.open || s.claimed || s.has_lane_backlog || s.in_flight
        || !s.drained || !s.pool_settled || !s.healthy || s.killed || s.channel_ack_pending
        || s.traversal_running || s.restart_pending || s.m5_install_pending
    {
        return BulkReclaimDecision::Skip;
    }
    if pressed {
        return BulkReclaimDecision::ReclaimNow;
    }
    let elapsed = now_ns.saturating_sub(last_pub_ns);
    if elapsed >= SKSM_BULK_RECLAIM_IDLE_NS {
        BulkReclaimDecision::ReclaimNow
    } else {
        BulkReclaimDecision::Wait(SKSM_BULK_RECLAIM_IDLE_NS - elapsed)
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum TvbShrinkDecision {
    Skip,
    ShrinkNow,
    Wait(u64),
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct TvbShrinkState {
    pub(crate) has_grown_tvb: bool,
    pub(crate) open: bool,
    pub(crate) claimed: bool,
    pub(crate) has_render_backlog: bool,
    pub(crate) in_flight: bool,
    pub(crate) drained: bool,
    pub(crate) healthy: bool,
    pub(crate) killed: bool,
    pub(crate) channel_ack_pending: bool,
    pub(crate) restart_pending: bool,
    pub(crate) m5_install_pending: bool,
}

pub(crate) const fn sksm_tvb_shrink_due(
    s: TvbShrinkState,
    now_ns: u64,
    last_pub_ns: u64,
    pressed: bool,
) -> TvbShrinkDecision {
    if !s.has_grown_tvb || !s.open || s.claimed || s.has_render_backlog || s.in_flight
        || !s.drained || !s.healthy || s.killed || s.channel_ack_pending || s.restart_pending
        || s.m5_install_pending
    {
        return TvbShrinkDecision::Skip;
    }
    if pressed {
        return TvbShrinkDecision::ShrinkNow;
    }
    let elapsed = now_ns.saturating_sub(last_pub_ns);
    if elapsed >= TVB_SHRINK_IDLE_NS {
        TvbShrinkDecision::ShrinkNow
    } else {
        TvbShrinkDecision::Wait(TVB_SHRINK_IDLE_NS - elapsed)
    }
}

pub(super) struct TvbShrinkMeta {
    pub(super) pb_layout: cmd::PbLayout,
    pub(super) tvb_published: bool,
    pub(super) pb_initialized: bool,
    pub(super) needs_reconfig: bool,
    pub(super) pb_token: u64,
}

/// Readies a retained M5 heap for its next VM. An owner that closes after its grown heap was
/// reclaimed leaves the header and block table at the grown size, so the page list alone is not
/// enough.
pub(super) fn rebind_m5_heap(pb: &mut [u8], layout: cmd::PbLayout, base_blocks: &[u64]) -> Result {
    cmd::encode_sksm_pb_shrink(pb, layout, base_blocks).map(|_| ())
}

pub(super) fn apply_tvb_shrink<E>(
    pb: &mut [u8],
    meta: &mut TvbShrinkMeta,
    base_blocks: &[u64],
    drained: bool,
    exts: &mut KVec<E>,
    grown: &mut usize,
    next_token: impl FnOnce() -> u64,
) -> Option<(u32, usize, KVec<E>)> {
    if !drained || (exts.is_empty() && *grown == 0) {
        return None;
    }
    let pages = cmd::encode_sksm_pb_shrink(pb, meta.pb_layout, base_blocks).ok()?;
    let freed_blocks = core::mem::take(grown);
    let freed_exts = core::mem::take(exts);
    meta.tvb_published = false;
    meta.pb_initialized = false;
    meta.needs_reconfig = true;
    meta.pb_token = next_token();
    Some((pages, freed_blocks, freed_exts))
}

const _: () = {
    let g17p_slots = sksm_render_slots(false) as u64;
    let desc_end = 0x0008_0000 + g17p_slots * (SKSM_RENDER_DESC_STRIDE as u64);
    let state_end = 0x0008_0000 + g17p_slots * (SKSM_STATE_SLOT_STRIDE as u64);
    let tpc_plain_end = 0x0080_0000 + g17p_slots * DEFAULT_RECORD_STRIDE
        + TpcGeometry::default_for(false).bytes(false);
    let tpc_gtp_end = 0x0080_0000 + g17p_slots * DEFAULT_RECORD_STRIDE
        + TpcGeometry::default_for(true).bytes(true);
    let tvb_start = 0x0180_0000u64;
    let tvb_end = tvb_start + (cmd::G17P_TVB_BLOCKS as u64 - 1) * 0x28000 + 0x20000;
    assert!(desc_end <= crate::target::G17P_WIDE_RENDER_CTRL_STRIDE);
    assert!(desc_end <= 0x0020_0000);
    assert!(state_end <= 0x0080_0000);
    assert!(tpc_plain_end <= 0x0100_0000);
    assert!(tpc_gtp_end <= tvb_start);
    assert!(tvb_end <= sksm_render_compact_slice(false, false));
};
#[derive(Copy, Clone)]
pub(crate) struct SksmRenderLayout {
    pub(super) is_m5: bool,
    pub(super) is_hal400: bool,
    pub(super) g17p_compact: bool,
    pub(super) pb: cmd::PbLayout,
    pub(super) has_gtp: bool,
    pub(super) cbase: u64,
    pub(super) ctrl_base: u64,
    pub(super) pool_gva: u64,
}

impl SksmRenderLayout {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new(pb: cmd::PbLayout, pair_idx: u32) -> Self {
        Self::new_for(pb, pb.m5, pair_idx)
    }
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new_for(pb: cmd::PbLayout, has_gtp: bool, pair_idx: u32) -> Self {
        Self::new_for_compact(pb, false, has_gtp, pair_idx)
    }
    pub(crate) fn new_for_compact(
        pb: cmd::PbLayout, g17p_compact: bool, has_gtp: bool, pair_idx: u32,
    ) -> Self {
        Self::new_for_compact_hal(pb, g17p_compact, has_gtp, false, pair_idx)
    }
    pub(crate) fn new_for_compact_hal(
        pb: cmd::PbLayout, g17p_compact: bool, has_gtp: bool, is_hal400: bool, pair_idx: u32,
    ) -> Self {
        let is_m5 = pb.m5;
        let slot = u64::from(pair_idx) & 31;
        let cbase = SKSM_RENDER_COMPACT_BASE + slot * sksm_render_compact_slice(is_m5, g17p_compact);
        let (ctrl_base, pool_gva) = if is_m5 { (0x81_0000_0000u64 + slot * 0x0800_0000, 0) } else if pb.wide_render_pool {
            (
                crate::target::G17P_WIDE_RENDER_CTRL_BASE
                    + slot * crate::target::G17P_WIDE_RENDER_CTRL_STRIDE,
                0,
            )
        } else {
            let rb = 0x70_6000_0000u64 + slot * 0x0400_0000;
            (rb, rb + 0x0020_0000)
        };
        Self { is_m5, is_hal400, g17p_compact, pb, has_gtp, cbase, ctrl_base, pool_gva }
    }
    #[inline]
    pub(crate) fn pb_page_bytes(&self) -> u64 { self.pb.page_bytes as u64 }
    #[inline]
    pub(crate) fn slots(&self) -> usize { sksm_render_slots(self.is_m5) }
    #[inline]
    pub(crate) fn tvb_geometry(&self) -> (usize, usize, u64) {
        if self.is_m5 {
            (cmd::M5_TVB_BLOCKS, 0x80000, 0x88000)
        } else {
            (cmd::G17P_TVB_BLOCKS, 0x20000, 0x28000)
        }
    }
    #[inline]
    pub(crate) fn target_bytes(&self) -> usize {
        TpcGeometry::default_for(self.has_gtp).bytes(self.has_gtp) as usize
    }
    #[inline]
    pub(super) fn pool(&self) -> Option<SksmPoolLayout> {
        (!self.is_m5 && !self.pb.wide_render_pool)
            .then(|| SksmPoolLayout::new(false, true, self.pool_gva))
    }
    pub(crate) fn range(&self, obj: RendObj) -> (u64, u64) {
        let slots = self.slots() as u64;
        let target_gva = self.cbase + if self.is_hal400 { 0x0098_0000 } else { 0x0080_0000 };
        match obj {
            RendObj::TaKickRing => (self.ctrl_base, 0x20000),
            RendObj::FsKickRing => (self.ctrl_base + 0x0004_0000, 0x20000),
            RendObj::Descriptors => (
                self.ctrl_base + 0x0008_0000, slots * SKSM_RENDER_DESC_STRIDE as u64,
            ),
            RendObj::State => (
                self.cbase + 0x0008_0000, slots * sksm_state_slot_stride(self.is_hal400) as u64,
            ),
            RendObj::PbPageList => (self.cbase, self.pb_page_bytes()),
            RendObj::Metrics => {
                let off = if self.is_m5 { 0x30000 } else { 0x20000 };
                (self.cbase + off, PAGE_SIZE as u64)
            }
            RendObj::PbScratch => (self.cbase + 0x0004_0000, 4 * PAGE_SIZE as u64),
            RendObj::PbDiscard => (self.cbase + 0x0006_0000, 2 * PAGE_SIZE as u64),
            RendObj::Tvb => {
                let (n, blk, stride) = self.tvb_geometry();
                let at = if self.is_m5 { 0x01c0_0000 } else if self.has_gtp {
                    0x0180_0000
                } else { 0x0100_0000 };
                (self.cbase + at, ((n - 1) as u64) * stride + blk as u64)
            }
            RendObj::TargetRec => (target_gva, slots * DEFAULT_RECORD_STRIDE),
            RendObj::Tpc => (
                target_gva + slots * DEFAULT_RECORD_STRIDE, self.target_bytes() as u64,
            ),
            RendObj::Pool => self.pool().map_or((0, 0), |p| (p.gva, p.total as u64)),
        }
    }
    pub(crate) fn client_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        table_ranges(&SKSM_RENDER_MAPS, self.is_m5, false, |o| self.range(o))
    }
    #[inline]
    pub(crate) fn tvb_bytes(&self) -> usize { let (n, blk, _) = self.tvb_geometry(); n * blk }
    pub(crate) fn pinned_bytes(&self) -> usize {
        self.range(RendObj::State).1 as usize
            + SKSM_PB_AUX_BYTES
            + self.tvb_bytes()
            + self.range(RendObj::TargetRec).1 as usize
            + self.target_bytes()
            + self.pool().map_or(0, |p| p.total)
    }
    pub(crate) fn lower_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        let mut ranges = table_ranges(&SKSM_RENDER_MAPS, self.is_m5, true, |o| self.range(o));
        if self.is_m5 && self.g17p_compact {
            for (slot, m) in ranges.iter_mut().zip(SKSM_RENDER_MAPS.iter()) {
                if matches!(m.obj, RendObj::Metrics) {
                    *slot = self.range(m.obj);
                }
            }
        }
        ranges
    }
    pub(crate) fn bulk_client_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        bulk_only(&SKSM_RENDER_MAPS, self.client_ranges())
    }
    pub(crate) fn bulk_lower_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        bulk_only(&SKSM_RENDER_MAPS, self.lower_ranges())
    }
}

#[derive(Copy, Clone)]
pub(crate) struct SksmPoolLayout {
    pub(super) is_m5: bool,
    pub(super) j813: bool,
    pub(super) is_hal400: bool,
    pub(super) g17p_regs: bool,
    pub(super) is_render: bool,
    pub(super) gva: u64,
    pub(super) dir_entries: u32,
    pub(super) g18_block_list_off: usize,
    pub(super) g18_dir_stride: u64,
    pub(super) g18_dir_base_off: u64,
    pub(super) g18_chunks: [u32; 2],
    pub(super) g18_policy: u32,
    pub(crate) blocks: usize,
    pub(crate) blk_bytes: usize,
    pub(crate) table_bytes: usize,
    pub(crate) total: usize,
}

pub(crate) const G17P_POOL_PAGE_LIST_BYTES: usize = 0x20_0000;
pub(super) const G17P_POOL_RUN_LIST_BYTES: usize = 0x1_0000;
pub(super) const G17P_POOL_BLOCK_BYTES: usize = 0x10_0000;

impl SksmPoolLayout {
    pub(crate) fn new(is_m5: bool, is_render: bool, gva: u64) -> Self {
        if is_m5 {
            let board = crate::chip::m5_board();
            Self::m5_with_blocks(board, is_render, gva, DEFAULT_POOL_BLOCKS)
        } else {
            let blocks = if is_render { SKSM_G17P_RENDER_BLOCKS } else { SKSM_G17P_COMPUTE_BLOCKS };
            Self::g17p_with_blocks(is_render, gva, blocks)
        }
    }
    pub(crate) const fn g17p_with_blocks(is_render: bool, gva: u64, blocks: usize) -> Self {
        let table_bytes = G17P_POOL_PAGE_LIST_BYTES + G17P_POOL_RUN_LIST_BYTES;
        Self {
            is_m5: false, j813: false, is_hal400: false, g17p_regs: false, is_render, gva,
            dir_entries: 0, g18_block_list_off: 0, g18_dir_stride: 0, g18_dir_base_off: 0,
            g18_chunks: [0; 2], g18_policy: 0, blocks,
            blk_bytes: G17P_POOL_BLOCK_BYTES, table_bytes,
            total: table_bytes + blocks * G17P_POOL_BLOCK_BYTES,
        }
    }
    pub(crate) const fn m5_with_blocks(
        board: &crate::chip::M5Board, is_render: bool, gva: u64, blocks: usize,
    ) -> Self {
        let dir_entries = board.dir_entries();
        let blk_bytes = board.block_bytes();
        let stride = if board.j813_forms { 0x40 } else { 8 };
        let fl_bytes = if blocks == 0 {
            PAGE_SIZE
        } else {
            (blocks * stride + PAGE_SIZE - 1) & !(PAGE_SIZE - 1)
        };
        let table_bytes = (dir_entries as usize) * 8 + fl_bytes;
        Self {
            is_m5: true, j813: board.j813_forms, is_hal400: false, g17p_regs: board.g17p_regs,
            is_render, gva, dir_entries, g18_block_list_off: 0, g18_dir_stride: 0,
            g18_dir_base_off: 0, g18_chunks: [0; 2], g18_policy: 0, blocks, blk_bytes, table_bytes,
            total: table_bytes + blocks * blk_bytes,
        }
    }
    pub(crate) fn g18_with_blocks(
        is_render: bool, gva: u64, blocks: usize, uscs: u32, dir_lanes: u32,
    ) -> Result<Self> {
        let plan = hal400::UmaPlan::for_topology(uscs, dir_lanes)?;
        let blk_bytes = hal400::UMA_BLOCK_BYTES;
        if blocks == 0 || blocks > plan.block_count as usize {
            return Err(EINVAL);
        }
        let total = plan.table_bytes
            .checked_add(blocks.checked_mul(blk_bytes).ok_or(EINVAL)?)
            .ok_or(EINVAL)?;
        Ok(Self {
            is_m5: true, j813: true, is_hal400: true, g17p_regs: false, is_render, gva,
            dir_entries: plan.block_count, g18_block_list_off: plan.block_list_off,
            g18_dir_stride: plan.dir_stride, g18_dir_base_off: plan.dir_gpu_off,
            g18_chunks: if is_render {
                hal400::RENDER_CHUNK_COUNTERS
            } else {
                hal400::COMPUTE_CHUNK_COUNTERS
            },
            g18_policy: hal400::DEFAULT_POOL_POLICY,
            blocks, blk_bytes, table_bytes: plan.table_bytes, total,
        })
    }
    pub(super) const fn with_g18_compute_plan(mut self, chunk_demand: u32) -> Self {
        self.g18_chunks = [0, chunk_demand];
        self.g18_policy = hal400::COMPUTE_PLANNED_POLICY;
        self
    }
    pub(crate) const fn with_g18_render_chunks(mut self, chunk_demand: u32) -> Self {
        if chunk_demand > self.g18_chunks[1] {
            self.g18_chunks = [0, chunk_demand];
        }
        self
    }
    pub(super) fn for_spec(
        spec: &crate::chip::ChipSpec, is_render: bool, gva: u64, blocks: usize, uscs: u32,
        dir_lanes: u32,
    ) -> Result<Self> {
        if spec.is_hal400() {
            Self::g18_with_blocks(is_render, gva, blocks, uscs, dir_lanes)
        } else {
            Ok(Self::m5_with_blocks(crate::chip::m5_board(), is_render, gva, blocks))
        }
    }
    #[inline]
    pub(super) const fn m5_dir_bytes(&self) -> usize { (self.dir_entries as usize) * 8 }
    pub(crate) fn seed_tables(&self, mem: &PinnedPages) -> Result {
        if mem.size() < self.total { return Err(EINVAL); }
        if self.is_hal400 {
            let mut list: KVec<u8> = KVec::from_elem(0u8, 0x4000, GFP_KERNEL)?;
            let blocks_gva = self.gva + self.table_bytes as u64;
            for blk in 0..self.blocks {
                let va = blocks_gva + (blk as u64) * (self.blk_bytes as u64);
                let ent = hal400::encode_uma_block_slot(va, 0).ok_or(EINVAL)?;
                if blk * 4 + 4 > list.len() { return Err(EINVAL); }
                put_u32(&mut list, blk * 4, ent);
            }
            mem.write(self.g18_block_list_off, &list)?;
            return Ok(());
        }
        const CHUNK: usize = 0x1000;
        let mut chunk: KVec<u8> = KVec::with_capacity(CHUNK, GFP_KERNEL)?;
        chunk.resize(CHUNK, 0, GFP_KERNEL)?;
        for (off, len) in self.table_spans() {
            let mut at = off;
            while at < off + len {
                let n = (off + len - at).min(CHUNK);
                for i in 0..n / 8 { put_u64(&mut chunk, i * 8, self.table_qword(at / 8 + i)); }
                mem.write(at, &chunk[..n])?;
                at += n;
            }
        }
        Ok(())
    }
    pub(super) fn reseed_tables(&self, mem: &PinnedPages) -> Result {
        if mem.size() < self.total { return Err(EINVAL); }
        mem.zero(0, self.table_bytes)?;
        self.seed_tables(mem)
    }
    pub(crate) fn table_spans(&self) -> [(usize, usize); 2] {
        if self.blocks == 0 { return [(0, 0); 2]; }
        if self.is_m5 {
            let pages_per_blk = self.blk_bytes / 0x1000;
            let fl_len = if self.j813 { (self.blocks - 1) * 0x40 + 8 } else { self.blocks * 8 };
            [(0, self.blocks * pages_per_blk * 8), (self.m5_dir_bytes(), fl_len)]
        } else {
            let run_stride = if self.is_render { 0x40 } else { 8 };
            [
                (0, self.blocks * 0x100 * 8),
                (G17P_POOL_PAGE_LIST_BYTES, (self.blocks - 1) * run_stride + 8),
            ]
        }
    }
    pub(crate) fn table_qword(&self, q: usize) -> u64 {
        let blocks_gva = self.gva + self.table_bytes as u64;
        let bva = |blk: usize| blocks_gva + (blk as u64) * (self.blk_bytes as u64);
        if self.is_m5 {
            let pages_per_blk = self.blk_bytes / 0x1000;
            let dir_q = self.m5_dir_bytes() / 8;
            if pages_per_blk != 0 && q < self.blocks * pages_per_blk {
                return bva(q / pages_per_blk) + ((q % pages_per_blk) as u64) * 0x1000;
            }
            if self.j813 {
                if q >= dir_q && (q - dir_q) % 8 == 0 && (q - dir_q) / 8 < self.blocks {
                    return bva((q - dir_q) / 8) | (((self.blk_bytes as u64) >> 12) << 52);
                }
            } else if q >= dir_q && q < dir_q + self.blocks {
                return bva(q - dir_q);
            }
            0
        } else {
            if q < self.blocks * 0x100 { return bva(q / 0x100) + ((q % 0x100) as u64) * 0x1000; }
            let run_q = G17P_POOL_PAGE_LIST_BYTES / 8;
            let stride_q = if self.is_render { 0x40 / 8 } else { 1 };
            if q >= run_q && (q - run_q) % stride_q == 0 && (q - run_q) / stride_q < self.blocks {
                let b = bva((q - run_q) / stride_q);
                return (b & 0x0000_ffff_ffff_f000) | (0x100u64 << 52);
            }
            0
        }
    }
    pub(crate) fn encode_m5_freelist(
        &self, fl_slot: u32, state_va: u64, completed: [u8; 8], ctrl: &mut [u8],
        row: &mut [u8; 0x40],
    ) {
        let freelist_gva = self.gva + self.m5_dir_bytes() as u64;
        if self.j813 {
            cmd::encode_sksm_freelist_j813(
                ctrl, fl_slot, self.gva, freelist_gva, state_va, self.blocks as u32,
                self.dir_entries, self.blk_bytes, self.is_render,
            );
            ctrl[0x54..0x5c].copy_from_slice(&completed);
        } else {
            cmd::encode_sksm_freelist_m5(
                ctrl, fl_slot, self.gva, freelist_gva, state_va, self.blocks as u32,
                self.dir_entries, self.blk_bytes, PAGE_SIZE, self.is_render,
            );
            ctrl[0x74..0x7c].copy_from_slice(&completed);
        }
        if self.g17p_regs {
            cmd::encode_sksm_page_pool_g17p_m5(
                row, self.gva, self.blocks, self.dir_entries, self.blk_bytes,
            );
        } else {
            cmd::encode_sksm_page_pool_m5(
                row, self.gva, freelist_gva, self.blocks, self.dir_entries, self.blk_bytes,
            );
        }
    }
    pub(super) fn install_g18(
        &self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj, zero_state: bool,
    ) {
        let preempt_val = if zero_state {
            0
        } else {
            fl_state.sync_for_cpu(0, 64);
            // SAFETY: `fl_state` is a 16 KiB coherent DMA page; preempt counter is at +0.
            unsafe { u64::from_le(core::ptr::read_volatile(fl_state.cpu.cast::<u64>())) }
        };
        let mut state_bytes = hal400::encode_pool_ctrl(&hal400::PoolCtrl {
            stats_id: 1,
            grow_eng: 2,
            prio: 2,
            dir_gva: self.gva + self.g18_dir_base_off,
            dir_stride: self.g18_dir_stride,
            chunks: self.g18_chunks,
            list_gva: self.gva + self.g18_block_list_off as u64,
            blocks: self.blocks as u32,
            units_64k: (self.blk_bytes >> 16) as u32,
            sma_mode: 0,
            preempt_gva: fl_state.gpu_va,
            preempt_val,
            is_compute: !self.is_render,
            policy: self.g18_policy,
        });
        put_u32(&mut state_bytes, 0x08, fl_slot);
        let mut prefix = [0u8; hal400::UMA_STATE_PREFIX_BYTES];
        prefix.copy_from_slice(&state_bytes[..hal400::UMA_STATE_PREFIX_BYTES]);
        let desc = hal400::pack_uma_desc(&prefix, fw.g18_sma_masks());
        // SAFETY: `fl_ctrl` & `fl_state` are 16 KiB coherent DMA pages.
        unsafe {
            core::ptr::write_bytes(fl_ctrl.cpu, 0, 0x100);
            core::ptr::copy_nonoverlapping(
                state_bytes.as_ptr(), fl_ctrl.cpu, hal400::UMA_POOL_CTRL_BYTES,
            );
            if zero_state {
                core::ptr::write_bytes(fl_state.cpu, 0, 0x40);
            }
        }
        fl_ctrl.clean_range(0, 0x100);
        if zero_state {
            fl_state.clean_range(0, 0x40);
        }
        fw.sksm_install_page_pool_g18(fl_slot, &desc);
    }
    pub(super) fn install(&self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj) {
        if self.is_hal400 {
            self.install_g18(fw, fl_slot, fl_ctrl, fl_state, true);
            return;
        }
        if self.is_m5 {
            let mut row = [0u8; 0x40];
            // SAFETY: `fl_ctrl` & `fl_state` are 16 KiB coherent DMA pages.
            unsafe {
                let cs = core::slice::from_raw_parts_mut(fl_ctrl.cpu, 0x100);
                self.encode_m5_freelist(fl_slot, fl_state.gpu_va, [0; 8], cs, &mut row);
                core::ptr::write_bytes(fl_state.cpu, 0, 0x40);
            }
            fl_ctrl.clean_range(0, 0x100);
            fl_state.clean_range(0, 0x40);
            fw.sksm_install_page_pool_m5(fl_slot, &row);
        } else {
            // SAFETY: `fl_ctrl` & `fl_state` are 16 KiB coherent DMA pages.
            unsafe {
                let cs = core::slice::from_raw_parts_mut(fl_ctrl.cpu, 0x80);
                let ss = core::slice::from_raw_parts_mut(fl_state.cpu, 0x40);
                cmd::encode_sksm_freelist_g17p(
                    cs, ss, fl_slot, self.gva, self.gva + G17P_POOL_PAGE_LIST_BYTES as u64,
                    fl_state.gpu_va, self.blocks as u32, self.is_render,
                );
            }
            fl_ctrl.clean_range(0, 0x80);
            fl_state.clean_range(0, 0x40);
            fw.sksm_install_page_pool_g17p(fl_slot, self.gva, self.blocks, self.is_render);
        }
    }
    pub(super) fn reinstall_m5(&self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj) {
        if self.is_hal400 {
            self.install_g18(fw, fl_slot, fl_ctrl, fl_state, false);
            return;
        }
        let mut completed = [0u8; 8];
        let off = if self.j813 { 0x54 } else { 0x74 };
        fl_ctrl.sync_for_cpu(0x40, 64);
        // SAFETY: `fl_ctrl` is a 16 KiB coherent DMA page; `off + 8` is inside its first 0x100.
        unsafe { core::ptr::copy_nonoverlapping(fl_ctrl.cpu.add(off), completed.as_mut_ptr(), 8); }
        self.reinstall_m5_completed(fw, fl_slot, fl_ctrl, fl_state, completed);
    }
    pub(super) fn reinstall_m5_completed(
        &self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj, completed: [u8; 8],
    ) {
        if self.is_hal400 {
            self.install_g18(fw, fl_slot, fl_ctrl, fl_state, false);
            return;
        }
        let mut row = [0u8; 0x40];
        // SAFETY: `fl_ctrl` is a 16 KiB coherent DMA page; only its first 0x100 bytes are used.
        unsafe {
            let cs = core::slice::from_raw_parts_mut(fl_ctrl.cpu, 0x100);
            self.encode_m5_freelist(fl_slot, fl_state.gpu_va, completed, cs, &mut row);
        }
        fl_ctrl.clean_range(0, 0x100);
        fw.sksm_install_page_pool_m5(fl_slot, &row);
    }
    pub(super) fn reinstall_g17p_submitted(
        &self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj,
    ) {
        fl_state.sync_for_cpu(0, 64);
        // SAFETY: `fl_state` is a 16 KiB coherent DMA page; the host submitted counter is at +0.
        let submitted = unsafe {
            u64::from_le(core::ptr::read_volatile(fl_state.cpu.cast::<u64>()))
        }
        .to_le_bytes();
        self.reinstall_g17p_completed(fw, fl_slot, fl_ctrl, fl_state, submitted);
    }
    pub(super) fn reinstall_g17p_completed(
        &self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj, completed: [u8; 8],
    ) {
        let len = if self.is_render { fl_ctrl.size } else { 0x80 };
        // SAFETY: `fl_ctrl` is a coherent DMA page of `fl_ctrl.size >= 0x80` bytes; render
        // reloads rewrite the complete control page (matching stock `RenderPool::repopulate()`)
        // while preserving `completed` at `+0x54..+0x5c`.
        unsafe {
            let cs = core::slice::from_raw_parts_mut(fl_ctrl.cpu, len);
            encode_g17p_reinstall_ctrl(
                cs, fl_slot, self.gva, fl_state.gpu_va, self.blocks as u32, self.is_render,
                completed,
            );
        }
        if self.is_render {
            fl_ctrl.clean_all();
            shim::dsb_sy();
        } else {
            fl_ctrl.clean_range(0, 0x80);
        }
        fw.sksm_install_page_pool_g17p(fl_slot, self.gva, self.blocks, self.is_render);
    }
}

pub(crate) fn encode_g17p_reinstall_ctrl(
    ctrl: &mut [u8], fl_slot: u32, page_list_gva: u64, state_gva: u64, blocks: u32,
    is_render: bool, completed: [u8; 8],
) {
    if ctrl.len() > 0x80 {
        ctrl[0x80..].fill(0);
    }
    let mut state = [0u8; 0x40];
    cmd::encode_sksm_freelist_g17p(
        ctrl, &mut state, fl_slot, page_list_gva, page_list_gva + G17P_POOL_PAGE_LIST_BYTES as u64,
        state_gva, blocks, is_render,
    );
    ctrl[0x54..0x5c].copy_from_slice(&completed);
}

pub(crate) fn freelist_counters_match(
    submitted: u64, first: [u8; 8], second: [u8; 8],
) -> bool {
    u64::from_le_bytes(first) == submitted && second == first
}

pub(super) fn sksm_freelist_counters_settled(
    is_hal400: bool, is_m5_non_j813: bool, fl_ctrl: &FwObj, fl_state: &FwObj,
) -> bool {
    // HAL400 UMA pools do not expose the M5 64-bit freelist submitted/completed
    // counters at fl_ctrl + 0x54/0x74; return true until HAL400 UMA idle
    // readback is wired for PB-grow/S2R.
    if is_hal400 { return true; }
    let completed_off = if is_m5_non_j813 { 0x74 } else { 0x54 };
    let read_completed = || -> [u8; 8] {
        let mut bytes = [0u8; 8];
        fl_ctrl.sync_for_cpu(0x40, 64);
        // SAFETY: `fl_ctrl` is a 16 KiB coherent DMA page; `completed_off + 8 <= 0x80`.
        unsafe {
            let ptr = fl_ctrl.cpu.add(completed_off);
            for (i, b) in bytes.iter_mut().enumerate() {
                *b = core::ptr::read_volatile(ptr.add(i));
            }
        }
        bytes
    };
    fl_state.sync_for_cpu(0, 64);
    // SAFETY: `fl_state` is a 16 KiB coherent DMA page; offset 0 holds the u64 submitted count.
    let submitted = unsafe { u64::from_le(core::ptr::read_volatile(fl_state.cpu.cast::<u64>())) };
    core::sync::atomic::fence(Ordering::Acquire);
    let first = read_completed();
    core::sync::atomic::fence(Ordering::Acquire);
    let second = read_completed();
    core::sync::atomic::fence(Ordering::Acquire);
    freelist_counters_match(submitted, first, second)
}

pub(crate) fn sksm_pool_settled(
    is_m5: bool, pool_used: bool, cur_rgen: u64, fl_synced_rgen: u64,
    counters_settled: impl FnOnce() -> bool,
) -> bool {
    is_m5 || !pool_used || cur_rgen != fl_synced_rgen || counters_settled()
}

pub(crate) fn sksm_render_pool_settled(
    is_m5: bool, pool_used: bool, cur_rgen: u64, fl_synced_rgen: u64,
    counters_settled: impl FnOnce() -> bool,
) -> bool {
    sksm_pool_settled(is_m5, pool_used, cur_rgen, fl_synced_rgen, counters_settled)
}

pub(crate) fn sksm_render_pool_rgen_on_kick(
    is_m5: bool, pool_used: bool, fl_synced_rgen: u64, prep_rgen: u64,
    counters_settled: impl FnOnce() -> bool,
) -> u64 {
    if !is_m5 && (!pool_used || counters_settled()) {
        prep_rgen
    } else {
        fl_synced_rgen
    }
}

pub(crate) const fn sksm_idle_shrink_claimed(
    comp_claimed: bool, render_claimed: bool, is_render: bool,
) -> bool {
    if is_render { render_claimed } else { comp_claimed }
}

pub(crate) const M5_TVB_PROMOTE_THRESHOLD_PAGES: u32 =
    ((cmd::M5_TVB_BLOCKS * cmd::M5_PB_BLOCK_PAGES) * 3 / 4) as u32;
pub(crate) const M5_TVB_LARGE_RENDER_PIXELS: u64 = 1920 * 1080;
pub(crate) const fn m5_tvb_should_latch(peak_pages: u32, width_px: u32, height_px: u32) -> bool {
    peak_pages >= M5_TVB_PROMOTE_THRESHOLD_PAGES
        || (width_px as u64) * (height_px as u64) >= M5_TVB_LARGE_RENDER_PIXELS
}

pub(crate) fn m5_tvb_should_promote(
    want: bool, promoted: bool, submitted: u64, in_flight: usize, deferred: impl FnOnce() -> bool,
    drained: impl FnOnce() -> bool,
) -> bool { want && !promoted && submitted != 0 && in_flight == 0 && !deferred() && drained() }
