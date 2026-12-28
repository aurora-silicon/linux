// SPDX-License-Identifier: GPL-2.0-only

//! VM mapping RB-tree, attachment/timestamp vmap cache, coalesced TLBI, and PT reclaim.

use super::*;

/// Backing GEM object identity and clipped byte range `[start, end)` covered by a render
/// attachment VA interval, used by `Footprint::overlaps()` to order same-VM aliases mapped at
/// disjoint VAs (drm/asahi #5645).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) struct ObjSpan {
    pub(crate) object: usize,
    pub(crate) start: u64,
    pub(crate) end: u64,
}

pub(crate) const MAX_FOOTPRINT_OBJECTS: usize = 16;

#[derive(Clone, Copy)]
pub(crate) struct ObjectSpans {
    pub(crate) spans: [ObjSpan; MAX_FOOTPRINT_OBJECTS],
    pub(crate) count: usize,
    pub(crate) any: bool,
    pub(crate) overflow: bool,
}

impl ObjectSpans {
    pub(crate) const fn empty() -> Self {
        Self {
            spans: [ObjSpan { object: 0, start: 0, end: 0 }; MAX_FOOTPRINT_OBJECTS],
            count: 0,
            any: false,
            overflow: false,
        }
    }

    pub(crate) fn push(&mut self, object: usize, start: u64, end: u64) {
        if end <= start { return; }
        self.any = true;
        if let Some(slot) = self.spans.get_mut(self.count) {
            *slot = ObjSpan { object, start, end };
            self.count += 1;
        } else {
            self.overflow = true;
        }
    }
}

pub(crate) struct VmMapping {
    pub(crate) size: u64,
    pub(crate) bo_offset: u64,
    pub(crate) prot: u32,
    pub(crate) single_page: bool,
    pub(crate) allow_cont: bool,
    pub(crate) evicted: bool,
    pub(crate) _bo: Option<ARef<AuroraBo>>,
}

impl VmMapping {
    fn tail_from(&self, start: u64, end: u64, at: u64) -> Self {
        Self {
            size: end - at,
            bo_offset: if self.single_page {
                self.bo_offset
            } else {
                self.bo_offset.saturating_add(at - start)
            },
            prot: self.prot,
            single_page: self.single_page,
            allow_cont: false,
            evicted: self.evicted,
            _bo: self._bo.clone(),
        }
    }
}

pub(super) type MapNode = RBTreeNodeReservation<u64, VmMapping>;

pub(super) const SPARE_MAP_NODES: usize = 16;

pub(super) fn reserve_map_nodes(nodes: &mut KVec<MapNode>, target: usize) -> Result {
    if nodes.len() >= target {
        return Ok(());
    }
    nodes.reserve(target - nodes.len(), GFP_KERNEL_ACCOUNT)?;
    while nodes.len() < target {
        if shim::cond_resched_or_fatal() {
            return Err(EINTR);
        }
        let node = MapNode::new(GFP_KERNEL_ACCOUNT)?;
        if let Err(PushError(node)) = nodes.push_within_capacity(node) {
            drop(node);
            return Err(ENOMEM);
        }
    }
    Ok(())
}

pub(crate) struct Mappings {
    pub(super) tree: RBTree<u64, VmMapping>,
    spare: KVec<MapNode>,
}

impl Mappings {
    /// Follow the cached unmap sequence for all live aliases of one BO.
    /// Keep logical protections intact for restore. Already displaced aliases
    /// point at scratch and must not be rewritten during a subsequent scan.
    pub(crate) fn displace(
        &mut self, pt: &mut PgTable, scratch: u64, selected: impl Fn(&VmMapping) -> bool,
        flush: impl Fn(),
    ) {
        let cached = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let rw = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let mut vas = [0u64; 8];
        let mut n = 0usize;
        let mut overflow = false;
        let mut downgraded = false;
        for (&va, m) in self.tree.iter() {
            if !m.evicted && selected(m) {
                if n < vas.len() {
                    vas[n] = va;
                    n += 1;
                } else {
                    overflow = true;
                }
                if m.prot & cached != 0 {
                    pt.reprot_user(va, m.size, m.prot & !cached);
                    downgraded = true;
                }
            }
        }
        if n == 0 {
            return;
        }
        if downgraded {
            flush();
            let _ = pt.take_need_full_tlbi();
        }
        if !overflow {
            for &va in &vas[..n] {
                if let Some(m) = self.tree.get(&va) {
                    pt.clear_range(va, m.size);
                }
            }
            flush();
            let _ = pt.take_need_full_tlbi();
            for &va in &vas[..n] {
                if let Some(m) = self.tree.get_mut(&va) {
                    pt.write_user_with_cont(va, m.size, rw, false, |_| scratch);
                    m.evicted = true;
                }
            }
            flush();
            let _ = pt.take_need_full_tlbi();
            return;
        }

        for (&va, m) in self.tree.iter() {
            if !m.evicted && selected(m) {
                pt.clear_range(va, m.size);
            }
        }
        flush();
        let _ = pt.take_need_full_tlbi();
        for (&va, m) in self.tree.iter_mut() {
            if !m.evicted && selected(m) {
                pt.write_user_with_cont(va, m.size, rw, false, |_| scratch);
                m.evicted = true;
            }
        }
        flush();
        let _ = pt.take_need_full_tlbi();
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new() -> Self {
        Self {
            tree: RBTree::new(),
            spare: KVec::new(),
        }
    }

    pub(crate) fn with_spare_capacity(cap: usize, gfp: kernel::alloc::Flags) -> Result<Self> {
        Ok(Self {
            tree: RBTree::new(),
            spare: KVec::with_capacity(cap, gfp)?,
        })
    }

    #[inline]
    pub(crate) fn spare_len(&self) -> usize {
        self.spare.len()
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn reserve(&mut self, inserts: usize, gfp: kernel::alloc::Flags) -> Result {
        if self.spare.len() >= inserts {
            return Ok(());
        }
        self.spare.reserve(inserts.max(SPARE_MAP_NODES) - self.spare.len(), gfp)?;
        while self.spare.len() < inserts {
            let node = MapNode::new(gfp)?;
            if let Err(PushError(node)) = self.spare.push_within_capacity(node) {
                drop(node);
                return Err(ENOMEM);
            }
        }
        Ok(())
    }

    pub(crate) fn trim(&mut self) {
        self.spare.truncate(SPARE_MAP_NODES);
    }

    pub(crate) fn absorb_spare(&mut self, extra: &mut KVec<MapNode>) {
        while self.spare.len() < SPARE_MAP_NODES {
            let Some(node) = extra.pop() else {
                break;
            };
            if let Err(PushError(node)) = self.spare.push_within_capacity(node) {
                let _ = extra.push_within_capacity(node);
                break;
            }
        }
    }

    fn last_at_or_before(&self, va: u64) -> Option<u64> {
        match self.tree.cursor_lower_bound(&va) {
            Some(c) if *c.current().0 == va => Some(va),
            Some(c) => c.peek_prev().map(|(k, _)| *k),
            None => self.tree.cursor_back().map(|c| *c.current().0),
        }
    }

    #[inline]
    fn start_before(&self, va: u64) -> Option<u64> {
        self.last_at_or_before(va.checked_sub(1)?)
    }

    pub(crate) fn find(&self, va: u64) -> Option<(u64, &VmMapping)> {
        let start = self.last_at_or_before(va)?;
        let m = self.tree.get(&start)?;
        (start.saturating_add(m.size) > va).then_some((start, m))
    }

    pub(crate) fn for_each_overlapping(
        &mut self, va: u64, size: u64, mut f: impl FnMut(u64, &VmMapping),
    ) {
        if self.tree.is_empty() || size == 0 {
            return;
        }
        let end = va.saturating_add(size);
        let mut cur = self.tree.cursor_lower_bound_mut(&va);
        match cur {
            Some(ref c) => {
                if let Some((&prev_va, prev_m)) = c.peek_prev() {
                    if prev_va.saturating_add(prev_m.size) > va {
                        f(prev_va, prev_m);
                    }
                }
            }
            None => {
                if let Some(c) = self.tree.cursor_back_mut() {
                    let (&prev_va, prev_m) = c.current();
                    if prev_va.saturating_add(prev_m.size) > va {
                        f(prev_va, prev_m);
                    }
                }
                return;
            }
        }
        while let Some(c) = cur {
            let (&start, m) = c.current();
            if start >= end {
                break;
            }
            f(start, m);
            cur = c.move_next();
        }
    }

    pub(crate) fn count_overlapping_cached(&mut self, va: u64, size: u64) -> (usize, bool) {
        let cached = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let mut n = 0usize;
        let mut any_cached = false;
        self.for_each_overlapping(va, size, |_, m| {
            n += 1;
            if m.prot & cached != 0 {
                any_cached = true;
            }
        });
        (n, any_cached)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn count_overlapping(&mut self, va: u64, size: u64) -> usize {
        self.count_overlapping_cached(va, size).0
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn insert(&mut self, va: u64, m: VmMapping) {
        let mut empty = KVec::new();
        self.insert_from(va, m, &mut empty);
    }

    pub(crate) fn insert_from(&mut self, va: u64, m: VmMapping, extra: &mut KVec<MapNode>) {
        match extra.pop().or_else(|| self.spare.pop()) {
            Some(node) => {
                self.tree.insert(node.into_node(va, m));
            }
            None => {
                kernel::pr_warn_once!(
                    "drm_aurora: no reserved mapping node, leaking a BO reference\n"
                );
                core::mem::forget(m);
            }
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn clear(&mut self, va: u64, size: u64, dead: &mut KVVec<ARef<AuroraBo>>) -> bool {
        let mut empty = KVec::new();
        self.clear_with(va, size, dead, &mut empty)
    }

    pub(crate) fn clear_with(
        &mut self,
        va: u64,
        size: u64,
        dead: &mut KVVec<ARef<AuroraBo>>,
        extra: &mut KVec<MapNode>,
    ) -> bool {
        let end = va.saturating_add(size);
        let mut hit = false;
        if let Some(start) = self.start_before(va) {
            let mut split = None;
            if let Some(m) = self.tree.get_mut(&start) {
                let m_end = start.saturating_add(m.size);
                if m_end > va {
                    hit = true;
                    if m_end > end {
                        split = Some(m.tail_from(start, m_end, end));
                    }
                    m.size = va - start;
                    m.allow_cont = false;
                }
            }
            if let Some(right) = split {
                self.insert_from(end, right, extra);
                return true;
            }
        }
        let mut cur = self.tree.cursor_lower_bound_mut(&va);
        while let Some(mut c) = cur {
            let start = *c.current().0;
            if start < va || start >= end {
                break;
            }
            hit = true;
            let m_end = start.saturating_add(c.current().1.size);
            if m_end > end {
                let tail = c.current().1.tail_from(start, m_end, end);
                let (_, node) = c.remove_current();
                self.tree.insert(node.into_reservation().into_node(end, tail));
                break;
            }
            let bo = c.current_mut().1._bo.take();
            let (next, node) = c.remove_current();
            if let Some(bo) = bo {
                if let Err(PushError(bo)) = dead.push_within_capacity(bo) {
                    kernel::pr_warn_once!("drm_aurora: unbind list full, leaking a BO reference\n");
                    core::mem::forget(bo);
                }
            }
            let _ = self.spare.push_within_capacity(node.into_reservation());
            cur = next;
        }
        hit
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn iter(&self) -> impl Iterator<Item = (u64, &VmMapping)> {
        self.tree.iter().map(|(k, m)| (*k, m))
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn is_empty(&self) -> bool {
        self.tree.is_empty()
    }

    pub(crate) fn take_all(&mut self) -> RBTree<u64, VmMapping> {
        core::mem::take(&mut self.tree)
    }
}

/// Maximum disjoint spans tracked for range TLB invalidation before falling back to an ASID flush.
pub(super) const MAX_COALESCED_TLBI_RANGES: usize = 32;

/// Maximum op count scanned when a batch contains out-of-order (non-monotone) VAs, bounding the
/// pairwise overlap check in `next_disjoint_run` to O(1) work per op.
pub(super) const DISJOINT_RUN_UNORDERED_CAP: usize = 64;

/// Fixed-capacity sorted set of disjoint half-open `[start, end)` VA spans with online coalescing.
///
/// Adjacent or overlapping ranges merge immediately on insertion, so multi-op sparse binds with
/// hundreds of contiguous tiles collapse into a handful of spans without prematurely falling back
/// to an ASID flush. If inserting a disjoint span would exceed capacity, `overflowed` latches
/// fail-closed so callers fall back to `tlbi_asid`.
#[derive(Clone, Copy)]
pub(crate) struct TlbiSpans {
    spans: [(u64, u64); MAX_COALESCED_TLBI_RANGES],
    len: usize,
    overflowed: bool,
}

impl Default for TlbiSpans {
    fn default() -> Self {
        Self::new()
    }
}

impl TlbiSpans {
    #[inline]
    pub(crate) const fn new() -> Self {
        Self {
            spans: [(0, 0); MAX_COALESCED_TLBI_RANGES],
            len: 0,
            overflowed: false,
        }
    }

    #[inline]
    pub(crate) fn clear(&mut self) {
        self.len = 0;
        self.overflowed = false;
    }

    #[inline]
    pub(crate) fn is_empty(&self) -> bool {
        self.len == 0 && !self.overflowed
    }

    #[inline]
    pub(crate) fn overflowed(&self) -> bool {
        self.overflowed
    }

    #[inline]
    pub(crate) fn as_slice(&self) -> &[(u64, u64)] {
        &self.spans[..self.len]
    }

    /// Insert `[va, va + size)`, merging immediately with any overlapping or adjacent spans.
    pub(crate) fn insert(&mut self, va: u64, size: u64) {
        if size == 0 || self.overflowed {
            return;
        }
        let end = va.saturating_add(size);
        if end <= va {
            return;
        }
        let mut lo = 0usize;
        while lo < self.len && self.spans[lo].1 < va {
            lo += 1;
        }
        let mut hi = lo;
        while hi < self.len && self.spans[hi].0 <= end {
            hi += 1;
        }
        if lo < hi {
            let merged_start = va.min(self.spans[lo].0);
            let merged_end = end.max(self.spans[hi - 1].1);
            self.spans[lo] = (merged_start, merged_end);
            let drop = hi - lo - 1;
            if drop != 0 {
                self.spans.copy_within(hi..self.len, lo + 1);
                self.len -= drop;
            }
            return;
        }
        if self.len == MAX_COALESCED_TLBI_RANGES {
            self.overflowed = true;
            return;
        }
        if lo < self.len {
            self.spans.copy_within(lo..self.len, lo + 1);
        }
        self.spans[lo] = (va, end);
        self.len += 1;
    }

    /// Whether `[va, va + size)` overlaps any tracked span (fail-closed `true` on overflow).
    pub(crate) fn overlaps(&self, va: u64, size: u64) -> bool {
        if size == 0 {
            return false;
        }
        if self.overflowed {
            return true;
        }
        let end = va.saturating_add(size);
        if end <= va {
            return false;
        }
        for &(s, e) in self.as_slice() {
            if s >= end {
                break;
            }
            if e > va {
                return true;
            }
        }
        false
    }

    /// Merge all spans (or overflow state) from `other` into `self`.
    pub(crate) fn merge_from(&mut self, other: &Self) {
        if other.overflowed {
            self.overflowed = true;
            return;
        }
        for &(s, e) in other.as_slice() {
            self.insert(s, e - s);
            if self.overflowed {
                return;
            }
        }
    }
}

/// Sort and merge overlapping or adjacent `(va, size)` ranges into disjoint half-open `[start, end)`
/// spans in `out`, skipping empty ranges. Returns the number of merged spans written to `out`.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn coalesce_va_ranges(
    ranges: impl IntoIterator<Item = (u64, u64)>,
    out: &mut [(u64, u64)],
) -> usize {
    let mut len = 0usize;
    for (va, size) in ranges {
        if size == 0 {
            continue;
        }
        let end = va.saturating_add(size);
        if end <= va {
            continue;
        }
        let mut lo = 0usize;
        while lo < len && out[lo].1 < va {
            lo += 1;
        }
        let mut hi = lo;
        while hi < len && out[hi].0 <= end {
            hi += 1;
        }
        if lo < hi {
            out[lo] = (va.min(out[lo].0), end.max(out[hi - 1].1));
            let drop = hi - lo - 1;
            if drop != 0 {
                out.copy_within(hi..len, lo + 1);
                len -= drop;
            }
        } else if len < out.len() {
            if lo < len {
                out.copy_within(lo..len, lo + 1);
            }
            out[lo] = (va, end);
            len += 1;
        }
    }
    len
}

/// Return `run_end > start` such that every pair of ops in `ops[start..run_end]` covers strictly
/// disjoint VA ranges. Monotone increasing or decreasing VA sequences are verified in O(1) per op;
/// out-of-order sequences scan up to `DISJOINT_RUN_UNORDERED_CAP` ops so partitioning stays O(N).
pub(super) fn next_disjoint_run(
    ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    start: usize,
) -> usize {
    if start >= ops.len() {
        return start;
    }
    let mut min_va = u64::MAX;
    let mut max_end = 0u64;
    let first = &ops[start].0;
    if first.size != 0 {
        let first_end = first.va.saturating_add(first.size);
        if first_end > first.va {
            min_va = first.va;
            max_end = first_end;
        }
    }
    let mut end = start + 1;
    while end < ops.len() {
        let op = &ops[end].0;
        let op_va = op.va;
        let op_end = op_va.saturating_add(op.size);
        if op.size == 0 || op_end <= op_va {
            end += 1;
            continue;
        }
        if min_va > max_end {
            min_va = op_va;
            max_end = op_end;
            end += 1;
            continue;
        }
        if op_va >= max_end {
            max_end = op_end;
            end += 1;
            continue;
        }
        if op_end <= min_va {
            min_va = op_va;
            end += 1;
            continue;
        }
        if end - start >= DISJOINT_RUN_UNORDERED_CAP {
            break;
        }
        let overlaps = ops[start..end].iter().any(|(prev, _)| {
            let prev_end = prev.va.saturating_add(prev.size);
            prev.size != 0 && prev_end > prev.va && op_va < prev_end && op_end > prev.va
        });
        if overlaps {
            break;
        }
        min_va = min_va.min(op_va);
        max_end = max_end.max(op_end);
        end += 1;
    }
    end
}

/// Reclaim emptied L3/L2 tables after `apply_batch`. On success, non-`UNMAP` ops always leave
/// every touched slot populated (`write_user` or `write_const`), so only `UNMAP` ops can leave
/// empty tables. On error, `prepare*` may have allocated empty tables for any op in the batch.
#[cfg(CONFIG_KUNIT = "y")]
pub(super) fn reclaim_bind_batch_pt(
    pt: &mut PgTable,
    ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    batch_err: bool,
) -> bool {
    reclaim_bind_batch_pt_inner(pt, ops, batch_err, true)
}

pub(super) fn reclaim_bind_batch_pt_noalloc(
    pt: &mut PgTable,
    ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    batch_err: bool,
) -> bool {
    reclaim_bind_batch_pt_inner(pt, ops, batch_err, false)
}

fn reclaim_bind_batch_pt_inner(
    pt: &mut PgTable,
    ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    batch_err: bool,
    allow_alloc: bool,
) -> bool {
    let mut reclaimed_l2 = false;
    for (op, _) in ops {
        if batch_err || op.op == uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP {
            reclaimed_l2 |= if allow_alloc {
                pt.reclaim_empty(op.va, op.size)
            } else {
                pt.reclaim_empty_noalloc(op.va, op.size)
            };
        }
    }
    reclaimed_l2
}

/// Issue post-batch TLB invalidations for `asid`, coalescing overlapping or adjacent VA ranges
/// online into disjoint spans so multi-op sparse binds issue range TLBIs under one `dsb sy`
/// barrier pair instead of falling back to an ASID flush based on raw op count.
#[inline(never)]
pub(super) fn tlbi_bind_batch(
    uat: &Uat,
    asid: u32,
    ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    total_pages: u64,
    reclaimed_l2: bool,
) {
    if asid == 0 {
        return;
    }
    if reclaimed_l2 || total_pages > 2048 {
        uat.tlbi_asid(asid);
        return;
    }
    let mut spans = TlbiSpans::new();
    for (op, _) in ops {
        spans.insert(op.va, op.size);
        if spans.overflowed() {
            uat.tlbi_asid(asid);
            return;
        }
    }
    uat.tlbi_ranges(asid, spans.as_slice());
}

/// Unmap `ranges` in two steps: rewrite GPU-cached leaves uncached and invalidate the TLB, so that
/// no cached translation is left when the pages are freed, then clear the leaves and invalidate
/// again. `locked` runs one step on the page tables under their lock and returns the ASID, 0 if the
/// VM has none. Returns the tables left empty, for the caller to free.
pub(super) fn unmap_ranges(
    uat: &Uat,
    ranges: &[(u64, u64)],
    mut locked: impl FnMut(&mut dyn FnMut(&mut PgTable)) -> u32,
) -> KVec<(*mut u8, u64)> {
    let mut downgraded = false;
    let asid = locked(&mut |pt| {
        for &(va, size) in ranges {
            if size != 0 && pt.downgrade_cached_range(va, size) != 0 {
                downgraded = true;
            }
        }
        if downgraded {
            shim::dsb_sy();
        }
    });
    if downgraded && asid != 0 {
        uat.tlbi_asid(asid);
    }
    let mut any = false;
    let mut freed_l3 = KVec::new();
    let asid = locked(&mut |pt| {
        for &(va, size) in ranges {
            if size != 0 && pt.unmap_range(va, size) != 0 {
                any = true;
            }
        }
        if any {
            shim::dsb_sy();
        }
        freed_l3 = pt.take_freed_pt();
    });
    if (any || !freed_l3.is_empty()) && asid != 0 {
        uat.tlbi_asid(asid);
    }
    freed_l3
}

#[derive(Default)]
pub(crate) struct BindBreaks {
    pending_unmaps: TlbiSpans,
}

impl BindBreaks {
    #[inline]
    pub(crate) fn has_pending(&self) -> bool {
        !self.pending_unmaps.is_empty()
    }

    #[inline]
    pub(crate) fn clear_pending(&mut self) {
        self.pending_unmaps.clear();
    }

    /// Pass 1 (Break) for one op inside a pairwise-disjoint run: clears any live PTEs in
    /// `[va, va + size)`, deferring `UNMAP` breaks into `pending_unmaps` while recording `MAP*`
    /// overwrites (and flagging any overlap with prior `pending_unmaps`) in `make_breaks`.
    pub(crate) fn break_op(
        &mut self,
        pt: &mut PgTable,
        va: u64,
        size: u64,
        unmap: bool,
        make_breaks: &mut TlbiSpans,
        flush_pending_unmaps: &mut bool,
    ) {
        let cleared = pt.clear_range(va, size) != 0;
        if unmap {
            if cleared {
                self.pending_unmaps.insert(va, size);
            }
        } else {
            if cleared {
                make_breaks.insert(va, size);
            }
            if !*flush_pending_unmaps && self.pending_unmaps.overlaps(va, size) {
                *flush_pending_unmaps = true;
            }
        }
    }

    /// Finalize Pass 1 of a pairwise-disjoint run by folding any overlapped `pending_unmaps` into
    /// `make_breaks` before the caller issues the coalesced Break-Before-Make TLBI.
    pub(crate) fn finish_break_run(
        &mut self,
        make_breaks: &mut TlbiSpans,
        flush_pending_unmaps: bool,
    ) {
        if flush_pending_unmaps {
            make_breaks.merge_from(&self.pending_unmaps);
            self.pending_unmaps.clear();
        }
    }
}

pub(crate) fn downgrade_cached_range_spans(
    pt: &mut PgTable,
    mappings: &mut Mappings,
    va: u64,
    size: u64,
    spans: &mut TlbiSpans,
) {
    let cached = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
    let end = va.saturating_add(size);
    mappings.for_each_overlapping(va, size, |m_va, m| {
        if m.prot & cached == 0 {
            return;
        }
        let ov_lo = va.max(m_va);
        let ov_hi = end.min(m_va.saturating_add(m.size));
        if ov_lo < ov_hi {
            pt.reprot_user(ov_lo, ov_hi - ov_lo, m.prot & !cached);
            spans.insert(ov_lo, ov_hi - ov_lo);
        }
    });
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn downgrade_cached_range(
    pt: &mut PgTable, mappings: &mut Mappings, va: u64, size: u64,
) -> Option<(u64, u64)> {
    let mut spans = TlbiSpans::new();
    downgrade_cached_range_spans(pt, mappings, va, size, &mut spans);
    let s = spans.as_slice();
    if s.is_empty() {
        None
    } else {
        Some((s[0].0, s[s.len() - 1].1))
    }
}

pub(super) const MAX_TS_VMAPS: usize = 8;

pub(super) struct TsVmapEntry<V> {
    pub(super) va_start: u64,
    pub(super) va_end: u64,
    pub(super) bo_offset: u64,
    pub(super) bo_size: usize,
    pub(super) single_page: bool,
    pub(super) bo_key: usize,
    pub(super) vmap: V,
}

/// Preallocated VA-range cache for timestamp buffer vmaps so `Queue::kick` resolves timestamp
/// addresses under a lightweight lock without contending on `Vm::inner`.
pub(super) struct TsVmapCache<V> {
    pub(super) entries: KVec<TsVmapEntry<V>>,
}

impl<V: Clone> TsVmapCache<V> {
    pub(super) fn new_preallocated() -> Result<Self> {
        Ok(Self {
            entries: KVec::with_capacity(MAX_TS_VMAPS, GFP_KERNEL)?,
        })
    }

    pub(super) fn lookup(&mut self, va: u64) -> Option<(V, usize)> {
        let end = va.checked_add(8)?;
        let idx = self
            .entries
            .iter()
            .position(|e| va >= e.va_start && end <= e.va_end)?;
        let e = &self.entries[idx];
        let bo_off = if e.single_page {
            let page_off = (va - e.va_start) & ((PAGE_SIZE as u64) - 1);
            if page_off + 8 > PAGE_SIZE as u64 {
                return None;
            }
            e.bo_offset.checked_add(page_off)?
        } else {
            e.bo_offset.checked_add(va - e.va_start)?
        };
        let off = usize::try_from(bo_off).ok()?;
        if off.checked_add(8)? > e.bo_size {
            return None;
        }
        let vmap = e.vmap.clone();
        if idx + 1 < self.entries.len() {
            self.entries[idx..].rotate_left(1);
        }
        Some((vmap, off))
    }

    fn find_by_bo(&self, bo_key: usize) -> Option<V> {
        self.entries
            .iter()
            .find(|e| e.bo_key == bo_key)
            .map(|e| e.vmap.clone())
    }

    /// Insert `entry` into the preallocated cache without allocating. Returns `(chosen, evicted)`
    /// so the caller drops any evicted or duplicate `V` strictly outside locks.
    pub(super) fn insert(&mut self, entry: TsVmapEntry<V>) -> (V, Option<V>) {
        if let Some(idx) = self.entries.iter().position(|e| {
            e.va_start == entry.va_start
                && e.va_end == entry.va_end
                && e.bo_key == entry.bo_key
                && e.bo_offset == entry.bo_offset
                && e.single_page == entry.single_page
        }) {
            let chosen = self.entries[idx].vmap.clone();
            if idx + 1 < self.entries.len() {
                self.entries[idx..].rotate_left(1);
            }
            return (chosen, Some(entry.vmap));
        }
        let evicted = if self.entries.len() >= MAX_TS_VMAPS {
            self.entries.remove(0).ok().map(|e| e.vmap)
        } else {
            None
        };
        let chosen = entry.vmap.clone();
        if let Err(PushError(entry)) = self.entries.push_within_capacity(entry) {
            return (entry.vmap, evicted);
        }
        (chosen, evicted)
    }

    /// Move entries matching `pred` into `out` without dropping them under the cache lock.
    pub(super) fn evict_matching(
        &mut self,
        pred: impl Fn(&TsVmapEntry<V>) -> bool,
        out: &mut [Option<V>; MAX_TS_VMAPS],
    ) -> usize {
        let mut n = 0usize;
        let mut i = 0usize;
        while i < self.entries.len() {
            if pred(&self.entries[i]) {
                let removed = self.entries.swap_remove(i);
                if n < out.len() {
                    out[n] = Some(removed.vmap);
                    n += 1;
                }
            } else {
                i += 1;
            }
        }
        n
    }

    /// Move all cached entries into `out` without dropping them under the cache lock.
    pub(super) fn clear_into(&mut self, out: &mut [Option<V>; MAX_TS_VMAPS]) -> usize {
        let mut n = 0usize;
        while let Some(removed) = self.entries.pop() {
            if n < out.len() {
                out[n] = Some(removed.vmap);
                n += 1;
            }
        }
        n
    }
}

impl Vm {
    pub(crate) fn check_attachments(&self, ranges: &[(u64, u64)]) -> Result {
        let rw = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let g = self.inner.lock();
        for &(start, end) in ranges {
            if end > u64::MAX - 127 {
                return Err(EINVAL);
            }
            let first = start & !127;
            let last = (end + 127) & !127;
            if (last - first) / 128 > u64::from(u32::MAX) {
                return Err(EINVAL);
            }
            let mut denied = false;
            let mut va = first;
            while va < last {
                let (m_va, m) = g.mappings.find(va).ok_or(ENOENT)?;
                denied |= m.prot & rw != rw;
                va = m_va.saturating_add(m.size);
            }
            if denied {
                return Err(EACCES);
            }
        }
        Ok(())
    }

    /// Evict timestamp VA cache entries overlapped by `ops` or backed by `dropped` BOs.
    /// Must be called while holding `self.inner` (canonical lock order `inner -> ts_vmaps`).
    /// Moves evicted `Arc<TsVmap>` values into `out` so the caller drops them outside all locks.
    pub(super) fn evict_ts_vmaps_locked(
        &self,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
        dropped: &[ARef<AuroraBo>],
        out: &mut [Option<Arc<TsVmap>>; MAX_TS_VMAPS],
    ) {
        let mut cache = self.ts_vmaps.lock();
        self.ts_vmaps_gen.fetch_add(1, Ordering::AcqRel);
        cache.evict_matching(
            |e| {
                ops.iter()
                    .any(|(op, _)| op.va < e.va_end && op.va.saturating_add(op.size) > e.va_start)
                    || dropped.iter().any(|bo| bo.as_raw() as usize == e.bo_key)
            },
            out,
        );
    }

    /// Resolves a writable non-userptr timestamp VA to a cached persistent [`TsVmap`] and BO
    /// byte offset. Steady-state hits take only `self.ts_vmaps` without contending on `self.inner`
    /// and without cloning/dropping `ARef<AuroraBo>`.
    pub(crate) fn lookup_ts_vmap_at_va(&self, va: u64) -> Result<Option<(Arc<TsVmap>, usize)>> {
        if let Some(hit) = self.ts_vmaps.lock().lookup(va) {
            return Ok(Some(hit));
        }

        let Some((observed_gen, va_start, va_end, bo_offset, bo_size, single_page, bo, off)) =
            self.lookup_ts_mapping_at_va(va)
        else {
            return Ok(None);
        };
        let bo_key = bo.as_raw() as usize;

        /* Reuse an existing vmap if this timestamp BO is already cached at another VA alias. */
        let mut evicted: Option<Arc<TsVmap>> = None;
        let mut purged_hit: Option<Arc<TsVmap>> = None;
        let reused = {
            let mut cache = self.ts_vmaps.lock();
            if let Some(hit) = cache.find_by_bo(bo_key) {
                if hit.is_purged() {
                    purged_hit = Some(hit);
                    None
                } else {
                    let chosen = if self.ts_vmaps_gen.load(Ordering::Acquire) == observed_gen {
                        let (chosen, ev) = cache.insert(TsVmapEntry {
                            va_start,
                            va_end,
                            bo_offset,
                            bo_size,
                            single_page,
                            bo_key,
                            vmap: hit,
                        });
                        evicted = ev;
                        chosen
                    } else {
                        hit
                    };
                    Some(chosen)
                }
            } else {
                None
            }
        };
        drop(evicted);
        if purged_hit.is_some() {
            drop(purged_hit);
            return Ok(None);
        }
        if let Some(vmap) = reused {
            return Ok(Some((vmap, off)));
        }

        let fresh = TsVmap::new(bo)?;
        if fresh.is_purged() {
            return Ok(None);
        }
        let mut evicted: Option<Arc<TsVmap>> = None;
        let mut evicted2: Option<Arc<TsVmap>> = None;
        let chosen = {
            let mut cache = self.ts_vmaps.lock();
            if self.ts_vmaps_gen.load(Ordering::Acquire) == observed_gen {
                if let Some(hit) = cache.find_by_bo(bo_key) {
                    evicted = Some(fresh);
                    let (chosen, ev2) = cache.insert(TsVmapEntry {
                        va_start,
                        va_end,
                        bo_offset,
                        bo_size,
                        single_page,
                        bo_key,
                        vmap: hit,
                    });
                    evicted2 = ev2;
                    chosen
                } else {
                    let (chosen, ev) = cache.insert(TsVmapEntry {
                        va_start,
                        va_end,
                        bo_offset,
                        bo_size,
                        single_page,
                        bo_key,
                        vmap: fresh,
                    });
                    evicted = ev;
                    chosen
                }
            } else {
                fresh
            }
        };
        drop(evicted2);
        drop(evicted);
        Ok(Some((chosen, off)))
    }

    /// Resolve backing GEM object byte spans covered by a render's attachment VA intervals so
    /// same-VM aliases mapped at disjoint VAs still order (drm/asahi #5645).
    #[inline(never)]
    pub(crate) fn attachment_objects(&self, ranges: &[(u64, u64)]) -> ObjectSpans {
        let mut out = ObjectSpans::empty();
        if ranges.is_empty() { return out; }
        let mut g = self.inner.lock();
        for &(va_start, va_end) in ranges {
            if va_end <= va_start { continue; }
            g.mappings.for_each_overlapping(va_start, va_end - va_start, |m_va, m| {
                let Some(bo) = m._bo.as_ref() else { return; };
                let ov_start = va_start.max(m_va);
                let ov_end = va_end.min(m_va.saturating_add(m.size));
                if ov_end <= ov_start { return; }
                let (obj_start, obj_end) = if m.single_page {
                    (m.bo_offset, m.bo_offset.saturating_add(PAGE_SIZE as u64))
                } else {
                    (
                        m.bo_offset.saturating_add(ov_start - m_va),
                        m.bo_offset.saturating_add(ov_end - m_va),
                    )
                };
                out.push(bo.as_raw() as usize, obj_start, obj_end);
            });
        }
        out
    }

    #[allow(clippy::type_complexity)]
    fn lookup_ts_mapping_at_va(
        &self,
        va: u64,
    ) -> Option<(u64, u64, u64, u64, usize, bool, ARef<AuroraBo>, usize)> {
        let end = va.checked_add(8)?;
        let g = self.inner.lock();
        let observed_gen = self.ts_vmaps_gen.load(Ordering::Acquire);
        let (m_va, m) = g.mappings.find(va)?;
        let va_end = m_va.saturating_add(m.size);
        if m.evicted
            || end > va_end
            || (m.prot & uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE) == 0
        {
            return None;
        }
        let bo = m._bo.as_ref()?;
        if bo.userptr.is_some() || bo.is_purged() {
            return None;
        }
        let bo_off = if m.single_page {
            let page_off = (va - m_va) & ((PAGE_SIZE as u64) - 1);
            if page_off + 8 > PAGE_SIZE as u64 {
                return None;
            }
            m.bo_offset.checked_add(page_off)?
        } else {
            m.bo_offset.checked_add(va - m_va)?
        };
        let off_usize = usize::try_from(bo_off).ok()?;
        let bo_size = bo.size();
        if off_usize.checked_add(8)? <= bo_size {
            return Some((
                observed_gen,
                m_va,
                va_end,
                m.bo_offset,
                bo_size,
                m.single_page,
                bo.clone(),
                off_usize,
            ));
        }
        None
    }
}
