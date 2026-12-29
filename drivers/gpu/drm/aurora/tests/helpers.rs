// SPDX-License-Identifier: GPL-2.0-only

//! Shared KUnit test helpers and macros for Aurora GPU unit tests.

use crate::*;
use fw::CachedFamily;
use kernel::prelude::*;
use kernel::uapi;
use t6040_v26b123 as v;

macro_rules! ok {
    ($e:expr) => {
        match Value::value($e) {
            Some(v) => v,
            None => {
                let has_value = false;
                kernel::kunit_assert!("aurora_gpu", has_value);
                return Default::default();
            }
        }
    };
}

#[allow(unused)]
macro_rules! check_words {
    ($rd:ident, $b:expr; $($o:expr => $v:expr),+ $(,)?) => {
        $(kernel::kunit_assert_eq!("aurora_gpu", $rd($b, $o), $v);)+
    };
}

#[allow(unused)]
macro_rules! eqs {
    ($($lhs:expr => $rhs:expr),+ $(,)?) => {
        $(kernel::kunit_assert_eq!("aurora_gpu", ($lhs), ($rhs));)+
    };
}

#[allow(unused)]
macro_rules! checks {
    ($($cond:expr),+ $(,)?) => {
        $(kernel::kunit_assert!("aurora_gpu", $cond);)+
    };
}

#[allow(unused)]
macro_rules! kbuf {
    ($len:expr) => { kbuf!($len, 0u8) };
    ($len:expr, $fill:expr) => { ok!(KVec::from_elem($fill, $len, GFP_KERNEL)) };
}

#[allow(unused)]
macro_rules! stamp_slot {
    ($qid:expr) => { stamp_slot!($qid, 0) };
    ($qid:expr, $base:expr) => {
        ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base($qid, $base, core::ptr::null_mut()),
            GFP_KERNEL,
        ))
    };
}

macro_rules! c4_usage_slot {
    () => {{
        let u = ok!(kernel::sync::Arc::new(fence::EngineTime::new(), GFP_KERNEL));
        let s = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(3, core::ptr::null_mut()), GFP_KERNEL));
        s.set_usage(u.clone());
        (u, s)
    }};
}

pub(super) trait Value<T> { fn value(self) -> Option<T>; }

impl<T> Value<T> for Option<T> { fn value(self) -> Option<T> { self } }

impl<T, E> Value<T> for Result<T, E> { fn value(self) -> Option<T> { self.ok() } }

pub(super) fn wire_buf(size: usize) -> KVVec<u8> { ok!(KVVec::from_elem(0, size, GFP_KERNEL)) }

pub(super) fn rd16(b: &[u8], o: usize) -> u16 { u16::from_le_bytes(ok!(ok!(b.get(o..o + 2)).try_into())) }

pub(super) fn rd32(b: &[u8], o: usize) -> u32 { u32::from_le_bytes(ok!(ok!(b.get(o..o + 4)).try_into())) }

pub(super) fn rd64(b: &[u8], o: usize) -> u64 { u64::from_le_bytes(ok!(ok!(b.get(o..o + 8)).try_into())) }

pub(super) fn compute_checkpoints(d: &[u8]) -> [u16; 4] { [0x18, 0x1a, 0x1c, 0x1e].map(|o| rd16(d, o)) }

pub(super) fn descriptor_regs(d: &[u8], start: usize, count: usize) -> KVec<(u32, u64)> {
    let mut regs = KVec::new();
    for i in 0..count {
        let off = start + 12 * i;
        ok!(regs.push((rd32(d, off), rd64(d, off + 4)), GFP_KERNEL));
    }
    regs
}

pub(super) fn compute_args() -> cmd::SksmComputeArgs {
    cmd::SksmComputeArgs {
        desc_low_va: 0x70_0404_0000, preempt_gva: 0x11_0408_0000,
        operand_gva: 0x11_040a_0000, usage_gva: 0x11_0409_0000,
        usage_fw_va: 0xffff_fc20_0050_0000, cdm_base_va: 0x5a_fd00_0000,
        cdm_end_va: 0x5a_fd00_0200, sampler_heap_va: 0, sampler_count: 0,
        usc_exec_base: 0x100_0000_0000, work_state_va: 0xffff_fc20_0060_0000,
        work_state_word: 0, free_list_slot: 32,
        free_list_control_va: 0xffff_fc20_0070_0000,
        stamp_va: 0xffff_fc20_0080_0300, aux_stamp_va: 0xffff_fc20_0080_0308,
        status_va: [0xffff_fc20_0080_0310, 0xffff_fc20_0080_0318],
        ts_start_va: 0xffff_fc20_0090_0000, ts_end_va: 0xffff_fc20_0090_0008,
        qid: 32, channel_index: 0, context_id: 6, context_generation: 1,
        kick_ts: 1, kick_count: 0, parent_pipelined: true, stamp_val: 0x100,
        num_clusters: 2, matrix_ops: false,
        resource_control: resources::DEFAULT_RESOURCE_CONTROL,
        resource_policy: resources::DEFAULT_RESOURCE_POLICY,
        g18_resource_word: 0,
        g18_sma_units: 0,
        g17d: false, j813: false, g17p_regs: false, ray: rt::ComputeRay::default(),
    }
}

pub(super) fn render_args(pkt: &uapi::drm_aurora_pkt_render) -> cmd::SksmRenderArgs<'_> {
    cmd::SksmRenderArgs {
        pkt, usc_exec_base: 0x100_0000_0000, context_id: 6, context_generation: 1,
        pb_slot: 2, cluster_affinity: 0, fl_slot: 129,
        fl_ctrl_va: 0xffff_fc20_0030_0000, kick_record_va: 0xffff_fc20_0031_0000,
        pb_va: 0xffff_fc20_0032_0000, scene_va: 0xffff_fc20_0032_0480,
        scene_end_va: 0xffff_fc20_0032_2c00, pm_scratch: 0x0204_0040,
        pm_metric: 0x0202_0041, tilemap_va: 0x10_0210_0000, layermeta_va: 0x10_0210_1000,
        heapmeta_va: 0x10_0210_2000, tpc_va: 0x10_0218_0000, tpc_size: 0x4000,
        gtp_va: [0; 8], deflake_va: 0x10_0208_0000, ta_status_va: 0x10_0208_4000,
        fs_status_va: 0x10_0208_8000, fs_status_fw_va: 0xffff_fc20_0033_8000,
        aux_fb_va: 0x10_0208_c000, ta_usage_fw_va: 0xffff_fc20_0033_4000,
        fs_usage_fw_va: 0xffff_fc20_0033_8000, timestamp_va: 0xffff_fc20_0034_0000,
        ta_qid: 0, render_channel: 0, fs_qid: 1,
        ta_desc_low_va: 0x71_0008_0000, fs_desc_low_va: 0x71_0008_4000,
        ta_stamp_va: 0xffff_fc20_0035_0300, ta_aux_stamp_va: 0xffff_fc20_0035_0308,
        fs_stamp_va: 0xffff_fc20_0036_0300, fs_aux_stamp_va: 0xffff_fc20_0036_0308,
        ordinal: 0, ta_kick_ts: 0x100, fs_kick_ts: 0x100, pass_seq: 0,
        stamp_val: 0x100, sgx_2104: 0, sgx_210c: 0, num_clusters: 1,
        fragment_busy: false, fs_aux_control: 3, ta_notify: true, work_state_word: 0x40,
        ta_ids: 0x5_0000_0007, fs_ids: 0x5_0000_0006,
        stages: resources::RENDER_DEFAULT_STAGES, g17d: false, j813: false, g17p_regs: false,
        g18_has_resources: false,
        g18_usc_required: hal400::RENDER_USC_REQUIRED,
        mesh_class: resources::MESH_CLASS_NONE, mesh_storage: 0,
        ray: [rt::StageRay::default(); 2],
    }
}

pub(super) fn pkt_hdr(type_: u16, size_bytes: usize) -> uapi::drm_aurora_pkt_hdr {
    uapi::drm_aurora_pkt_hdr { type_, flags: 0, size_bytes: size_bytes as u32 }
}

pub(super) fn decode_kunit(buf: &[u8]) -> Result {
    ring::decode_packet(buf, &ring::RenderLimits::KUNIT, None).map(|_| ())
}

pub(super) fn kunit_fw_obj(f: CachedFamily, fence: u64, poisoned: bool) -> fw::RetainedFwObj {
    fw::RetainedFwObj::kunit_entry(f, fence, poisoned)
}

pub(super) type AuxTable<'a> = (&'a [u64], &'a [[u32; chip::M5_PERF_TABLES]], u32);

pub(super) fn m5_board_rows(
    board: &chip::M5Board, aux_lanes: u32, hz: &[u64],
    core: &[[u32; chip::M5_PERF_TABLES]], sram: &[[u32; chip::M5_PERF_TABLES]],
    cells: &[u32], aux: Option<AuxTable<'_>>,
) -> Option<chip::M5PerfRows> {
    let (sram_cells, aux_cells) = ([board.perf_tables as u32; 14], [aux_lanes; 14]);
    let aux_zero = [[0u32; chip::M5_PERF_TABLES]; 14];
    static NO_SRAM: [u32; 14] = [0; 14];
    let main = chip::LoaderOpps {
        hz, core_uv: core, sram_uv: sram, cells, sram_cells: sram_cells.get(..cells.len())?,
    };
    let aux = match aux {
        Some((hz, core, floor)) => {
            let n = hz.len();
            Some((chip::LoaderOpps {
                hz, core_uv: core, sram_uv: aux_zero.get(..n)?,
                cells: aux_cells.get(..n)?, sram_cells: NO_SRAM.get(..n)?,
            }, floor))
        }
        None => None,
    };
    Some(chip::M5PerfRows::with_loader_voltages(board, board.perf_states?, main, aux))
}

pub(super) fn wire_buf_fill(n: usize, v: u8) -> KVVec<u8> {
    let mut b = wire_buf(n); b.fill(v); b
}

pub(super) fn assert_disjoint_aligned(ranges: &[(u64, u64)]) {
    let mask = (chip::PAGE_SIZE as u64) - 1;
    for (i, &(a, an)) in ranges.iter().enumerate() {
        if an == 0 { continue; }
        eqs!(a & mask => 0, an & mask => 0);
        for &(b, bn) in ok!(ranges.get(i + 1..)) {
            checks!(bn == 0 || a + an <= b || b + bn <= a);
        }
    }
}

pub(super) fn sksm_fence_err(f: &kernel::dma_fence::Fence) -> i32 {
    use kernel::dma_fence::RawDmaFence;
    // SAFETY: `f` is live and `error` is read after it signalled.
    unsafe { (*f.raw()).error }
}

pub(super) fn sksm_fw_src(f: &kernel::dma_fence::Fence) -> Option<fence::FwSource> {
    use kernel::dma_fence::RawDmaFence;
    // SAFETY: `f` holds a live reference.
    unsafe { fence::fw_source(f.raw()) }
}

pub(super) fn make_fw_src(
    qid: u32, ts: u64, render: bool, vm: u32, gen: u64, has_host_ts: bool,
) -> fence::FwSource {
    fence::FwSource { qid, ts, render, vm, gen, has_host_ts }
}

/// Whether lockdep still checks locks. Its first report turns it off until reboot.
pub(super) fn lockdep_on() -> bool {
    // SAFETY: `debug_locks` is a static int that every configuration has.
    unsafe { core::ptr::read_volatile(&raw const kernel::bindings::debug_locks) != 0 }
}

pub(super) fn c4_fence_err(f: &kernel::dma_fence::Fence) -> i32 {
    use kernel::dma_fence::RawDmaFence;
    // SAFETY: `f` holds a live reference to the `dma_fence`.
    unsafe { (*f.raw()).error }
}

pub(super) fn c4_slot_push(
    slot: &fence::StampSlot, comp: bool, times: fence::FwTimes,
) -> Option<(kernel::dma_fence::Fence, u64)> {
    Value::value(slot.push_full(&mut Value::value(slot.prepare(comp))?, None, times))
}

pub(super) fn c4_fw_src(qid: u32, ts: u64, vm: u32) -> fence::FwSource {
    fence::FwSource { qid, ts, render: false, vm, gen: 0, has_host_ts: false }
}

pub(super) struct TestGraph<'a> {
    pub(super) retained: KBox<TestRetained<'a>>, pub(super) bulk: Option<TestBulk<'a>>, pub(super) done: bool,
}

pub(super) struct TestRetained<'a> { pub(super) bytes: [u8; 64], pub(super) drops: &'a core::sync::atomic::AtomicU32 }

pub(super) struct TestBulk<'a>(pub(super) &'a core::sync::atomic::AtomicU32);

impl Drop for TestRetained<'_> {
    fn drop(&mut self) { self.drops.fetch_add(1, core::sync::atomic::Ordering::Relaxed); }
}

impl Drop for TestBulk<'_> {
    fn drop(&mut self) { self.0.fetch_add(1, core::sync::atomic::Ordering::Relaxed); }
}

impl fw::PooledGraph for TestGraph<'_> {
    fn warm(&self) -> bool { self.bulk.is_some() }
    fn firmware_done(&self) -> bool { self.done }
    fn shrink(&mut self) { self.bulk = None; }
}

impl<'a> TestGraph<'a> {
    pub(super) fn new(
        bytes: [u8; 64], kept: &'a core::sync::atomic::AtomicU32,
        bulks: &'a core::sync::atomic::AtomicU32, done: bool,
    ) -> Option<Self> {
        Some(Self {
            retained: Value::value(KBox::new(TestRetained { bytes, drops: kept }, GFP_KERNEL))?,
            bulk: Some(TestBulk(bulks)), done,
        })
    }
}

pub(super) fn render_target(
    w: u32, h: u32, layers: u16, utile: u8, few: bool,
) -> uapi::drm_aurora_pkt_render {
    uapi::drm_aurora_pkt_render {
        width_px: w, height_px: h, layers, samples: 1,
        utile_width_px: utile, utile_height_px: utile,
        render_flags: u32::from(few)
            * uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES,
        ..Default::default()
    }
}

pub(super) fn put_pod<T: Copy>(buf: &mut [u8], off: usize, value: &T) -> usize {
    let n = core::mem::size_of::<T>();
    checks!(off + n <= buf.len());
    // SAFETY: `T` is a plain-old-data UAPI struct and `off + n <= buf.len()`.
    unsafe {
        core::ptr::copy_nonoverlapping(
            core::ptr::from_ref::<T>(value).cast::<u8>(), buf.as_mut_ptr().add(off), n,
        );
    }
    off + n
}

pub(super) fn program(
    primary: u32, secondary: u32, linked: u32, minimum: u32, tg: u32, threads: u32,
) -> uapi::drm_aurora_compute_program {
    uapi::drm_aurora_compute_program {
        primary_bytes: primary, secondary_bytes: secondary, linked_bytes: linked,
        minimum_primary_bytes: minimum, threadgroup_bytes: tg, threads, flags: 0, pad: 0,
    }
}

pub(super) fn rprog(
    stage: u32, primary: u32, aux: u32, tg: u32, ib: u32, flags: u32,
) -> uapi::drm_aurora_render_program {
    uapi::drm_aurora_render_program {
        stage, primary_bytes: primary, secondary_bytes: 0, linked_bytes: 0,
        minimum_primary_bytes: 0, auxiliary_count: aux, threadgroup_bytes: tg,
        imageblock_bytes: ib, multisample_bytes: 0, flags,
    }
}

pub(super) fn j714s_policy() -> Option<resources::M5Policy> {
    Value::value(resources::M5Policy::new(&chip::M5_J714, &[0x3ff, 0x3ff], 10))
}

pub(super) fn plan_of(
    policy: &resources::M5Policy, progs: &[[u32; 6]], priority: u8,
) -> Result<resources::ComputePlan> {
    let mut demand = policy.demand();
    for p in progs {
        demand.include_compute(resources::ComputeStorage {
            primary_bytes: p[0], secondary_bytes: p[1], linked_bytes: p[2],
            minimum_primary_bytes: p[3], threadgroup_bytes: p[4], threads: p[5],
        })?;
    }
    policy.plan(&demand, priority, 0, 0)
}

pub(super) fn decoded_pkt(pkt_type: u16) -> ring::DecodedCmd {
    let mut c = ring::DecodedCmd::zeroed();
    c.pkt_type = pkt_type;
    c
}

#[derive(Default)]
pub(super) struct FakeMailbox {
    pub(super) holds: core::cell::Cell<u32>,
    pub(super) hold_ok: core::cell::Cell<bool>,
    pub(super) fail: core::cell::Cell<bool>,
    pub(super) rang: core::cell::Cell<[Option<(queue::DoorbellKey, u32)>; 8]>,
    pub(super) rang_len: core::cell::Cell<usize>,
    pub(super) refused: core::cell::Cell<Option<(queue::DoorbellKey, Error)>>,
    pub(super) refused_len: core::cell::Cell<usize>,
    pub(super) locked: core::cell::Cell<bool>,
    pub(super) rang_locked: core::cell::Cell<[bool; 8]>,
    pub(super) holds_at_lock: core::cell::Cell<[u32; 8]>,
    pub(super) locks: core::cell::Cell<usize>,
    pub(super) holds_at_unlock: core::cell::Cell<Option<u32>>,
    pub(super) tx_recs: core::cell::Cell<[Option<(u32, u64, u16, u8, bool)>; 8]>,
    pub(super) tx_len: core::cell::Cell<usize>,
    pub(super) render_marks: core::cell::RefCell<fw::ClassicRenderTxMarks>,
    pub(super) compute_marks: core::cell::RefCell<fw::ClassicComputeTxMarks>,
}

impl FakeMailbox {
    pub(super) fn new() -> Self { let s = Self::default(); s.hold_ok.set(true); s }
    pub(super) fn tx_rec(&self, i: usize) -> Option<(u32, u64, u16, u8, bool)> {
        self.tx_recs.get().get(i).copied().flatten()
    }
    pub(super) fn rh(&self) -> (usize, u32) { (self.rang_len.get(), self.holds.get()) }
    pub(super) fn ref_st(&self) -> (usize, Option<(queue::DoorbellKey, Error)>, u32) {
        (self.refused_len.get(), self.refused.get(), self.holds.get())
    }
    pub(super) fn rang_locked(&self, i: usize) -> bool {
        self.rang_locked.get().get(i).copied().unwrap_or(false)
    }
    pub(super) fn holds_at_lock(&self, i: usize) -> u32 {
        self.holds_at_lock.get().get(i).copied().unwrap_or(u32::MAX)
    }
    pub(super) fn rang(&self, i: usize) -> Option<(queue::DoorbellKey, u32)> {
        self.rang.get().get(i).copied().flatten()
    }
}

pub(super) struct FakeHold<'a>(pub(super) &'a core::cell::Cell<u32>);

impl Drop for FakeHold<'_> { fn drop(&mut self) { self.0.set(self.0.get() - 1); } }

impl<'a> queue::DoorbellPort for &'a FakeMailbox {
    type Hold = FakeHold<'a>;
    type Room = u32;
    fn hold(&self) -> Option<FakeHold<'a>> {
        let m: &'a FakeMailbox = self;
        if !m.hold_ok.get() { return None; }
        m.holds.set(m.holds.get() + 1);
        Some(FakeHold(&m.holds))
    }
    fn ring(&self, key: queue::DoorbellKey) -> Result {
        if self.fail.get() { return Err(EIO); }
        let n = self.rang_len.get();
        let (mut rang, mut locked) = (self.rang.get(), self.rang_locked.get());
        if let Some(r) = rang.get_mut(n) { *r = Some((key, self.holds.get())); }
        if let Some(l) = locked.get_mut(n) { *l = self.locked.get(); }
        self.rang.set(rang);
        self.rang_locked.set(locked);
        self.rang_len.set(n + 1);
        Ok(())
    }
    fn refused(&self, key: queue::DoorbellKey, error: Error) {
        self.refused.set(Some((key, error)));
        self.refused_len.set(self.refused_len.get() + 1);
    }
    fn enqueue_classic(
        &self, room: &mut u32, qinfo_va: u64, head: u16, event_slot: u8, new_queue: bool,
        order: Option<(u32, u64)>,
    ) -> Result<u32> {
        if self.fail.get() { return Err(EIO); }
        let ch = *room;
        if let Some((unit, seq)) = order {
            let newest = if ch == 2 {
                self.compute_marks.borrow_mut().admit(unit as usize, seq, new_queue)
            } else {
                self.render_marks.borrow_mut().admit(
                    ch as usize, unit as usize, qinfo_va, seq, new_queue,
                )
            };
            if !newest { return Ok(ch); }
        }
        let n = self.tx_len.get();
        let mut recs = self.tx_recs.get();
        if let Some(slot) = recs.get_mut(n) {
            *slot = Some((ch, qinfo_va, head, event_slot, new_queue));
        }
        self.tx_recs.set(recs);
        self.tx_len.set(n + 1);
        Ok(ch)
    }
    fn ring_classic(&self, ch: u32) -> Result {
        self.ring(queue::DoorbellKey { compute: ch == 2, dm: ch, prio: 0 })
    }
    fn refused_classic(&self, ch: u32, error: Error) {
        self.refused(queue::DoorbellKey { compute: ch == 2, dm: ch, prio: 0 }, error);
    }
}

pub(super) struct FakeQueueLock<'a>(pub(super) &'a FakeMailbox);

impl<'a> FakeQueueLock<'a> {
    pub(super) fn lock(m: &'a FakeMailbox) -> Self {
        let (n, mut at) = (m.locks.get(), m.holds_at_lock.get());
        if let Some(a) = at.get_mut(n) { *a = m.holds.get(); }
        m.holds_at_lock.set(at);
        m.locks.set(n + 1);
        m.locked.set(true);
        Self(m)
    }
}

impl Drop for FakeQueueLock<'_> {
    fn drop(&mut self) {
        self.0.holds_at_unlock.set(Some(self.0.holds.get()));
        self.0.locked.set(false);
    }
}

pub(super) fn doorbell(compute: bool, prio: u8) -> queue::DoorbellKey {
    queue::DoorbellKey { compute, dm: 2, prio }
}

pub(super) fn fw_va(o: u64) -> u64 { 0xffff_fc20_0000_0000 | o }

pub(super) fn mesa_ray_query(layout: u64, pool: u64) -> uapi::drm_aurora_ray_query {
    uapi::drm_aurora_ray_query {
        scs_layout: layout, auxiliary: 0, pad: 0, intersection_pool: pool,
        intersection_pool_bytes: 0x4000, intersection_first: 1, intersection_count: 112,
        intersection_default_program: 0x100_1002_0000,
        intersection_default_control: 0x160_0000_0000,
    }
}

pub(super) fn rt_reg(regs: &[(u32, u64)], r: u32) -> Option<u64> {
    regs.iter().find(|&&(x, _)| x == r).map(|&(_, v)| v)
}

pub(super) fn check_rt_regs(regs: &[(u32, u64)], want: &[(u32, u64)]) {
    for &(r, v) in want { eqs!(rt_reg(regs, r) => Some(v)); }
}

pub(super) fn check_rt_tbl(regs: &[(u32, u64)], keys: [u32; 6], vals: [u64; 6]) {
    for (r, w) in keys.into_iter().zip(vals) { eqs!(rt_reg(regs, r) => Some(w)); }
}

pub(super) fn desc_regs_at(b: &[u8], start: usize, cnt_off: usize) -> KVec<(u32, u64)> {
    descriptor_regs(b, start, usize::from(rd16(b, cnt_off)))
}

pub(super) fn register_off(slot: usize) -> usize {
    v::V26B123_REGISTER_MAP_OFF + slot * v::V26B123_REGISTER_MAP_ENTRY_SIZE
}

pub(super) fn j700_27_2() -> &'static chip::ChipSpec {
    chip::select_sksm_for_fw(chip::lookup_by_id(0x8140).unwrap(), [27, 2, 0])
}
