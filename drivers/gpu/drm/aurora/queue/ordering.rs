// SPDX-License-Identifier: GPL-2.0-only

//! Render and compute dependency ordering, M5 same-pair tiling barriers, and execution logs.

use super::*;

pub(crate) const COMPUTE_CHANNELS_MAX: usize = 3;
pub(super) const RENDER_PAIRS_MAX: usize = 2;
pub(super) const OUT_LEAVES: usize = COMPUTE_CHANNELS_MAX + RENDER_PAIRS_MAX + FOREIGN_TS_MAX;
const _: () = assert!(OUT_LEAVES == 8);
pub(super) const SIBLING_MIN_IN_FLIGHT: usize = 2;
pub(super) const SIBLING_HEADROOM_BACKOFF_NS: u64 = 10_000_000;
pub(crate) fn compute_kick_count(is_m5: bool, shared: u64, local: u64) -> u32 {
    (if is_m5 { shared } else { local }) as u32
}

pub(crate) enum ComputeChannelPick {
    Channel(usize),
    VisibilityBarrier(Fence),
}

#[inline]
pub(crate) fn select_sksm_compute_channel<'a>(
    spec: &ChipSpec, cmd: &DecodedCmd, has_siblings: bool,
    vis: &[ComputeVisibility; COMPUTE_CHANNELS_MAX],
    mut sibling_slot: impl FnMut(usize) -> Option<&'a StampSlot>,
    pick: impl FnOnce() -> usize,
) -> ComputeChannelPick {
    if spec.is_classic()
        || !has_siblings
        || (!spec.compute_placement() && spec.compute_channels() <= 1)
    {
        return ComputeChannelPick::Channel(0);
    }
    if cmd.compute.prior_compute != 0 && spec.compute_visible_completion() {
        for i in 0..COMPUTE_CHANNELS_MAX - 1 {
            let Some(slot) = sibling_slot(i) else { break; };
            if let Some(f) = vis[i + 1].pending(slot) {
                return ComputeChannelPick::VisibilityBarrier(f);
            }
        }
    }
    let cost = cmd.compute.compute_flags & ring::COST_MASK;
    if (cost != 0 && spec.compute_placement()) || spec.compute_channels() > 1 {
        ComputeChannelPick::Channel(pick())
    } else {
        ComputeChannelPick::Channel(0)
    }
}

pub(crate) fn pick_compute_channel(
    cmd: &DecodedCmd, primary_pending: bool, sustained: bool, chans: &[(usize, u64)],
    from_kick: bool, can_add: bool,
) -> Option<usize> {
    let cost = cmd.compute.compute_flags & ring::COST_MASK;
    let fans_out = cmd.compute.prior_compute == 0 && !primary_pending
        && compute_spread(cost, sustained);
    compute_channel(fans_out, chans, from_kick && can_add)
}

pub(crate) fn compute_spread(cost: u32, sustained: bool) -> bool {
    match cost {
        ring::COST_LIGHT => false,
        ring::COST_HEAVY => true,
        _ => sustained,
    }
}

pub(crate) fn compute_channel(
    fans_out: bool, chans: &[(usize, u64)], can_add: bool,
) -> Option<usize> {
    if !fans_out || chans.first().is_none_or(|c| c.0 == 0) { return Some(0); }
    if can_add && chans.iter().all(|c| c.0 > 0) {
        return (chans.iter().map(|c| c.0).sum::<usize>() < SIBLING_MIN_IN_FLIGHT).then_some(0);
    }
    chans.iter().enumerate().min_by_key(|&(i, c)| (c.0, c.1, i)).map(|(i, _)| i)
}

pub(crate) fn render_cluster_affinity(pair: usize, clusters: u32) -> u32 {
    (pair as u32) % clusters.max(1)
}

pub(crate) const fn render_depth(is_m5: bool, pairs: usize) -> usize {
    if pairs > 1 { 32 } else { sksm_render_slots(is_m5) }
}

pub(crate) fn cross_pair_prior(cmd: &DecodedCmd, exact: bool) -> Option<u64> {
    let r = &cmd.render;
    let back = match (r.ta_prior_render, r.frag_prior_render) {
        (0, 0) => return Some(0),
        (a, 0) | (0, a) => a,
        (a, b) => a.min(b),
    };
    (exact && back > 1 && back < cmd.rseq).then(|| cmd.rseq - back)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct M5SamePairOrder {
    pub(crate) ta_wait_ts: Option<u64>,
    pub(crate) skip_same_pair_hazard_ta: bool,
    pub(crate) fs_parent_class: u64,
    pub(crate) fs_aux_control: u64,
}

pub(crate) fn same_pair_log_through(
    log: &RenderLog, rseq: u64, prior: u64, pair: usize,
) -> Through {
    if prior > 1 && prior < rseq { log.through(rseq - prior, pair) } else { Through::Newest }
}

pub(crate) fn same_pair_log_through_live(
    log: &RenderLog, rseq: u64, prior: u64, pair: usize, retired: u64,
) -> Through {
    if prior > 1 && prior < rseq {
        log.through_live(rseq - prior, pair, retired)
    } else {
        Through::Newest
    }
}

pub(crate) fn same_pair_log_through_live_kick(
    log: &RenderLog, rseq: u64, prior: u64, pair: usize, retired_kick: u64,
) -> Through {
    if prior > 1 && prior < rseq {
        log.through_live_kick(rseq - prior, pair, retired_kick)
    } else {
        Through::Newest
    }
}

/// The fragment waits in a render pair's tiling ring. The ring runs in order, so tiling is also
/// behind every wait that earlier tiling made.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct TilingWaits {
    /// The last fragment kick a wait names.
    pub(super) waited: u64,
    /// The pair's newest fragment kick, and its stamp, when tiling last named a render.
    pub(super) full: (u64, u64),
}

impl TilingWaits {
    /// The fragment kick the next tiling waits for, if any. `target` is the kick of the later of
    /// the renders its two stages name, `newest` the kick and stamp of the pair's previous render
    /// and `retired` the last stamp the pair retired.
    ///
    /// Tiling that names a render (`named`) waits for `target`. Other tiling relies on the ring: a
    /// wait for `newest` ahead of it would also keep its partial renders behind the fragment pass
    /// it depends on. An exact wait may leave that pass out, so such tiling waits for `target`
    /// itself, up to the newest pass a wait ahead of it could have named.
    pub(crate) fn next(
        &mut self, named: bool, target: Option<u64>, newest: (u64, u64), retired: u64,
    ) -> Option<u64> {
        if named { self.full = newest; }
        let mut kick = target?;
        if !named {
            let (full, stamp) = self.full;
            kick = kick.min(full);
            if stamp <= retired || kick <= self.waited { return None; }
        }
        self.waited = self.waited.max(kick);
        Some(kick)
    }
}

/// The fragment stamp a Classic render's tiling waits for, if any. When the tiler heap overflows,
/// a partial render runs this render's fragment work while it still tiles, so tiling that names a
/// render waits for the later of the two stages' renders. A pair's fragment ring runs in order, so
/// one stamp covers that render and those before it. InitBM takes the place of the wait of the
/// render that carries it. `own` is this render and `retired` the last kick the pair retired.
pub(crate) fn classic_ta_fs_wait(
    log: &RenderLog, cmd: &DecodedCmd, own: RenderMark, tiling: &mut TilingWaits, retired: u64,
    initbm_live: bool,
) -> Option<u32> {
    let newest = own.kick.saturating_sub(1);
    let target = if !render_covered(cmd) {
        None
    } else if initbm_live {
        Some(newest)
    } else {
        let back = cmd.rseq.saturating_sub(render_prefix_target(cmd));
        match same_pair_log_through_live_kick(log, cmd.rseq, back, 0, retired) {
            Through::Nothing => None,
            // A mark of an earlier pipe names no stamp this one has to reach.
            Through::At(m) if m.initbm || m.stamp != own.stamp || m.kick >= own.kick => {
                Some(newest)
            }
            Through::At(m) => (m.kick > retired).then_some(m.kick),
            Through::Newest => Some(newest),
        }
    };
    let named = cmd.render.ta_prior_render != 0 && !own.initbm;
    tiling.next(named, target, (newest, newest), retired)
        .map(|kick| RenderMark { kick, ..own }.classic_target())
}

/// The fragment stamp a Classic render's fragment stage explicitly waits for on `CL_R_FS_RING_OFF`,
/// if any. When `ta_prior_render == 0` and `frag_prior_render != 0`, tiling can overlap prior
/// fragment work (`classic_ta_fs_wait` returns `None` or an older inherited stamp), so the fragment
/// ring carries an explicit barrier on `rrefs.fw_stamp[1]` unless `fs_wait` already holds tiling at
/// or past that render.
pub(crate) fn classic_fs_prior_wait(
    log: &RenderLog, cmd: &DecodedCmd, own: RenderMark, fs_wait: Option<u32>, retired: u64,
    initbm_live: bool,
) -> Option<u32> {
    if cmd.render.frag_prior_render == 0 {
        return None;
    }
    let newest = own.kick.saturating_sub(1);
    let kick = if initbm_live {
        (newest > retired).then_some(newest)
    } else {
        match same_pair_log_through_live_kick(
            log, cmd.rseq, cmd.render.frag_prior_render, 0, retired,
        ) {
            Through::Nothing => None,
            // A mark of an earlier pipe names no stamp this one has to reach.
            Through::At(m) if m.initbm || m.stamp != own.stamp || m.kick >= own.kick => {
                (newest > retired).then_some(newest)
            }
            Through::At(m) => (m.kick > retired).then_some(m.kick),
            Through::Newest => (newest > retired).then_some(newest),
        }
    }?;
    let target = RenderMark { kick, ..own }.classic_target();
    if fs_wait.is_some_and(|ta| ta.wrapping_sub(target) < 0x8000_0000) {
        return None;
    }
    Some(target)
}

/// The tiling stamp a clustered Classic render waits for before it reuses an earlier render's
/// tilemap range: none when the fragment wait already covers that render.
pub(crate) fn classic_ct_wait(owner: Option<u32>, fs_wait: Option<u32>) -> Option<u32> {
    owner.filter(|&ta| fs_wait.is_none_or(|fs| fs.wrapping_sub(ta) >= 0x8000_0000))
}

/// Whether a compute command's barrier on a Classic render also holds until firmware is done with
/// the render's job, not only until its fragment stamp. The fragment stamp already covers what the
/// render wrote, so only an InitBM holds, on the render waited for or on any in flight. The barrier
/// from compute to render never holds on G15 outside an InitBM either.
pub(crate) const fn classic_fs_compute_hold(producer_initbm: bool, initbm_live: bool) -> bool {
    producer_initbm || initbm_live
}

/// The later of the renders the two stages of a HAL200 render name, unless it has retired.
pub(crate) fn hal200_ta_through(
    log: &RenderLog, cmd: &DecodedCmd, pair: usize, retired: u64,
) -> Through {
    if !render_covered(cmd) { return Through::Nothing; }
    let back = cmd.rseq.saturating_sub(render_prefix_target(cmd));
    match same_pair_log_through_live(log, cmd.rseq, back, pair, retired) {
        Through::At(m) if m.stamp <= retired => Through::Nothing,
        through => through,
    }
}

/// The fragment kick the tiling of a HAL200 render waits for on a queue's only pair, if any, as
/// [`classic_ta_fs_wait`]. No dependency class of its kicks holds fragment work for the completion
/// of the pair's previous fragment, so tiling carries that wait. `through` is what
/// [`hal200_ta_through`] found and `newest` the kick and stamp of the pair's previous render.
pub(crate) fn hal200_ta_fs_wait(
    cmd: &DecodedCmd, through: Through, tiling: &mut TilingWaits, newest: (u64, u64), retired: u64,
) -> Option<u64> {
    let target = fs_kick_through(Some((0, newest.0)), through).map(|(_, ts)| ts);
    tiling.next(cmd.render.ta_prior_render != 0, target, newest, retired)
}

#[allow(clippy::too_many_arguments)]
// M5 TA-over-3D hazard: dependent passes must gate TA on prior 3D (class 2) even on same pair.
pub(crate) fn m5_same_pair_order(
    ordinal: u64, prev_ts: u64, prev_in_flight: bool, ta_prior_render: u64, frag_prior_render: u64,
    same_pair_hazard: bool, ta_log_through: Through, frag_log_through: Through, retired: u64,
) -> M5SamePairOrder {
    if ordinal == 0 || prev_ts == 0 {
        return M5SamePairOrder {
            ta_wait_ts: None, skip_same_pair_hazard_ta: false, fs_parent_class: 3,
            fs_aux_control: 3,
        };
    }
    let ta_wait_ts = match ta_prior_render {
        0 => None,
        1 => Some(prev_ts),
        _ => match ta_log_through {
            Through::Nothing => None,
            Through::At(m) if m.stamp <= retired => None,
            Through::At(m) => Some(prev_ts.min(m.kick)),
            Through::Newest => Some(prev_ts),
        },
    };
    let frag_dep = same_pair_hazard || ta_wait_ts == Some(prev_ts) || match frag_prior_render {
            0 => false,
            1 => true,
            _ => match frag_log_through {
                Through::Nothing => false,
                Through::Newest => true,
                Through::At(m) if m.stamp <= retired => false,
                Through::At(m) => m.kick >= prev_ts || prev_in_flight,
            },
        };

    let (fs_parent_class, fs_aux_control) = if frag_dep { (1, 0) } else { (3, 3) };
    M5SamePairOrder { ta_wait_ts, skip_same_pair_hazard_ta: true, fs_parent_class, fs_aux_control }
}

pub(super) fn uncovered(ord: u64, after: u64) -> bool { ord == 0 || ord > after }
pub(super) fn render_covered(cmd: &ring::DecodedCmd) -> bool {
    cmd.render.ta_prior_render != 0 || cmd.render.frag_prior_render != 0
}

pub(super) fn backlog_max_fw_waits(
    is_m5: bool, render_cross_waits: bool, is_compute: bool, local_render_busy: bool,
) -> usize {
    if is_m5 && render_cross_waits {
        FW_WAITS
    } else if !is_compute && render_cross_waits {
        1
    } else if is_compute && !local_render_busy {
        1
    } else {
        0
    }
}
pub(super) fn render_prefix_target(cmd: &DecodedCmd) -> u64 {
    let stage = |prior: u64| {
        if prior == 0 {
            0
        } else if prior >= cmd.rseq {
            cmd.rseq.saturating_sub(1)
        } else {
            cmd.rseq - prior
        }
    };
    stage(cmd.render.ta_prior_render).max(stage(cmd.render.frag_prior_render))
}

pub(super) fn attachments_overlap(a: &ring::Attachments, b: &ring::Attachments) -> bool {
    let mine = &a.ranges[..a.count];
    let theirs = &b.ranges[..b.count];
    mine.iter().any(|x| theirs.iter().any(|y| x.0 < y.1 && y.0 < x.1))
}

pub(super) fn renders_independent(cmds: &[DecodedCmd], i: usize, j: usize) -> bool {
    let (a, b) = (&cmds[i], &cmds[j]);
    if render_prefix_target(b) >= a.rseq { return false; }
    let has_a = a.attachments.count != 0;
    let has_b = b.attachments.count != 0;
    if render_covered(b) {
        if !(has_a && has_b && !attachments_overlap(&a.attachments, &b.attachments)) {
            return false;
        }
    } else if has_a && has_b && attachments_overlap(&a.attachments, &b.attachments) {
        return false;
    }
    let (ta_c, frag_c) = ring::render_compute_targets(b);
    if let Some(comp_t) = ta_c.max(frag_c) {
        let compute_dep = cmds[i + 1..j].iter().any(|c| {
            c.cseq <= comp_t && ring::render_target(c).is_some_and(|t| t >= a.rseq)
        });
        if compute_dep { return false; }
    }
    true
}

pub(crate) fn independent_render_burst(cmds: &[DecodedCmd], ci: usize) -> bool {
    let render_ty = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
    if cmds.get(ci).is_none_or(|c| c.pkt_type != render_ty) { return false; }
    for (other, c) in cmds.iter().enumerate() {
        if other == ci || c.pkt_type != render_ty { continue; }
        let (i, j) = if other < ci { (other, ci) } else { (ci, other) };
        if renders_independent(cmds, i, j) { return true; }
    }
    false
}

pub(super) fn promote_frag_compute_to_ta(is_m5: bool, pairs: usize, other_busy: bool) -> bool {
    is_m5 && pairs > 1 && other_busy
}

/// On base M5 (`G17G`, J813/J704), a render's tiling pass must wait for all
/// in-flight compute work of its own queue; otherwise overlapping fragment,
/// compute, and subsequent tiling hits an ISP parameter-fetch read fault on
/// tiler heap memory.
pub(crate) const fn sksm_ta_waits_all_queue_compute(spec: &ChipSpec) -> bool {
    spec.is_j813_forms() && !spec.is_hal400()
}

/// Steers dependent M5 renders onto the newest still-live producer's pair via
/// [`RenderLog::latest_pair`], keeping `m5_same_pair_order` TA-over-3D overlap
/// active and leaving the sibling pair idle (`other_busy == false`) until
/// `render_depth` is reached.
///
/// Explicit live attachment overlap takes priority. Already-retired marks are
/// ignored so a dependent render joins a still-running producer instead of a
/// retired sibling pair, and when the entire prefix has retired `None` is
/// returned so normal placement applies. Truly independent renders
/// (`ta_prior_render == 0 && frag_prior_render == 0`) and non-M5 queues return
/// `None` so existing multi-pair spreading is preserved.
pub(crate) fn m5_dep_render_join(
    is_m5: bool,
    log: &RenderLog,
    retired: [u64; RENDER_PAIRS_MAX],
    cmd: &DecodedCmd,
    overlap: Option<usize>,
) -> Option<usize> {
    if overlap.is_some() {
        return overlap;
    }
    if !is_m5 || !render_covered(cmd) {
        return None;
    }
    log.latest_pair(render_prefix_target(cmd), retired)
}

pub(super) const RENDER_SIBLING_BACKLOG: usize = 1;
pub(crate) fn render_pair(
    pairs: &[(usize, u64, bool)], depth: usize, join: Option<usize>, spread: bool,
) -> usize {
    if let Some(p) = join.filter(|&p| p < pairs.len()) {
        if pairs[p].0 < depth { return p; }
        return pairs.iter().enumerate().filter(|&(i, q)| i != p && q.0 < depth)
            .min_by_key(|&(i, q)| (q.0, u64::MAX - q.1, i)).map_or(p, |(i, _)| i);
    }
    if spread && pairs.len() > 1 {
        return pairs.iter().enumerate().min_by_key(|&(i, p)| (p.0, p.1, i)).map_or(0, |(i, _)| i);
    }
    let busy = || { pairs.iter().enumerate().filter(|(_, p)| p.0 != 0 && p.0 < depth) };
    if pairs.len() > 1 {
        if pairs.iter().any(|p| p.2) {
            if let Some((i, p)) = busy().min_by_key(|&(i, p)| (p.0, u64::MAX - p.1, i)) {
                if p.0 <= RENDER_SIBLING_BACKLOG { return i; }
            }
        } else if let Some((i, _)) = busy().max_by_key(|&(i, p)| (p.0, p.1, i)) { return i; }
    }
    if let Some((i, _)) = pairs.iter().enumerate().filter(|(_, p)| p.0 == 0)
        .max_by_key(|&(i, p)| (p.1, usize::MAX - i)) {
        return i;
    }
    pairs.iter().enumerate().min_by_key(|&(i, p)| (p.0, u64::MAX - p.1, i)).map_or(0, |(i, _)| i)
}

#[derive(Clone, Copy)]
pub(crate) struct Footprint {
    pub(super) ranges: ring::Attachments,
    pub(super) whole: bool,
    pub(super) objects: crate::vm::ObjectSpans,
}

impl Footprint {
    /// Fills `self` from `cmd`. `objects` populates `self.objects` for the named ranges.
    #[inline]
    fn fill_from_cmd(
        &mut self, cmd: &ring::DecodedCmd,
        objects: impl FnOnce(&[(u64, u64)], &mut crate::vm::ObjectSpans),
    ) {
        let count = cmd.attachments.count;
        self.ranges.count = count;
        if count != 0 {
            self.ranges.ranges[..count].copy_from_slice(&cmd.attachments.ranges[..count]);
        }
        self.whole = cmd.render.render_flags
            & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS != 0;
        objects(&cmd.attachments.ranges[..count], &mut self.objects);
    }

    pub(crate) fn empty() -> Self {
        Self {
            ranges: ring::Attachments {
                ranges: [(0, 0); ring::MAX_ATTACHMENTS],
                count: 0,
            },
            whole: false,
            objects: crate::vm::ObjectSpans::empty(),
        }
    }

    #[inline(never)]
    pub(crate) fn new_scratch() -> Result<KBox<Self>> {
        Ok(KBox::new(Self::empty(), GFP_KERNEL)?)
    }

    #[inline(never)]
    pub(crate) fn fill_empty(&mut self, ranges: ring::Attachments) {
        self.ranges.count = ranges.count;
        if ranges.count != 0 {
            self.ranges.ranges[..ranges.count].copy_from_slice(&ranges.ranges[..ranges.count]);
        }
        self.whole = false;
        self.objects.reset_empty();
    }

    #[inline(never)]
    pub(crate) fn fill_in_vm(&mut self, cmd: &ring::DecodedCmd, vm: &Vm) {
        self.fill_from_cmd(cmd, |ranges, objects| vm.fill_attachment_objects(ranges, objects));
    }

    #[inline]
    pub(crate) fn copy_into(&self, dst: &mut Self) {
        let count = self.ranges.count;
        dst.ranges.count = count;
        if count != 0 {
            dst.ranges.ranges[..count].copy_from_slice(&self.ranges.ranges[..count]);
        }
        dst.whole = self.whole;
        self.objects.copy_into(&mut dst.objects);
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn of(cmd: &ring::DecodedCmd) -> Option<Self> {
        if cmd.attachments.count == 0 {
            return None;
        }
        let mut fp = Self::empty();
        fp.fill_from_cmd(cmd, |_, objects| objects.reset_empty());
        Some(fp)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn with_objects(ranges: ring::Attachments, objects: crate::vm::ObjectSpans) -> Self {
        Self { ranges, whole: false, objects }
    }

    pub(crate) fn overlaps(&self, other: &Self) -> bool {
        let mine = &self.ranges.ranges[..self.ranges.count];
        let theirs = &other.ranges.ranges[..other.ranges.count];
        if mine.iter().any(|a| theirs.iter().any(|b| a.0 < b.1 && b.0 < a.1)) {
            return true;
        }
        if self.objects.unresolved_fast || other.objects.unresolved_fast {
            if self.objects.unresolved_fast && other.objects.unresolved_fast {
                return self.objects.alias_epoch != other.objects.alias_epoch;
            }
            // One footprint skipped object resolution while the other ran under an active alias
            // window: fail closed whenever the resolved side carries backing object spans.
            let resolved = if self.objects.unresolved_fast {
                &other.objects
            } else {
                &self.objects
            };
            return resolved.any;
        }
        if self.objects.any && other.objects.any {
            if self.objects.overflow || other.objects.overflow { return true; }
            let my_objs = &self.objects.spans[..self.objects.count];
            let their_objs = &other.objects.spans[..other.objects.count];
            return my_objs.iter().any(|a| {
                their_objs.iter().any(|b| a.object == b.object && a.start < b.end && b.start < a.end)
            });
        }
        false
    }
}

#[derive(Clone, Copy)]
pub(crate) struct LiveRender {
    pub(crate) stamp: u64,
    pub(crate) seq: u64,
    pub(crate) ord: u64,
    pub(crate) fs_kick: (u32, u64),
    pub(crate) footprint: Footprint,
}

// HAL200 has no same-pair fragment dependency class for split passes. For
// each physical ring one wait on the last required fragment also orders
// all earlier fragments. A prefix does not cover later attachment aliases.
// An omitted attachment list supplies no proof that tile stores are disjoint.
pub(super) fn hal200_fragment_wait(
    pair: &[Option<LiveRender>], retired: u64, prefix: u64, footprint: &Footprint,
) -> Option<((u32, u64), u64)> {
    pair.iter().flatten().filter(|e| e.stamp > retired).filter(|e| {
        (prefix != 0 && e.ord <= prefix)
            || footprint.ranges.count == 0
            || e.footprint.ranges.count == 0
            || footprint.overlaps(&e.footprint)
    }).max_by_key(|e| e.stamp).map(|e| (e.fs_kick, e.stamp))
}

pub(super) fn prior_fragment(
    live: &[Option<LiveRender>], footprint: &Footprint, retired: u64, stamp: u64, single_pair: bool,
) -> Option<(u32, u64)> {
    for prev in (retired.saturating_add(1)..stamp).rev().take(live.len()) {
        if let Some(entry) = &live[prev as usize % live.len()] {
            if single_pair && footprint.whole && entry.footprint.whole { continue; }
            if entry.stamp == prev && footprint.overlaps(&entry.footprint) {
                return Some(entry.fs_kick);
            }
        }
    }
    None
}

pub(crate) fn render_join<'a>(
    footprint: &Footprint, live: impl IntoIterator<Item = (usize, u64, &'a Footprint)>,
) -> Option<usize> {
    let mut newest: [Option<u64>; RENDER_PAIRS_MAX] = [None; RENDER_PAIRS_MAX];
    for (pair, seq, other) in live {
        if footprint.overlaps(other) {
            newest[pair] = Some(newest[pair].map_or(seq, |s| s.max(seq)));
        }
    }
    newest.iter().enumerate().filter_map(|(pair, seq)| seq.map(|s| (s, pair)))
        .max().map(|(_, pair)| pair)
}

pub(crate) fn clear_live_render_pair(live: &mut [Option<LiveRender>], pair: usize, pairs: usize) {
    let per_pair = render_depth(true, pairs);
    if pair < pairs {
        if let Some(slot) = live.get_mut(pair * per_pair..(pair + 1) * per_pair) {
            slot.fill(None);
        }
    }
}

pub(crate) fn find_live_render_overlap(
    live: &[Option<LiveRender>], pairs: usize, retired: [u64; RENDER_PAIRS_MAX],
    footprint: &Footprint, pair: Option<usize>, after: u64,
) -> Option<(usize, (u32, u64), u64)> {
    let per_pair = render_depth(true, pairs);
    let entries = live.iter().enumerate().filter_map(|(i, e)| {
        let p = i / per_pair;
        if p >= pairs || p >= RENDER_PAIRS_MAX { return None; }
        e.as_ref().filter(|e| {
                pair.is_none_or(|want| want == p) && e.stamp > retired[p] && uncovered(e.ord, after)
            }).map(|e| (p, e))
    });
    let join = render_join(footprint, entries.clone().map(|(p, e)| (p, e.seq, &e.footprint)))?;
    entries.filter(|(p, e)| *p == join && footprint.overlaps(&e.footprint))
        .max_by_key(|(_, e)| e.seq).map(|(p, e)| (p, e.fs_kick, e.ord))
}

pub(crate) const fn classic_render_claim_at_kick(has_pair: bool, has_claim: bool) -> bool {
    !has_pair && !has_claim
}

#[derive(Clone, Copy, Default)]
pub(crate) struct ComputeVisibility {
    pub(super) last_unflushed: Option<u64>,
}

impl ComputeVisibility {
    pub(crate) fn publish(&mut self, stamp: u64, visible: bool) {
        if !visible { self.last_unflushed = Some(stamp); }
    }
    pub(crate) fn pending(&self, slot: &StampSlot) -> Option<Fence> {
        let stamp = self.last_unflushed?;
        if stamp <= slot.retired_lockless() { return None; }
        slot.pending_fence(stamp)
    }
}

/// The compute a Classic queue published itself: its stamp slot holds that of every queue on the
/// pipe.
#[derive(Default)]
pub(crate) struct OwnCompute {
    pub(super) newest: u64,
    pub(super) timestamps: u64,
}

impl OwnCompute {
    /// Only a stamp that is not rolled back counts, as the next command takes that one again.
    pub(crate) fn publish(&mut self, stamp: u64, timestamps: bool) {
        self.newest = stamp;
        if timestamps { self.timestamps = stamp; }
    }
    pub(crate) fn pending(&self, slot: &StampSlot) -> Option<Fence> {
        slot.pending_fence(self.newest)
    }
    pub(crate) fn timestamps_writer(&self, slot: &StampSlot) -> Option<Fence> {
        slot.pending_fence(self.timestamps)
    }
    /// The user stamp value that completes the newest one.
    pub(crate) fn target(&self) -> u32 { (self.newest as u32).wrapping_mul(0x100) }
    /// What other queues wait for in firmware to have the newest one done. Waits for one ring
    /// merge to the latest ([`fw_wait_merge`]), so it tells of the timestamps that the host has
    /// yet to write for any queue on the ring.
    pub(crate) fn source(&self, slot: &StampSlot, qid: u32, vm: u32, gen: u64) -> FwSource {
        FwSource {
            qid, ts: u64::from(self.target()), render: false, vm, gen,
            has_host_ts: slot.host_timestamps_pending(),
        }
    }
}

pub(crate) const RENDER_LOG: usize = 128;
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct RenderMark {
    pub(crate) seq: u64,
    pub(crate) kick: u64,
    pub(crate) stamp: u64,
    pub(crate) pair: u8,
    pub(crate) initbm: bool,
}

impl RenderMark {
    pub(crate) const fn classic_target(self) -> u32 { (self.kick as u32).wrapping_mul(0x100) }
    pub(super) const EMPTY: Self = Self { seq: 0, kick: 0, stamp: 0, pair: 0, initbm: false };
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Through {
    Nothing,
    At(RenderMark),
    Newest,
}

#[derive(Clone, Copy)]
struct EvictedLane {
    seq: u64,
    stamp: u64,
    kick: u64,
}

impl EvictedLane {
    const EMPTY: Self = Self { seq: 0, stamp: 0, kick: 0 };
}

pub(crate) struct RenderLog {
    pub(super) marks: KVec<RenderMark>,
    pub(super) newest: u64,
    evicted: KBox<[EvictedLane; RENDER_PAIRS_MAX]>,
}

impl RenderLog {
    #[inline(never)]
    pub(crate) fn new() -> Result<Self> {
        let mut marks = KVec::with_capacity(RENDER_LOG, GFP_KERNEL)?;
        for _ in 0..RENDER_LOG {
            marks.push_within_capacity(RenderMark::EMPTY).map_err(|_| ENOMEM)?;
        }
        let evicted = KBox::new([EvictedLane::EMPTY; RENDER_PAIRS_MAX], GFP_KERNEL)?;
        Ok(Self { marks, newest: 0, evicted })
    }
    fn note_evicted(&mut self, m: RenderMark) {
        if let Some(ev) = self.evicted.get_mut(usize::from(m.pair)) {
            ev.seq = ev.seq.max(m.seq);
            ev.stamp = ev.stamp.max(m.stamp);
            ev.kick = ev.kick.max(m.kick);
        }
    }
    pub(crate) fn note(&mut self, m: RenderMark) {
        if m.seq == 0 { return; }
        let i = (m.seq % RENDER_LOG as u64) as usize;
        let displaced = if let Some(e) = self.marks.get_mut(i) {
            if e.seq <= m.seq {
                let old = *e;
                *e = m;
                (old.seq != 0 && (old.seq < m.seq || old.pair != m.pair)).then_some(old)
            } else {
                Some(m)
            }
        } else {
            None
        };
        if let Some(old) = displaced {
            self.note_evicted(old);
        }
        self.newest = self.newest.max(m.seq);
    }
    pub(crate) fn render_wait(
        &self, target: u64, pair: usize, last: Option<(u32, u64)>, overlap: Option<(u32, u64)>,
    ) -> Option<(u32, u64)> {
        if overlap.is_some() && overlap == last { return last; }
        overlap.max(fs_kick_through(last, self.through(target, pair)))
    }
    pub(crate) fn clear_pair(&mut self, pair: usize) {
        for m in self.marks.iter_mut() {
            if m.seq != 0 && usize::from(m.pair) == pair {
                *m = RenderMark::EMPTY;
            }
        }
        if let Some(ev) = self.evicted.get_mut(pair) {
            *ev = EvictedLane::EMPTY;
        }
    }
    fn has_hidden_pair(&self, pair: usize, floor: u64) -> (bool, u64, u64) {
        let ev = self.evicted.get(pair).copied().unwrap_or(EvictedLane::EMPTY);
        let mut hidden = ev.seq != 0;
        let mut max_stamp = ev.stamp;
        let mut max_kick = ev.kick;
        for m in self.marks.iter() {
            if m.seq != 0 && m.seq <= floor && usize::from(m.pair) == pair {
                hidden = true;
                max_stamp = max_stamp.max(m.stamp);
                max_kick = max_kick.max(m.kick);
            }
        }
        (hidden, max_stamp, max_kick)
    }
    pub(crate) fn through(&self, target: u64, pair: usize) -> Through {
        if target == 0 { return Through::Nothing; }
        let floor = self.newest.saturating_sub(RENDER_LOG as u64);
        let at = self.marks
            .iter().filter(|m| m.seq > floor && m.seq <= target && usize::from(m.pair) == pair)
            .max_by_key(|m| m.seq);
        match at {
            Some(m) => Through::At(*m),
            None => {
                let (hidden, _, _) = self.has_hidden_pair(pair, floor);
                if hidden { Through::Newest } else { Through::Nothing }
            }
        }
    }
    pub(crate) fn through_live(&self, target: u64, pair: usize, retired: u64) -> Through {
        if target == 0 { return Through::Nothing; }
        let floor = self.newest.saturating_sub(RENDER_LOG as u64);
        let at = self.marks
            .iter().filter(|m| m.seq > floor && m.seq <= target && usize::from(m.pair) == pair)
            .max_by_key(|m| m.seq);
        match at {
            Some(m) if m.stamp <= retired => Through::Nothing,
            Some(m) => Through::At(*m),
            None => {
                let (hidden, max_stamp, _) = self.has_hidden_pair(pair, floor);
                if hidden && max_stamp > retired { Through::Newest } else { Through::Nothing }
            }
        }
    }
    pub(crate) fn through_live_kick(
        &self, target: u64, pair: usize, retired_kick: u64,
    ) -> Through {
        if target == 0 { return Through::Nothing; }
        let floor = self.newest.saturating_sub(RENDER_LOG as u64);
        let at = self.marks
            .iter().filter(|m| m.seq > floor && m.seq <= target && usize::from(m.pair) == pair)
            .max_by_key(|m| m.seq);
        match at {
            Some(m) if m.kick <= retired_kick => Through::Nothing,
            Some(m) => Through::At(*m),
            None => {
                let (hidden, _, max_kick) = self.has_hidden_pair(pair, floor);
                if hidden && max_kick > retired_kick { Through::Newest } else { Through::Nothing }
            }
        }
    }
    pub(crate) fn latest_pair(
        &self,
        target: u64,
        retired: [u64; RENDER_PAIRS_MAX],
    ) -> Option<usize> {
        if target == 0 {
            return None;
        }
        let floor = self.newest.saturating_sub(RENDER_LOG as u64);
        self.marks
            .iter()
            .filter(|m| {
                m.seq > floor
                    && m.seq <= target
                    && retired.get(usize::from(m.pair)).is_some_and(|&r| m.stamp > r)
            })
            .max_by_key(|m| m.seq)
            .map(|m| usize::from(m.pair))
    }
}

pub(crate) fn fs_kick_through(last: Option<(u32, u64)>, through: Through) -> Option<(u32, u64)> {
    match through {
        Through::Nothing => None,
        Through::At(m) => last.map(|(qid, ts)| (qid, ts.min(m.kick))),
        Through::Newest => last,
    }
}

pub(crate) fn render_compute_hold(
    cmd: &DecodedCmd, published: u64, replay_from: Option<u64>,
) -> Option<KeepReason> {
    let (ta, frag) = ring::render_compute_targets(cmd);
    let target = ta.max(frag)?;
    if target > published {
        Some(KeepReason::Barrier)
    } else if replay_from.is_some_and(|first| target >= first) {
        Some(KeepReason::Replay)
    } else { None }
}

pub(crate) const COMPUTE_LOG: usize = 128;
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct ComputeMark {
    pub(crate) seq: u64,
    pub(crate) kick: u64,
    pub(crate) stamp: u64,
    pub(crate) ch: u8,
}

impl ComputeMark {
    pub(crate) const fn classic_target(self) -> u32 { (self.kick as u32).wrapping_mul(0x100) }
    pub(super) const EMPTY: Self = Self { seq: 0, kick: 0, stamp: 0, ch: 0 };
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum CompThrough {
    Nothing,
    At(ComputeMark),
    Newest,
}

pub(crate) struct ComputeLog {
    pub(super) marks: KVec<ComputeMark>,
    pub(super) newest: u64,
    evicted: KBox<[EvictedLane; COMPUTE_CHANNELS_MAX]>,
}

impl ComputeLog {
    #[inline(never)]
    pub(crate) fn new() -> Result<Self> {
        let mut marks = KVec::with_capacity(COMPUTE_LOG, GFP_KERNEL)?;
        for _ in 0..COMPUTE_LOG {
            marks.push_within_capacity(ComputeMark::EMPTY).map_err(|_| ENOMEM)?;
        }
        let evicted = KBox::new([EvictedLane::EMPTY; COMPUTE_CHANNELS_MAX], GFP_KERNEL)?;
        Ok(Self { marks, newest: 0, evicted })
    }
    fn note_evicted(&mut self, m: ComputeMark) {
        if let Some(ev) = self.evicted.get_mut(usize::from(m.ch)) {
            ev.seq = ev.seq.max(m.seq);
            ev.stamp = ev.stamp.max(m.stamp);
            ev.kick = ev.kick.max(m.kick);
        }
    }
    pub(crate) fn note(&mut self, m: ComputeMark) {
        if m.seq == 0 { return; }
        let i = (m.seq % COMPUTE_LOG as u64) as usize;
        let displaced = if let Some(e) = self.marks.get_mut(i) {
            if e.seq <= m.seq {
                let old = *e;
                *e = m;
                (old.seq != 0 && (old.seq < m.seq || old.ch != m.ch)).then_some(old)
            } else {
                Some(m)
            }
        } else {
            None
        };
        if let Some(old) = displaced {
            self.note_evicted(old);
        }
        self.newest = self.newest.max(m.seq);
    }
    pub(crate) fn clear_ch(&mut self, ch: usize) {
        for m in self.marks.iter_mut() {
            if m.seq != 0 && usize::from(m.ch) == ch {
                *m = ComputeMark::EMPTY;
            }
        }
        if let Some(ev) = self.evicted.get_mut(ch) {
            *ev = EvictedLane::EMPTY;
        }
    }
    fn has_hidden_ch(&self, ch: usize, floor: u64) -> (bool, u64, u64) {
        let ev = self.evicted.get(ch).copied().unwrap_or(EvictedLane::EMPTY);
        let mut hidden = ev.seq != 0;
        let mut max_stamp = ev.stamp;
        let mut max_kick = ev.kick;
        for m in self.marks.iter() {
            if m.seq != 0 && m.seq <= floor && usize::from(m.ch) == ch {
                hidden = true;
                max_stamp = max_stamp.max(m.stamp);
                max_kick = max_kick.max(m.kick);
            }
        }
        (hidden, max_stamp, max_kick)
    }
    pub(crate) fn compute_prior(&self, seq: u64, back: u64, ch: usize) -> CompThrough {
        if back == 1 { return CompThrough::Newest; }
        match ring::compute_target(back, seq.saturating_sub(1)) {
            Some(target) => self.through(target, ch),
            None => CompThrough::Nothing,
        }
    }
    pub(crate) fn through(&self, target: u64, ch: usize) -> CompThrough {
        if target == 0 { return CompThrough::Nothing; }
        let floor = self.newest.saturating_sub(COMPUTE_LOG as u64);
        let at = self.marks
            .iter().filter(|m| m.seq > floor && m.seq <= target && usize::from(m.ch) == ch)
            .max_by_key(|m| m.kick);
        match at {
            Some(m) => CompThrough::At(*m),
            None => {
                let (hidden, _, _) = self.has_hidden_ch(ch, floor);
                if hidden { CompThrough::Newest } else { CompThrough::Nothing }
            }
        }
    }
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn through_live(&self, target: u64, ch: usize, retired: u64) -> CompThrough {
        if target == 0 { return CompThrough::Nothing; }
        let floor = self.newest.saturating_sub(COMPUTE_LOG as u64);
        let at = self.marks
            .iter().filter(|m| m.seq > floor && m.seq <= target && usize::from(m.ch) == ch)
            .max_by_key(|m| m.kick);
        match at {
            Some(m) if m.stamp <= retired => CompThrough::Nothing,
            Some(m) => CompThrough::At(*m),
            None => {
                let (hidden, max_stamp, _) = self.has_hidden_ch(ch, floor);
                if hidden && max_stamp > retired {
                    CompThrough::Newest
                } else {
                    CompThrough::Nothing
                }
            }
        }
    }
    pub(crate) fn through_live_kick(
        &self, target: u64, ch: usize, retired_kick: u64,
    ) -> CompThrough {
        if target == 0 { return CompThrough::Nothing; }
        let floor = self.newest.saturating_sub(COMPUTE_LOG as u64);
        let at = self.marks
            .iter().filter(|m| m.seq > floor && m.seq <= target && usize::from(m.ch) == ch)
            .max_by_key(|m| m.kick);
        match at {
            Some(m) if m.kick <= retired_kick => CompThrough::Nothing,
            Some(m) => CompThrough::At(*m),
            None => {
                let (hidden, _, max_kick) = self.has_hidden_ch(ch, floor);
                if hidden && max_kick > retired_kick {
                    CompThrough::Newest
                } else {
                    CompThrough::Nothing
                }
            }
        }
    }
}

pub(crate) fn resolve_classic_comp_bar(
    comp_log: &ComputeLog, target_seq: u64, in_flight: bool,
    pipe_info: Option<(u64, u32, u32)>, retired_kick: u64,
) -> Option<(u64, u32, u32, u64)> {
    if !in_flight { return None; }
    let (va, last_target, ev) = pipe_info?;
    match comp_log.through_live_kick(target_seq, 0, retired_kick) {
        CompThrough::Nothing => None,
        CompThrough::At(m) => {
            (m.kick > retired_kick).then_some((va, m.classic_target(), ev, m.kick))
        }
        CompThrough::Newest => Some((va, last_target, ev, u64::MAX)),
    }
}

pub(crate) fn comp_kick_through(
    last: Option<(u32, u64)>, through: CompThrough,
) -> Option<(u32, u64)> {
    match through {
        CompThrough::Nothing => None,
        CompThrough::At(m) => last.map(|(qid, ts)| (qid, ts.min(m.kick))),
        CompThrough::Newest => last,
    }
}

#[allow(clippy::too_many_arguments)]
pub(crate) fn resolve_render_compute_deps(
    comp_log: &ComputeLog, prior_comp_kicks: &[Option<(u32, u64)>; COMPUTE_CHANNELS_MAX],
    ta_target: Option<u64>, frag_target: Option<u64>, promote_frag_to_ta: bool, dep_class: u64,
    ta_out: &mut [(u32, u64, u64)], fs_out: &mut [(u32, u64, u64)],
) -> (usize, usize) {
    let eff_ta = if promote_frag_to_ta { ta_target.max(frag_target) } else { ta_target };
    let mut ta_n = 0usize;
    let mut fs_n = 0usize;
    for (ch, &last) in prior_comp_kicks.iter().enumerate() {
        let Some((qid, latest_ts)) = last else { continue; };
        let ta_kick = eff_ta.and_then(|t| {
            let through =
                if t == u64::MAX { CompThrough::Newest } else { comp_log.through(t, ch) };
            comp_kick_through(Some((qid, latest_ts)), through)
        });
        if let Some((cqid, cts)) = ta_kick {
            if let Some(slot) = ta_out.get_mut(ta_n) {
                *slot = (cqid, cts, dep_class);
                ta_n += 1;
            }
        }
        if !promote_frag_to_ta && frag_target > ta_target {
            if let Some((cqid, cts)) = frag_target
                .and_then(|t| comp_kick_through(Some((qid, latest_ts)), comp_log.through(t, ch))) {
                if ta_kick.is_none_or(|(_, tk)| cts > tk) {
                    if let Some(slot) = fs_out.get_mut(fs_n) {
                        *slot = (cqid, cts, dep_class);
                        fs_n += 1;
                    }
                }
            }
        }
    }
    (ta_n, fs_n)
}

pub(crate) fn surviving_kick(last: Option<(u32, u64)>, kept: Option<u64>) -> Option<(u32, u64)> {
    last.zip(kept).map(|((qid, _), ts)| (qid, ts))
}

pub(crate) fn g17p_uncovered_render_fence(
    slot: &StampSlot, last_kick: Option<(u32, u64)>, through: Through,
) -> Option<Fence> {
    match through {
        Through::Nothing => None,
        Through::At(m) => {
            if last_kick.is_some_and(|(_, ts)| ts >= m.kick)
                && !slot.has_recovery_cancelled_through(m.stamp)
            {
                return None;
            }
            slot.pending_fence(m.stamp)
        }
        Through::Newest => {
            if last_kick.is_some() && !slot.has_recovery_cancelled() {
                return None;
            }
            slot.latest_pending()
        }
    }
}

pub(crate) fn g17p_uncovered_compute_fence(
    slot: &StampSlot, last_kick: Option<(u32, u64)>, through: CompThrough,
) -> Option<Fence> {
    match through {
        CompThrough::Nothing => None,
        CompThrough::At(m) => {
            if last_kick.is_some_and(|(_, ts)| ts >= m.kick)
                && !slot.has_recovery_cancelled_through(m.stamp)
            {
                return None;
            }
            slot.pending_fence(m.stamp)
        }
        CompThrough::Newest => {
            if last_kick.is_some() && !slot.has_recovery_cancelled() {
                return None;
            }
            slot.latest_pending()
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum G17pWaitAction {
    Watch,
    PollLater,
    FailKeptCompute,
    FailCancelledDrain,
}

pub(crate) fn g17p_wait_action(
    waiting_drain: bool, live_uncovered: bool, kept_compute: bool, now: u64, kept_at: u64,
    drain_since: &mut u64,
) -> G17pWaitAction {
    if kept_compute {
        *drain_since = 0;
        return if now.saturating_sub(kept_at) < KEPT_COMPUTE_NS {
            G17pWaitAction::PollLater
        } else {
            G17pWaitAction::FailKeptCompute
        };
    }
    if !waiting_drain || live_uncovered {
        *drain_since = 0;
        return G17pWaitAction::Watch;
    }
    if *drain_since == 0 || *drain_since < kept_at {
        *drain_since = now;
        return G17pWaitAction::PollLater;
    }
    if now.saturating_sub(*drain_since) < KEPT_COMPUTE_NS {
        G17pWaitAction::PollLater
    } else {
        *drain_since = 0;
        G17pWaitAction::FailCancelledDrain
    }
}

pub(crate) fn next_wait_gated(
    gate: &mut Option<Fence>, gate_fails: bool, waits: &mut KVec<Fence>, failed: &mut bool,
) -> Option<Fence> {
    if let Some(f) = gate.as_ref() {
        if !shim::fence_is_signaled(f.raw()) { return Some(f.clone()); }
        if gate_fails {
            *failed |= shim::fence_error(f.raw()) < 0;
        }
        *gate = None;
    }
    while let Some(f) = waits.last() {
        if !shim::fence_is_signaled(f.raw()) { return Some(f.clone()); }
        *failed |= shim::fence_error(f.raw()) < 0;
        waits.pop();
    }
    None
}

pub(crate) fn next_wait(
    gate: &mut Option<Fence>, waits: &mut KVec<Fence>, failed: &mut bool,
) -> Option<Fence> {
    next_wait_gated(gate, false, waits, failed)
}
