// SPDX-License-Identifier: GPL-2.0-only

//! Clean-slate, lean, lock-minimal Rust DRM GPU driver for Apple Silicon AGX
//! (G15G, G15S, G15C, G16G, G16S, G17P, G17S, and G17C).

mod abi;
mod admission;
mod chip;
mod cmd;
mod driver;
mod fence;
mod file;
mod fw;
mod fw_compat;
mod hal400;
mod gem;
mod initdata;
mod power;
mod qos;
mod queue;
mod regs;
mod resources;
mod ring;
mod rt;
mod shim;
mod sleep;
#[allow(dead_code)]
mod t6040_v26b123;
mod target;
mod template;
mod uat;
#[allow(dead_code)]
mod v27_2_abi;
#[allow(dead_code)]
mod v27_2_buffer;
mod v27_2_dt;
mod v27_2_hw;
#[allow(dead_code)]
mod v27_2_pool;
#[allow(dead_code)]
mod v27_2_render;
mod v27_2_root;
mod v27_2_rt;
#[allow(dead_code)]
mod v27_2_sched;
#[allow(dead_code)]
mod v27_2_tiling;
mod vm;

kernel::module_platform_driver! {
    type: driver::AuroraPlatformDriver,
    name: "drm_aurora",
    authors: ["Aurora Silicon Contributors"],
    description: "Aurora DRM GPU driver for Apple Silicon AGX",
    license: "GPL v2",
    params: {
        soft_faults: u8 {
            default: 2,
            description: "Soft faults (0=off, 1=on, 2=auto: on for M3, M3 Pro and M4 or later)",
        },
        hang_timeout_ms: u32 {
            default: 5000,
            description: "Hardware hang timeout in milliseconds",
        },
        g13_g14_support: i32 {
            default: -1,
            description: "M1/M2 (G13/G14) binding (-1=auto: off with DRM_ASAHI, 0=off, 1=on)",
        },
        g15_plus_support: i32 {
            default: -1,
            description: "M3+ (G15/G16/G17/G18) binding (-1=auto: enabled, 0=disabled, 1=enabled)",
        },
        g18_ray_query: u8 {
            default: 0,
            description: "Ray queries on G18, for development only (0=refused, 1=accepted)",
        },
    },
}

#[kernel::macros::kunit_tests(aurora_gpu)]
mod tests {
    use super::*;
    use fw::CachedFamily;
    use kernel::init::InPlaceInit;
    use kernel::prelude::*;
    use kernel::uapi;
    use t6040_v26b123 as v;
    use target::tvb;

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

    trait Value<T> { fn value(self) -> Option<T>; }
    impl<T> Value<T> for Option<T> { fn value(self) -> Option<T> { self } }
    impl<T, E> Value<T> for Result<T, E> { fn value(self) -> Option<T> { self.ok() } }

    fn wire_buf(size: usize) -> KVVec<u8> { ok!(KVVec::from_elem(0, size, GFP_KERNEL)) }
    fn rd16(b: &[u8], o: usize) -> u16 { u16::from_le_bytes(ok!(ok!(b.get(o..o + 2)).try_into())) }
    fn rd32(b: &[u8], o: usize) -> u32 { u32::from_le_bytes(ok!(ok!(b.get(o..o + 4)).try_into())) }
    fn rd64(b: &[u8], o: usize) -> u64 { u64::from_le_bytes(ok!(ok!(b.get(o..o + 8)).try_into())) }
    fn compute_checkpoints(d: &[u8]) -> [u16; 4] { [0x18, 0x1a, 0x1c, 0x1e].map(|o| rd16(d, o)) }

    #[allow(dead_code)]
    fn fw_src(
        qid: u32, ts: u64, render: bool, vm: u32, gen: u64, has_host_ts: bool,
    ) -> fence::FwSource {
        fence::FwSource { qid, ts, render, vm, gen, has_host_ts }
    }

    fn descriptor_regs(d: &[u8], start: usize, count: usize) -> KVec<(u32, u64)> {
        let mut regs = KVec::new();
        for i in 0..count {
            let off = start + 12 * i;
            ok!(regs.push((rd32(d, off), rd64(d, off + 4)), GFP_KERNEL));
        }
        regs
    }

    fn compute_args() -> cmd::SksmComputeArgs {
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

    fn render_args(pkt: &uapi::drm_aurora_pkt_render) -> cmd::SksmRenderArgs<'_> {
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
            mesh_class: resources::MESH_CLASS_NONE, mesh_storage: 0,
            ray: [rt::StageRay::default(); 2],
        }
    }

    const VM_RO: u32 = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ;
    const VM_RW: u32 = VM_RO | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
    const VM_CA: u32 = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;

    fn pkt_hdr(type_: u16, size_bytes: usize) -> uapi::drm_aurora_pkt_hdr {
        uapi::drm_aurora_pkt_hdr { type_, flags: 0, size_bytes: size_bytes as u32 }
    }
    fn decode_kunit(buf: &[u8]) -> Result {
        ring::decode_packet(buf, &ring::RenderLimits::KUNIT, None).map(|_| ())
    }
    fn xorshift64(seed: &mut u64, n: u64) -> u64 {
        *seed ^= *seed << 13;
        *seed ^= *seed >> 7;
        *seed ^= *seed << 17;
        *seed % n
    }
    fn kunit_fw_obj(f: CachedFamily, fence: u64, poisoned: bool) -> fw::RetainedFwObj {
        fw::RetainedFwObj::kunit_entry(f, fence, poisoned)
    }
    fn free_pt(pt: &mut uat::PgTable) {
        uat::PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());
    }

    #[test]
    fn test_sksm_event_consumer() {
        #[repr(align(8))]
        struct Slot(abi::FwEventRecord);
        let words = core::array::from_fn(|i| 0x1234_0000 + i as u32);
        let mut slot = Slot(abi::FwEventRecord {
            tag: abi::EVENT_TAG_FAULT.to_le(), words: words.map(u32::to_le),
        });
        let (mut cons, mut consumer) = (255u32, 255u32.to_le());
        // SAFETY: this test owns the aligned, initialized slot and cursor.
        let ev = ok!(unsafe { fw::take_event(&slot.0, &mut consumer, &mut cons, false, |_| true) });
        eqs!(u32::from_le(consumer) => 0, cons => 0);
        (slot.0.tag, slot.0.words) = (abi::EVENT_TAG_STAMP.to_le(), [0; 17]);
        eqs!(ev => (abi::EVENT_TAG_FAULT, words));
        // SAFETY: the new record is complete and the test still owns both objects.
        let st = ok!(unsafe { fw::take_event(&slot.0, &mut consumer, &mut cons, false, |_| true) });
        eqs!(st => (abi::EVENT_TAG_STAMP, [0; 17]), u32::from_le(consumer) => 1, cons => 1);
        // SAFETY: same initialized test slot and cursor (classic advances locally).
        let cl = ok!(unsafe { fw::take_event(&slot.0, &mut consumer, &mut cons, true, |_| true) });
        eqs!(cl => st, cons => 2, u32::from_le(consumer) => 1);
    }

    #[test]
    fn test_devctl_release_only_progress() {
        let (mut prod, mut posted) = (1, 1);
        for expected in 2..=16 {
            let (fence, cons) = (fw::devctl_fence(posted), prod);
            (prod, posted) = ok!(fw::devctl_try_advance(prod, cons, posted));
            eqs!(posted => expected, fw::devctl_witnessed(prod, cons, posted) => fence - 1,
                fw::devctl_witnessed(prod, prod, posted) => fence,
                fw::devctl_fence(posted) => fence + 1);
        }
    }

    #[test]
    fn test_devctl_release_wrap() {
        let fence = fw::devctl_fence(255);
        let (prod, posted) = ok!(fw::devctl_try_advance(255, 255, 255));
        eqs!((prod, posted) => (0, 256), fw::devctl_witnessed(prod, 255, posted) => 255,
            fw::devctl_witnessed(prod, 0, posted) => fence);
    }

    #[test]
    fn test_devctl_release_full() {
        eqs!(fw::devctl_try_advance(255, 256, 255) => Err(EBUSY),
            fw::devctl_try_advance(1, 2, 257) => Err(EBUSY));
    }

    #[test]
    fn test_ctx_return_mark() {
        let m = queue::CtxReturnMark::new();
        m.note_released(7);
        eqs!(m.fence(|| 10) => 0);
        m.expose();
        eqs!(m.fence(|| 10) => 10);
        m.note_released(8);
        eqs!(m.fence(|| 11) => 8);
        m.note_retained();
        m.expose();
        m.note_released(9);
        eqs!(m.fence(|| 12) => 12);
        for (w, exp) in [(0, 1), (u64::MAX, u64::MAX - 2)] {
            let m = queue::CtxReturnMark::new();
            m.expose();
            m.note_released(w);
            eqs!(m.fence(|| 99) => exp);
        }
    }

    #[test]
    fn test_render_qrec_ptes() {
        let g17p = ok!(chip::lookup_by_id(0x8140));
        eqs!(chip::PAGE_SIZE => 0x4000, fw::SKSM_RENDER_QUEUE_SIZE => 7 * chip::PAGE_SIZE);
        let (base, pages): (u64, [u64; 7]) =
            (0x1_0000_0000, core::array::from_fn(|i| 0x4000_0000 + i as u64 * 0x4000));
        let m5 = chip::CHIPS.iter().filter(|s| s.is_m5_family());
        for spec in Iterator::chain(core::iter::once(g17p), m5) {
            let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
            ok!(pt.map_fw_pages_with(base, &pages, |i| fw::render_queue_pte(spec, i)));
            for (i, phys) in pages.into_iter().enumerate() {
                let pte = if spec.chip_id == 0x8140 && !spec.is_m5_family() && i < 2 {
                    uat::PTE_FW_CACHED_RW
                } else { uat::PTE_FW_SHARED_RW };
                eqs!(pt.lookup(base + i as u64 * 0x4000) => uat::encode_fw_pte(phys, pte));
            }
        }
    }

    #[test]
    fn test_cached_qrec_release_fence() {
        let mut pool = fw::FwPoolInner::default();
        let (family, fence) = (CachedFamily::Qrec, fw::devctl_fence(255));
        for poisoned in [true, false] {
            checks!(pool.reserve_cached(family, fw::SKSM_RENDER_QUEUE_SIZE));
            pool.retain(kunit_fw_obj(family, fence, poisoned));
        }
        checks!(pool.take_ctx(u64::MAX).is_none(), pool.take_qrec(fence - 1, fence + 1).is_none(),
            pool.take_qrec(fence + 1, fence - 1).is_none(),
            pool.take_qrec(fence + 1, fence).is_none());
        let (prod, posted) = ok!(fw::devctl_try_advance(0, 0, fence));
        let consumed = fw::devctl_witnessed(prod, prod, posted);
        eqs!(ok!(pool.take_qrec(consumed, posted)).kunit_fence() => fence);
        checks!(pool.take_qrec(u64::MAX, u64::MAX).is_none());
        eqs!(pool.stats.qrec_retained => 1);
    }

    #[test]
    fn test_cached_qrec_churn() {
        let mut pool = fw::FwPoolInner::default();
        let (f, sz) = (CachedFamily::Qrec, fw::SKSM_RENDER_QUEUE_SIZE);
        checks!(pool.reserve_cached(f, sz));
        pool.stats.allocated(f, true);
        for cycle in 0..128 {
            let fence = fw::devctl_fence(cycle * 2);
            pool.retain(kunit_fw_obj(f, fence, false));
            checks!(pool.take_qrec(fence, fence).is_none());
            eqs!(ok!(pool.take_qrec(fence + 1, fence + 1)).kunit_fence() => fence,
                pool.cached.total_objs => 1, pool.stats.qrec_retained => 0);
        }
        eqs!(pool.stats.qrec_fresh => 1, pool.stats.qrec_reused => 128,
            pool.stats.qrec_uncached => 0);
        for _ in 1..fw::FW_CACHED_QREC_MAX { checks!(pool.reserve_cached(f, sz)); }
        for _ in 0..fw::FW_CACHED_QREC_MAX { pool.retain(kunit_fw_obj(f, 300, false)); }
        checks!(!pool.reserve_cached(f, sz), pool.take_qrec(400, 300).is_none());
        eqs!(pool.stats.qrec_retained => fw::FW_CACHED_QREC_MAX, pool.cached.desc_bytes => 0,
            pool.cached.ctx_count => 0);
        pool.cached.mark_released();
        checks!(!pool.reserve_cached(f, sz), pool.take_qrec(400, 400).is_none());
    }

    #[test]
    fn test_cached_ctx_churn() {
        let mut pool = fw::FwPoolInner::default();
        for _ in 0..128 {
            let entry = if let Some(entry) = pool.take_ctx(0) { entry } else {
                let cached = pool.reserve_cached(CachedFamily::Context, 0xc000);
                pool.stats.allocated(CachedFamily::Context, cached);
                checks!(cached);
                kunit_fw_obj(CachedFamily::Context, 0, false)
            };
            eqs!(pool.stats.ctx_retained => 0);
            pool.retain(entry);
            eqs!(pool.stats.ctx_retained => 1, pool.cached.ctx_count => 1,
                pool.cached.total_objs => 1);
        }
        eqs!(pool.stats.ctx_fresh => 1, pool.stats.ctx_reused => 127, pool.stats.ctx_uncached => 0);
    }

    #[test]
    fn test_cached_ctx_fence_order() {
        let mut pool = fw::FwPoolInner::default();
        for fence in [12, 10, 9] {
            checks!(pool.reserve_cached(CachedFamily::Context, 0xc000));
            pool.retain(kunit_fw_obj(CachedFamily::Context, fence, false));
        }
        checks!(pool.take_ctx(8).is_none());
        eqs!(pool.stats.ctx_fence_pending => 1, ok!(pool.take_ctx(10)).kunit_fence() => 10,
            pool.stats.ctx_fence_pending => 1, ok!(pool.take_ctx(12)).kunit_fence() => 12,
            ok!(pool.take_ctx(12)).kunit_fence() => 9, pool.cached.total_objs => 3,
            pool.stats.ctx_retained => 0);
    }

    #[test]
    fn test_cached_ctx_poison() {
        let mut pool = fw::FwPoolInner::default();
        checks!(pool.reserve_cached(CachedFamily::Context, 0xc000));
        let killed = kunit_fw_obj(CachedFamily::Context, 0, true);
        eqs!(killed.kunit_fence() => u64::MAX);
        pool.retain(killed);
        checks!(pool.take_ctx(u64::MAX).is_none());
        eqs!(pool.stats.ctx_poisoned => 1, pool.stats.ctx_retained => 1,
            pool.stats.ctx_fence_pending => 0);
    }

    #[test]
    fn test_cached_ctx_excludes_descriptors() {
        let mut pool = fw::FwPoolInner::default();
        let d = CachedFamily::Descriptor;
        let c1 = pool.reserve_cached(d, 0xc000);
        pool.stats.allocated(d, c1);
        pool.retain(kunit_fw_obj(d, 0, false));
        let c2 = pool.reserve_cached(d, fw::FW_CACHED_DESC_MAX_BYTES);
        pool.stats.allocated(d, c2);
        checks!(c1, !c2, pool.take_ctx(u64::MAX).is_none());
        eqs!(pool.stats.desc_fresh => 1, pool.stats.desc_uncached => 1,
            pool.stats.desc_retained => 1, pool.stats.ctx_reused => 0,
            pool.stats.ctx_uncached => 0, pool.cached.ctx_count => 0);
    }

    #[test]
    fn test_gem_export_refuses_vm_private() {
        let priv_f = uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE;
        let wb = uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_WRITEBACK;
        checks!(gem::user_bo_exportable(0), gem::user_bo_exportable(wb),
            !gem::user_bo_exportable(priv_f), !gem::user_bo_exportable(priv_f | wb));
    }

    #[test]
    fn test_m5_restart_blame() {
        use fw::{m5_restart_blame as blame, progress_verdict as pv, restart_blamed_qid as qid,
                 M5Blame, Progress};
        const NONE: u32 = u32::MAX;
        let prog = |suspects, guilty| Some(Progress { suspects, guilty, failed: 0 });
        let alone = [(7, 6, 8, 1usize), (35, NONE, 8, 0)];
        let shared = [
            (35, NONE, 8, 1usize), (36, NONE, 8, 1), (37, NONE, 8, 1),
            (7, 6, 8, 1), (38, NONE, 9, 0), (9, 8, 9, 1),
        ];
        eqs!(qid(0x7) => 7, blame(7, alone) => M5Blame::Render(8),
            pv([(8, false, false)]) => prog(1 << 8, 0),
            pv([(8, true, false)]) => prog(1 << 8, 1 << 8),
            qid(0x24) => 36, blame(36, shared) => M5Blame::Compute,
            pv([(8, false, false), (9, false, false)]).map(|p| p.guilty) => Some(0),
            qid(0x9) => 9, blame(9, shared) => M5Blame::Render(9),
            blame(8, shared) => M5Blame::Render(9),
            blame(9, [(9, 8, 9, 0usize)]) => M5Blame::Idle, blame(40, shared) => M5Blame::Unowned,
            qid(u32::MAX) => -1, qid(128) => -1, blame(-1, shared) => M5Blame::Unowned,
            blame(qid(u32::MAX), shared) => M5Blame::Unowned);
    }

    #[test]
    fn test_m5_progress_rule_j714s_integ7() {
        use fw::{m5_restart_blame as blame, progress_verdict as pv, restart_blamed_qid as qid,
                 M5Blame, Progress};
        const NONE: u32 = u32::MAX;
        let (inn, hang, late) = (stamp_slot!(7), stamp_slot!(9), stamp_slot!(9));
        let push = |s: &fence::StampSlot, p: *const u64| {
            let mut pr = Value::value(s.prepare(false))?;
            Value::value(s.push_full(&mut pr, None, fence::FwTimes::M5Render(p)))
        };
        let queues = |i, h| [
            (40, NONE, 8, 1usize), (41, NONE, 8, 1), (42, NONE, 8, 1),
            (7, 6, 8, i), (43, NONE, 9, 1), (9, 8, 9, h),
        ];
        let verdict = |g| pv([
            (8, inn.running_before(g), inn.vm_failed()),
            (9, hang.running_before(g), hang.vm_failed()),
        ]);
        let prog = |suspects, guilty| Some(Progress { suspects, guilty, failed: 0 });
        let (queued, running) = ([0u64; 4], [5000u64, 0, 6000, 0]);
        let done = [5000u64, 0, 6000, 6000 + fence::COMMAND_TIMESTAMP_HZ];
        let both = (1u64 << 8) | (1u64 << 9);
        let _ = (ok!(push(&inn, queued.as_ptr())), ok!(push(&hang, running.as_ptr())));
        let bl = |q| blame(q, queues(inn.in_flight(), hang.in_flight()));
        eqs!(qid(0x6) => 6, bl(6) => M5Blame::Render(8),
            (inn.running_start(), hang.running_start()) => (None, Some(5000)),
            verdict(2) => prog(both, 0));
        for s in [&inn, &hang] { s.note_running(2); s.abort_all(ECANCELED); }
        let (_, si2) = ok!(push(&inn, done.as_ptr()));
        eqs!(inn.retire_hardirq(si2, 1) => 1);
        let _ = (ok!(push(&inn, running.as_ptr())), ok!(push(&hang, running.as_ptr())));
        eqs!(qid(0x9) => 9, bl(9) => M5Blame::Render(9), verdict(3) => prog(both, 1 << 9));
        let _ = ok!(push(&late, queued.as_ptr()));
        checks!(late.running_start().is_none());
        late.abort_all(ECANCELED);
        let _ = ok!(push(&late, running.as_ptr()));
        checks!(!late.running_before(3));
        late.note_running(3);
        checks!(late.running_before(4));
    }

    #[test]
    fn test_chip_table_coverage() {
        /* 8 Tier 3 G13/G14 + 5 Classic G15 + G16G/G16S/G16C + 2 G17P + 3 T6050 + 2 T8142 + G18G. */
        eqs!(chip::CHIPS.len() => 24, ok!(chip::lookup_by_id(0x6050)).gpu_variant => 'S' as u32);
        let ids = [
            0x8103, 0x6000, 0x6001, 0x6002, 0x8112, 0x6020, 0x6021, 0x6022, 0x8122, 0x6030,
            0x6031, 0x6032, 0x6034, 0x8132, 0x6040, 0x6041, 0x8140, 0x6050, 0x8142, 0x8152,
        ];
        checks!(ids.iter().all(|&id| chip::lookup_by_id(id).is_some()),
            chip::lookup_by_id(0xdead).is_none());
        let g15g = ok!(chip::lookup_by_id(0x8122));
        eqs!((g15g.gpu_gen, g15g.gpu_variant, g15g.hal_gen) => (15, 'G' as u32, 100),
            (g15g.max_tile_buffer_bytes, g15g.vm_compute_pipes, g15g.max_mesh_workgroups) => (32768, 2, 128),
            g15g.default_sgx_phys => 0x02_9000_0000);
        checks!(g15g.is_classic(), g15g.is_classic_g15(), !g15g.is_classic_g16(),
            !g15g.is_multicluster_host_block(), !g15g.has_classic_ring_header_tx(),
            g15g.has_flag(chip::CHIP_F_IDLE_POWER_OFF), !g15g.has_flag(chip::CHIP_F_AXI2AF),
            !g15g.has_flag(chip::CHIP_F_PMP_GPU_PREP),
            g15g.has_flag(chip::CHIP_F_ADT_OPPS),
            g15g.has_flag(chip::CHIP_F_NO_VERTEX_CLUSTERING),
            g15g.has_flag(chip::CHIP_F_SOFT_FAULTS_DEFAULT));
        /* Soft faults are on by default on the M3, the M3 Pro and every part from the M4 on. */
        for spec in chip::CHIPS.iter() {
            let on = spec.gpu_gen >= 16 || matches!(spec.chip_id, 0x8122 | 0x6030);
            eqs!(spec.has_flag(chip::CHIP_F_SOFT_FAULTS_DEFAULT) => on);
        }
        let compute = |s: &chip::ChipSpec| (s.compute_channels(), s.firmware_cross_waits(),
            s.compute_visible_completion(), s.firmware_render_cross_waits());
        for (id, cnt, var, board, comp) in [
            (0x0b03_1100, 0x0011_020a, 'S', &chip::M5_J714, (3, true, true, true)),
            (0x0b04_1100, 0x0011_040a, 'C', &chip::M5_J716C, (1, true, true, true)),
            (0x0b06_1100, 0x0002_040a, 'D', &chip::M5_J775D, (1, false, false, false)),
        ] {
            let s = ok!(chip::select_t6050(id, cnt));
            eqs!((s.chip_id, s.gpu_variant) => (0x6050, var as u32), compute(s) => comp);
            checks!(core::ptr::eq(ok!(s.m5), board), var != 'D' || ok!(s.m5).g17d_forms);
        }
        for spec in chip::CHIPS.iter().filter(|s| s.m5.is_none()) {
            let cross = spec.has_flag(chip::CHIP_F_RENDER_CROSS_WAITS);
            let comp = !spec.is_classic_or_tier3() || spec.is_classic();
            eqs!(compute(spec) => (1, comp, false, cross));
        }
        checks!([(0x0b06_1100, 0x0001_040a), (0x0b04_1100, 0x0002_040a), (0x0a04_1100, 0x0001_040a)]
            .iter().all(|&(id, cnt)| chip::select_t6050(id, cnt).is_none()),
            ok!(chip::lookup_by_id(0x6030)).vm_start <= 0x1_0000_0000);
    }

    #[test]
    fn test_idle_power_off_and_powered_access() {
        use chip::PoweredAccess as P;
        /* Stock g16/hw.rs `FwLayout::{idle_power_off, powered}`, which holds T6030 powered. */
        const IDLE_OFF: &[u32] = &[0x8122, 0x6030, 0x8132];
        for spec in chip::CHIPS.iter() {
            let idle = IDLE_OFF.contains(&spec.chip_id);
            let access = match (idle, spec.chip_id) {
                (false, _) => P::Direct,
                (true, 0x8132) => P::HandoffByte(chip::CLASSIC_HANDOFF_POWERED),
                (true, _) => P::AutoPmHold,
            };
            eqs!(spec.idle_power_off() => idle, spec.powered_access() => access);
            checks!(spec.is_classic() || !spec.idle_power_off());
        }
        eqs!(chip::CLASSIC_LAYOUT_G16G.handoff_powered => Some(0x648),
            chip::CLASSIC_LAYOUT_G15G.handoff_powered => None,
            chip::CLASSIC_LAYOUT_G15S.handoff_powered => None,
            chip::CLASSIC_LAYOUT_G15C.handoff_powered => None,
            chip::CLASSIC_LAYOUT_G15D.handoff_powered => None);
    }

    #[test]
    fn test_read_while_powered_holds_auto_pm() {
        use core::cell::Cell;
        use fw::AutoPm;
        /* Trace nibbles: 1 pstate read, 2 hold, 3 register read, 4 hold released. */
        const PSTATE: u64 = 1;
        const HOLD: u64 = 2;
        const READ: u64 = 3;
        const RELEASE: u64 = 4;
        struct Release<'a>(&'a Cell<u64>);
        impl Drop for Release<'_> {
            fn drop(&mut self) { self.0.set((self.0.get() << 4) | RELEASE); }
        }
        let run = |pstates: &[u32], hold: u8, fail: bool| {
            let trace = Cell::new(0u64);
            let at = Cell::new(0usize);
            let push = |e: u64| trace.set((trace.get() << 4) | e);
            let out = fw::read_while_powered(
                || {
                    push(PSTATE);
                    let i = at.get();
                    at.set(i + 1);
                    pstates.get(i).copied().unwrap_or(0)
                },
                || {
                    push(HOLD);
                    match hold {
                        0 => AutoPm::Held(Release(&trace)),
                        1 => AutoPm::Off,
                        _ => AutoPm::Refused,
                    }
                },
                || {
                    push(READ);
                    if fail { Err(EIO) } else { Ok(7u32) }
                },
            );
            (out, trace.get())
        };
        /* Already off: no PMGR toggle, no register read. */
        eqs!(run(&[0], 0, false) => (None, 0x1));
        /* Powered: hold, look again, read, release after the read. */
        eqs!(run(&[3, 3], 0, false) => (Some(Ok(7)), 0x12134));
        /* Gated between the two looks: no read, the hold is still released. */
        eqs!(run(&[3, 0], 0, false) => (None, 0x1214));
        /* A failing read still releases the hold. */
        eqs!(run(&[3, 3], 0, true) => (Some(Err(EIO)), 0x12134));
        /* PMGR refuses (domain not on): no read. */
        eqs!(run(&[3, 3], 2, false) => (None, 0x12));
        /* Automatic PM not on: nothing can gate the GPU, read after the look. */
        eqs!(run(&[3, 3], 1, false) => (Some(Ok(7)), 0x1213));
    }

    /// Automatic PM is never turned on under a live hold: the last hold to end does it.
    #[test]
    fn test_enable_auto_pm_waits_for_holds() {
        use core::cell::Cell;
        let sets = Cell::new(0u32);
        let set = || { sets.set(sets.get() + 1); Ok(()) };
        let mut pm = fw::ClassicAutoPm { enabled: false, holds: 0 };
        checks!(pm.enable(set).is_ok());
        eqs!((pm.enabled, sets.get()) => (true, 1));

        /* Enabled again after a sleep, with two register reads still under way. */
        let mut pm = fw::ClassicAutoPm { enabled: false, holds: 2 };
        sets.set(0);
        checks!(pm.enable(set).is_ok());
        eqs!((pm.enabled, sets.get()) => (true, 0));
        checks!(pm.release(set).is_ok());
        eqs!((pm.holds, sets.get()) => (1, 0));
        checks!(pm.release(set).is_ok());
        eqs!((pm.holds, sets.get()) => (0, 1));

        /* Paused or withdrawn under a hold: the hold leaves it off. */
        let mut pm = fw::ClassicAutoPm { enabled: false, holds: 1 };
        sets.set(0);
        checks!(pm.release(set).is_ok());
        eqs!((pm.holds, sets.get()) => (0, 0));

        /* PMGR refused: not on. */
        checks!(pm.enable(|| Err(EBUSY)).is_err(), !pm.enabled);
    }

    type AuxTable<'a> = (&'a [u64], &'a [[u32; chip::M5_PERF_TABLES]], u32);
    type M5Tables = (
        [u64; 14], [[u32; chip::M5_PERF_TABLES]; 14], [[u32; chip::M5_PERF_TABLES]; 14],
        [u64; 14], [[u32; chip::M5_PERF_TABLES]; 14],
    );

    fn m5_board_rows(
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

    fn m5_fill_tables(board: &chip::M5Board) -> Option<M5Tables> {
        let (table, aux_table) = (board.perf_states?, board.aux_perf_states?);
        let (mut hz, mut aux_hz, z) = ([0u64; 14], [0u64; 14], [[0u32; chip::M5_PERF_TABLES]; 14]);
        let (mut core, mut sram, mut aux_core) = (z, z, z);
        for (((h, c), s), st) in hz.iter_mut().zip(&mut core).zip(&mut sram).zip(table) {
            *h = u64::from(st.0) * 1_000_000;
            for t in 0..board.perf_tables {
                *ok!(c.get_mut(t)) = *ok!(st.1.get(t)) * 1000;
                *ok!(s.get_mut(t)) = *ok!(st.2.get(t)) * 1000;
            }
        }
        for ((h, c), st) in aux_hz.iter_mut().zip(&mut aux_core).zip(aux_table) {
            (*h, c[0], c[1]) = (u64::from(st.0) * 1_000_000, st.1[0] * 1000, st.1[1] * 1000);
        }
        Some((hz, core, sram, aux_hz, aux_core))
    }

    #[test]
    fn test_m5_max_loader_voltages() {
        use chip::LoaderOppError as E;
        let board = &chip::M5_J716C;
        let (table, aux_table) = (ok!(board.perf_states), ok!(board.aux_perf_states));
        let (mut cells, z) = ([4u32; 14], [[0u32; chip::M5_PERF_TABLES]; 14]);
        let r = ok!(m5_board_rows(board, 1, &[0; 14], &z, &z, &cells, None));
        eqs!(r.loader => Err(E::NotFilled), (r.states, r.aux) => (*table, Some(*aux_table)));
        let (mut hz, mut core, sram, aux_hz, mut aux_core) = ok!(m5_fill_tables(board));
        for c in &mut core { c[2] += 5000; }
        aux_core[12][0] += 10_000;
        let r = ok!(m5_board_rows(board, 1, &hz, &core, &sram, &cells,
            Some((&aux_hz, &aux_core, 775_000))));
        eqs!(r.loader => Ok(15), r.states[5].1 => [740, 725, 730, 740, 0, 0, 0, 0],
            r.states[13].2 => table[13].2, ok!(r.aux)[12] => (1578, [985, 0], [985, 0]),
            ok!(r.aux)[3] => aux_table[3]);
        for aux in [
            None, Some((&aux_hz[..], &aux_core[..], 775_500)),
            Some((&aux_hz[..13], &aux_core[..13], 775_000)),
        ] {
            let r = ok!(m5_board_rows(board, 1, &hz, &core, &sram, &cells, aux));
            eqs!(r.loader => Err(E::Shape), r.states => *table);
        }
        aux_core[4][0] += 55_000;
        let r = ok!(m5_board_rows(board, 1, &hz, &core, &sram, &cells,
            Some((&aux_hz, &aux_core, 775_000))));
        eqs!(r.loader => Err(E::Voltage(4)), (r.states, r.aux) => (*table, Some(*aux_table)));
        aux_core[4][0] -= 55_000;
        let full = Some((&aux_hz[..], &aux_core[..], 775_000));
        cells[7] = 3;
        let r = ok!(m5_board_rows(board, 1, &hz, &core, &sram, &cells, full));
        eqs!(r.loader => Err(E::Shape), r.states => *table);
        cells[7] = 4;
        eqs!(ok!(m5_board_rows(board, 1, &hz[..13], &core[..13], &sram[..13], &cells[..13], full))
            .loader => Err(E::Shape));
        hz[3] += 1_000_000;
        let r = ok!(m5_board_rows(board, 1, &hz, &core, &sram, &cells, full));
        eqs!(r.loader => Err(E::State(3)), r.states => *table);
        hz[3] -= 1_000_000;
        core[9][1] += 55_000;
        eqs!(ok!(m5_board_rows(board, 1, &hz, &core, &sram, &cells, full)).loader
            => Err(E::Voltage(9)));
    }

    #[test]
    fn test_m5_ultra_loader_voltages() {
        let board = &chip::M5_J775D;
        let (table, aux_table) = (ok!(board.perf_states), ok!(board.aux_perf_states));
        eqs!(chip::aux_lanes(aux_table) => 2,
            chip::aux_lanes(ok!(chip::M5_J716C.aux_perf_states)) => 1,
            aux_table[2] => (486, [660, 655], [775, 775]),
            aux_table[13] => (1620, [1075, 1085], [1075, 1085]));
        let cells = [board.perf_tables as u32; 14];
        let (hz, core, sram, aux_hz, mut aux_core) = ok!(m5_fill_tables(board));
        aux_core[11][1] += 10_000;
        let aux = Some((&aux_hz[..], &aux_core[..], 775_000));
        let r = ok!(m5_board_rows(board, 2, &hz, &core, &sram, &cells, aux));
        eqs!(r.loader => Ok(1), r.states => *table,
            ok!(r.aux)[11] => (1470, [945, 965], [945, 965]), ok!(r.aux)[6] => aux_table[6]);
        let r = ok!(m5_board_rows(board, 1, &hz, &core, &sram, &cells, aux));
        eqs!(r.loader => Err(chip::LoaderOppError::Shape),
            (r.states, r.aux) => (*table, Some(*aux_table)));
        aux_core[6][1] += 55_000;
        let r = ok!(m5_board_rows(board, 2, &hz, &core, &sram, &cells,
            Some((&aux_hz[..], &aux_core[..], 775_000))));
        eqs!(r.loader => Err(chip::LoaderOppError::Voltage(6)),
            (r.states, r.aux) => (*table, Some(*aux_table)));
    }

    #[test]
    fn test_m5_submission_history() {
        use fw::m5_history_slot as slot;
        let hz = 1_000_000_000;
        eqs!(qos::firmware_time(hz, hz) => 24_000_000,
            slot(1_041_666, hz, 100_000, 4) => Some(0), slot(1_041_667, hz, 100_000, 4) => Some(1),
            slot(4_166_667, hz, 100_000, 4) => Some(0),
            slot(25_000, 24_000_000, 100_000, 4) => Some(1),
            slot(25_000, 0, 100_000, 4) => None, slot(hz, hz, 0, 4) => None,
            slot(1_041_667, hz, 100_000, 1) => None);
    }

    #[test]
    fn test_sksm_ring_ptes() {
        let (single, g17p) = (ok!(chip::lookup_by_id(0x6040)), ok!(chip::lookup_by_id(0x8140)));
        eqs!(fw::sksm_ring_ptes(single) => (uat::PTE_FW_SHARED_RW, uat::PTE_GPU_FW_SHARED_RW),
            fw::render_queue_pte(single, 0) => uat::PTE_FW_SHARED_RW,
            fw::sksm_ring_ptes(g17p) => (uat::PTE_FW_CACHED_RW, uat::PTE_FW_CACHED_RW));
        for spec in chip::CHIPS.iter().filter(|s| s.is_m5_family()) {
            eqs!(fw::sksm_ring_ptes(spec) => (uat::PTE_FW_CACHED_RW, uat::PTE_GPU_FW_SHARED_RW));
        }
    }

    #[test]
    fn test_uat_pte_encoding_and_slc() {
        let rw = uat::encode_user_pte(0x4000_0000, VM_RW | VM_CA);
        let ro = uat::encode_user_pte(0x4000_0000, VM_RO | VM_CA);
        let uc = uat::encode_user_pte(0x4000_0000, VM_RO);
        eqs!((rw >> 2) & 7 => 0, (uc >> 2) & 7 => 2,
            ro & (1u64 << 54) => 0, ro & (1u64 << 53) => 0);
        checks!(rw & (1u64 << 54) != 0);
    }

    #[test]
    fn test_ring_wrap_and_decode() {
        let (mut buf, mut pkt, mut pkt_buf) = ([0u8; 256], [0u8; 256], [0u8; 256]);
        let hdr = pkt_hdr(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
            core::mem::size_of::<uapi::drm_aurora_pkt_hdr>()
                + core::mem::size_of::<uapi::drm_aurora_pkt_compute>());
        let off = put_pod(&mut pkt, 0, &hdr);
        put_pod(&mut pkt, off, &uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x10_0000_4000, cdm_ctrl_stream_end: 0x10_0000_8000,
            ..Default::default()
        });
        for i in 0..hdr.size_bytes as usize {
            *ok!(buf.get_mut((240 + i) & 255)) = *ok!(pkt.get(i));
        }
        let mut cons = 240u32;
        let res = ok!(ring::read_next(
            ring::RingView::from_slice(&buf), 255, &mut cons, 240 + hdr.size_bytes,
            &mut pkt_buf, &ring::RenderLimits::KUNIT, None,
        ));
        checks!(res.is_some());
        let (decoded, is_nop) = ok!(res);
        checks!(!is_nop);
        eqs!(decoded.compute.cdm_ctrl_stream_base => 0x10_0000_4000, cons => 240 + hdr.size_bytes);
    }

    #[test]
    fn test_cmd_encoders() {
        let mut buf = kbuf!(0x1000);
        cmd::encode_classic_compute(&mut buf, None, &cmd::ComputeEncodeParams {
            desc_low_va: 0x70_0000_0000, desc_fw_va: 0xffff_fc20_0010_0000,
            cdm_base_va: 0x10_0000_4000, cdm_end_va: 0x10_0000_8000,
            usc_exec_base: 0x10_0000_0000, preempt_va: 0xffff_fc20_0020_0000,
            stamp_va: 0xffff_fc20_0030_0000, context_id: 5, stamp_val: 0x100,
            event_slot: 15, uma_slot: 1, ..Default::default()
        });
        check_words!(rd32, &buf; 0 => 3, 12 => 5);
    }

    #[test]
    fn test_vm_bind_break_before_make() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let mut brk = vm::BindBreaks::default();
        let (pg, va) = (0x4000, 0x200_0000 - 0x4000);
        ok!(pt.prepare(va, 3 * pg));
        eqs!(brk.clear(&mut pt, va, 3 * pg, false) => None);
        pt.write_user(va, 3 * pg, VM_RO, |_| 0x4000_0000);
        eqs!(brk.clear(&mut pt, va, 2 * pg, false) => Some((va, 2 * pg)),
            pt.lookup(va) => 0, pt.lookup(va + pg) => 0);
        checks!(pt.lookup(va + 2 * pg) != 0);
        pt.write_user(va, 2 * pg, VM_RO, |_| 0x5000_0000);
        eqs!(pt.lookup(va) & uat::PTE_ADDR_MASK => 0x5000_0000,
            brk.clear(&mut pt, va, pg, true) => None,
            brk.clear(&mut pt, va, pg, false) => Some((va, pg)),
            brk.clear(&mut pt, va, pg, false) => None);
    }

    #[test]
    fn test_uat_batch_map_and_unmap() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let base_va = 0x1ffe_c000u64; // Spans 32 MiB L3 boundary.
        let pages: [u64; 8] = core::array::from_fn(|i| 0x4000_0000 + i as u64 * 0x4000);
        ok!(pt.map_user_pages(base_va, &pages, VM_RW | VM_CA));
        for (i, &pa) in pages.iter().enumerate() {
            let pte = pt.lookup(base_va + i as u64 * 16384);
            eqs!(pte & uat::PTE_ADDR_MASK => pa, (pte >> 2) & 7 => 0);
        }
        eqs!(pt.unmap_range(base_va + 16384, 5 * 16384) => 5,
            pt.lookup(base_va + 16384) => 0, pt.lookup(base_va + 5 * 16384) => 0);
        checks!(pt.lookup(base_va) != 0, pt.lookup(base_va + 6 * 16384) != 0);
    }

    #[test]
    fn test_pt_reprot_user_keeps_pages() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let (va, size, phys) =
            (0x1_0200_0000u64 - 2 * 16384, 4 * 16384u64, |i: u64| 0x4000_0000 + i * 16384);
        ok!(pt.prepare(va, size));
        pt.write_user(va, size, VM_RW | VM_CA, |i| phys(i as u64));
        eqs!(pt.clear_range(va + 16384, 16384) => 1);
        let p0 = phys(0);
        checks!(uat::encode_user_pte(p0, VM_RW | VM_CA) != uat::encode_user_pte(p0, VM_RW));
        eqs!(pt.reprot_user(va, size, VM_RW) => 3);
        for i in [0u64, 2, 3] {
            eqs!(pt.lookup(va + i * 16384) => uat::encode_user_pte(phys(i), VM_RW));
        }
        eqs!(pt.lookup(va + 16384) => 0, pt.reprot_user(va + size, 16384, VM_RW) => 0,
            pt.reprot_user(0x2_0000_0000, 16384, VM_RW) => 0, pt.unmap_range(va, size) => 3);
        free_pt(&mut pt);
    }

    #[test]
    fn test_pt_downgrade_cached_range() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let va = 0x70_0000_0000u64;
        let cached_pages = [0x4000_0000u64, 0x4000_4000];
        let uncached_pages = [0x4000_8000u64, 0x4000_c000];
        ok!(pt.map_fw_pages(va, &cached_pages, uat::PTE_GPU_CACHED_RW));
        ok!(pt.map_fw_pages(va + 2 * 16384, &uncached_pages, uat::PTE_GPU_SHARED_RW));
        eqs!(pt.downgrade_cached_range(va, 4 * 16384) => 2);
        eqs!(
            pt.lookup(va) => cached_pages[0] | uat::PTE_GPU_SHARED_RW,
            pt.lookup(va + 16384) => cached_pages[1] | uat::PTE_GPU_SHARED_RW,
            pt.lookup(va + 2 * 16384) => uncached_pages[0] | uat::PTE_GPU_SHARED_RW,
            pt.downgrade_cached_range(va, 4 * 16384) => 0,
            pt.unmap_range(va, 4 * 16384) => 4
        );
        free_pt(&mut pt);
    }

    #[test]
    fn test_vm_downgrade_cached_overlaps() {
        const PG: u64 = 0x4000;
        let (c_rw, c_ro) = (VM_RW | VM_CA, VM_RO | VM_CA);
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let mut maps = vm::Mappings::new();
        ok!(maps.reserve(8, GFP_KERNEL));
        let (base, phys) = (0x1_0000_0000u64, |i: u64| 0x4000_0000 + i * PG);
        eqs!(maps.count_overlapping_cached(base, 8 * PG) => (0, false),
            vm::downgrade_cached_range(&mut pt, &mut maps, base, 8 * PG) => None);
        ok!(pt.prepare(base, 12 * PG));
        for (start, pgs, prot) in [(0, 4, c_rw), (6, 2, VM_RW), (10, 2, c_ro)] {
            pt.write_user(base + start * PG, pgs * PG, prot, |i| phys(start + i as u64));
            maps.insert(base + start * PG, vm::VmMapping {
                size: pgs * PG, bo_offset: 0, prot, single_page: false, evicted: false, _bo: None,
            });
        }
        eqs!(maps.count_overlapping_cached(base + 5 * PG, 4 * PG) => (1, false),
            vm::downgrade_cached_range(&mut pt, &mut maps, base + 5 * PG, 4 * PG) => None,
            maps.count_overlapping_cached(base + PG, 2 * PG) => (1, true),
            vm::downgrade_cached_range(&mut pt, &mut maps, base + PG, 2 * PG)
                => Some((base + PG, base + 3 * PG)));
        for (i, p) in [(0, c_rw), (1, VM_RW), (2, VM_RW), (3, c_rw)] {
            eqs!(pt.lookup(base + i * PG) => uat::encode_user_pte(phys(i), p));
        }
        eqs!(maps.count_overlapping_cached(base + 6 * PG, 5 * PG) => (2, true),
            vm::downgrade_cached_range(&mut pt, &mut maps, base + 6 * PG, 5 * PG)
                => Some((base + 10 * PG, base + 11 * PG)),
            pt.lookup(base + 10 * PG) => uat::encode_user_pte(phys(10), VM_RO),
            pt.lookup(base + 11 * PG) => uat::encode_user_pte(phys(11), c_ro),
            pt.unmap_range(base, 12 * PG) => 8);
        free_pt(&mut pt);
    }

    #[test]
    fn test_pt_const_slots() {
        const PG: u64 = 0x4000;
        const SLOT: u64 = 1 << 25;
        let (zero, scratch) =
            (uat::encode_user_pte(0x4000_0000, VM_RO), uat::encode_user_pte(0x4000_4000, VM_RW));
        let set_c = |pt: &mut uat::PgTable, va, sz, k, p| {
            ok!(pt.prepare_const(va, sz, k, p));
            pt.write_const(va, sz, k);
        };
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let (base, size, before) = (0x10_0000_0000u64, 2 * SLOT + 2 * PG, pt.pt_pages);
        set_c(&mut pt, base, size, uat::CONST_ZERO, zero);
        let c = pt.l3_dma_of(base);
        checks!(c != 0, pt.l3_dma_of(base + 2 * SLOT) != c);
        eqs!(pt.pt_pages => before + 3, pt.l3_dma_of(base + SLOT) => c,
            pt.lookup(base + 5 * PG) => zero, pt.lookup(base + 2 * SLOT + PG) => zero,
            pt.lookup(base + 2 * SLOT + 2 * PG) => 0);
        ok!(pt.prepare_clear(base + SLOT + PG, PG, false));
        checks!(pt.l3_dma_of(base + SLOT) != c);
        eqs!(pt.pt_pages => before + 4, pt.lookup(base + SLOT) => zero,
            pt.clear_range(base + SLOT + PG, PG) => 1,
            pt.lookup(base + SLOT + PG) => 0, pt.lookup(base + SLOT + 2 * PG) => zero,
            pt.clear_range(base, SLOT) => 2048, pt.l3_dma_of(base) => 0, pt.lookup(base) => 0);
        checks!(!pt.reclaim_empty(base, 3 * SLOT));
        checks!(pt.take_freed_pt().is_empty());
        set_c(&mut pt, base, SLOT, uat::CONST_SCRATCH, scratch);
        eqs!(pt.lookup(base + PG) => scratch);
        set_c(&mut pt, base, SLOT, uat::CONST_ZERO, zero);
        eqs!(pt.l3_dma_of(base) => c);
        checks!(pt.prepare_const(base, SLOT, uat::CONST_ZERO, scratch).is_err());
        let b2 = base + 8 * SLOT;
        ok!(pt.prepare_clear(b2 + PG, PG, true));
        let own = pt.l3_dma_of(b2);
        checks!(own != 0);
        set_c(&mut pt, b2, SLOT, uat::CONST_ZERO, zero);
        eqs!(pt.l3_dma_of(b2) => own, pt.clear_range(b2 + PG, PG) => 1,
            pt.lookup(b2) => zero, pt.lookup(b2 + PG) => 0,
            pt.unmap_range(base, 16 * SLOT) => 3 * 2048, pt.l2_dma(1) => 0);
        free_pt(&mut pt);
    }

    #[test]
    fn test_sg_cursor() {
        eqs!(shim::sg_cursor_selftest() => 0);
    }

    #[test]
    fn test_userptr_headroom_policy() {
        eqs!(shim::userptr_headroom_selftest() => 0);
    }

    #[test]
    fn test_pt_prepare_write_clear_reclaim() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let (va, size, base) = (0x1_0200_0000u64 - 2 * 16384, 4 * 16384u64, pt.pt_pages);
        ok!(pt.prepare(va, size));
        eqs!(pt.pt_pages => base + 3, pt.lookup(va) => 0);
        pt.write_user(va, size, VM_RW, |i| 0x4000_0000 + i as u64 * 16384);
        for i in 0..4u64 {
            eqs!(pt.lookup(va + i * 16384) & uat::PTE_ADDR_MASK => 0x4000_0000 + i * 16384);
        }
        eqs!(pt.clear_range(va, size) => 4, pt.pt_pages => base + 3);
        pt.write_user(va, 16384, VM_RW, |_| 0x5000_0000);
        eqs!(pt.lookup(va) & uat::PTE_ADDR_MASK => 0x5000_0000);
        checks!(!pt.reclaim_empty(va, size));
        let freed = pt.take_freed_pt();
        eqs!(pt.pt_pages => base + 2, freed.len() => 1);
        uat::PgTable::free_pt_pages(core::ptr::null_mut(), freed);
        checks!(pt.lookup(va) != 0, pt.l2_dma(0) != 0);
        eqs!(pt.unmap_range(va, size) => 1, pt.pt_pages => base, pt.l2_dma(0) => 0);
        free_pt(&mut pt);

        let mut pt = ok!(uat::PgTable::new_user(core::ptr::null_mut()));
        ok!(pt.prepare(va, size));
        pt.write_user(va, size, VM_RW, |i| 0x4000_0000 + i as u64 * 16384);
        let tables = pt.pt_pages;
        eqs!(pt.unmap_range(va, size) => 4);
        let freed = pt.take_freed_pt();
        let kept = [ok!(freed.first()).1, ok!(freed.get(1)).1, ok!(freed.get(2)).1];
        eqs!(freed.len() => 3);
        checks!(pt.keep_spare(freed).is_empty());
        eqs!(pt.pt_pages => tables - 3, pt.l2_dma(0) => 0, pt.spare_pages() => 3);
        ok!(pt.prepare(va, size));
        eqs!(pt.pt_pages => tables, pt.lookup(va) => 0, pt.spare_pages() => 0);
        pt.write_user(va, size, VM_RW, |_| 0x5000_0000);
        eqs!(pt.lookup(va + 3 * 16384) & uat::PTE_ADDR_MASK => 0x5000_0000);
        checks!(kept.contains(&pt.l3_dma_of(va)), kept.contains(&pt.l2_dma(0)));
        eqs!(pt.unmap_range(va, size) => 4);
        let freed = pt.take_freed_pt();
        checks!(pt.keep_spare(freed).is_empty());
    }

    #[test]
    fn test_pt_l2_reclaim_and_drain_spare() {
        const PG: u64 = 0x4000;
        const SLOT: u64 = 1 << uat::L2_SHIFT;
        const L1_SPAN: u64 = 1 << uat::L1_SHIFT;
        let p = core::ptr::null_mut();

        let mut pt = ok!(uat::PgTable::new(p));
        let base_pages = pt.pt_pages;
        let va1_a = L1_SPAN;
        let va1_b = L1_SPAN + 7 * SLOT;
        let va1_c = L1_SPAN + 2 * SLOT;
        let va3 = 3 * L1_SPAN + 3 * SLOT;

        /* Map across multiple L1 and L2 slots; verify hardware L3 DMA readback. */
        ok!(pt.map_user_range(va1_a, 0x4000_0000, 2 * PG, VM_RW, false));
        ok!(pt.map_user_range(va1_b, 0x5000_0000, 2 * PG, VM_RO, false));
        ok!(pt.map_user_range(va3, 0x6000_0000, PG, VM_RW, false));
        let l3_a = pt.l3_dma_of(va1_a);
        let l3_b = pt.l3_dma_of(va1_b);
        let l3_3 = pt.l3_dma_of(va3);
        let l2_1 = pt.l2_dma(1);
        let l2_3 = pt.l2_dma(3);
        checks!(l3_a != 0, l3_b != 0, l3_3 != 0, l3_a != l3_b, l2_1 != 0, l2_3 != 0);
        eqs!(l3_a & !uat::PTE_ADDR_MASK => 0, l3_b & !uat::PTE_ADDR_MASK => 0,
            l3_3 & !uat::PTE_ADDR_MASK => 0,
            pt.lookup(va1_a) & uat::PTE_ADDR_MASK => 0x4000_0000,
            pt.lookup(va1_a + PG) & uat::PTE_ADDR_MASK => 0x4000_4000,
            pt.lookup(va1_b + PG) & uat::PTE_ADDR_MASK => 0x5000_4000,
            pt.lookup(va3) & uat::PTE_ADDR_MASK => 0x6000_0000,
            pt.pt_pages => base_pages + 5);
        // SAFETY: `pt.l1_cpu` is a valid L1 page with at least 4 entries.
        let l1_desc_1 = unsafe { core::ptr::read_volatile(pt.l1_cpu.add(1)) };
        eqs!(l1_desc_1 => (l2_1 & uat::PTE_ADDR_MASK) | uat::PTE_VALID | uat::PTE_TABLE);

        /* Link a constant table in L1[1], then drop both owned L3s: L2[1] must stay live. */
        let zero = uat::encode_user_pte(0x7000_0000, VM_RO);
        ok!(pt.prepare_const(va1_c, SLOT, uat::CONST_ZERO, zero));
        pt.write_const(va1_c, SLOT, uat::CONST_ZERO);
        let const_dma = pt.l3_dma_of(va1_c);
        checks!(const_dma != 0, const_dma != l3_a);
        eqs!(pt.clear_range(va1_a, 2 * PG) => 2);
        checks!(!pt.reclaim_empty(va1_a, 2 * PG));
        eqs!(pt.l3_dma_of(va1_a) => 0, pt.l3_dma_of(va1_b) => l3_b, pt.l2_dma(1) => l2_1);
        eqs!(pt.clear_range(va1_b, 2 * PG) => 2);
        checks!(!pt.reclaim_empty(va1_b, 2 * PG));
        eqs!(pt.l3_dma_of(va1_b) => 0, pt.l3_dma_of(va1_c) => const_dma, pt.l2_dma(1) => l2_1);
        free_pt(&mut pt);

        /* Clearing the last constant slot in L1[1] must reclaim the now-empty L2[1]. */
        eqs!(pt.clear_range(va1_c, SLOT) => 2048);
        checks!(pt.reclaim_empty(va1_c, SLOT));
        let freed = pt.take_freed_pt();
        eqs!(freed.len() => 1, ok!(freed.first()).1 => l2_1, pt.l2_dma(1) => 0);
        // SAFETY: `pt.l1_cpu` is a valid L1 page.
        eqs!(unsafe { core::ptr::read_volatile(pt.l1_cpu.add(1)) } => 0);
        uat::PgTable::free_pt_pages(p, freed);

        /* Multi-L1 reclaim drops L1[3]'s L3 and L2 while skipping already-empty L1 slots. */
        eqs!(pt.clear_range(va3, PG) => 1);
        checks!(pt.reclaim_empty(L1_SPAN, 3 * L1_SPAN));
        let freed = pt.take_freed_pt();
        eqs!(freed.len() => 2, pt.l2_dma(3) => 0);
        checks!(freed.iter().any(|&(_, d)| d == l3_3), freed.iter().any(|&(_, d)| d == l2_3));
        // SAFETY: `pt.l1_cpu` is a valid L1 page.
        eqs!(unsafe { core::ptr::read_volatile(pt.l1_cpu.add(3)) } => 0);
        uat::PgTable::free_pt_pages(p, freed);
        /* Only L1 + the shared CONST_ZERO table remain allocated. */
        eqs!(pt.pt_pages => base_pages + 1);

        /* Explicitly preallocated (pinned) L2 stays linked even after its last L3 is unmapped. */
        let pinned_dma = ok!(pt.prealloc_l2(5));
        let va5 = 5 * L1_SPAN;
        ok!(pt.map_user_range(va5, 0x8000_0000, PG, VM_RW, false));
        eqs!(pt.clear_range(va5, PG) => 1);
        checks!(!pt.reclaim_empty(va5, PG));
        eqs!(pt.l2_dma(5) => pinned_dma, pt.l3_dma_of(va5) => 0);
        free_pt(&mut pt);

        /* Remapping the reclaimed L1[1] VA works cleanly and reclaims back to baseline. */
        ok!(pt.map_user_range(va1_a, 0x9000_0000, 2 * PG, VM_RW, false));
        checks!(pt.l2_dma(1) != 0, pt.l3_dma_of(va1_a) != 0);
        eqs!(pt.lookup(va1_a) & uat::PTE_ADDR_MASK => 0x9000_0000,
            pt.lookup(va1_a + PG) & uat::PTE_ADDR_MASK => 0x9000_4000,
            pt.unmap_range(va1_a, 2 * PG) => 2,
            pt.l2_dma(1) => 0);
        free_pt(&mut pt);

        /* User PgTable: drain_spare() frees all cached spares and keeps spare capacity usable. */
        let mut upt = ok!(uat::PgTable::new_user(p));
        let ubase = upt.pt_pages;
        ok!(upt.map_user_range(L1_SPAN, 0x4000_0000, PG, VM_RW, false));
        ok!(upt.map_user_range(L1_SPAN + SLOT, 0x4001_0000, PG, VM_RW, false));
        ok!(upt.map_user_range(2 * L1_SPAN, 0x4002_0000, PG, VM_RW, false));
        eqs!(upt.pt_pages => ubase + 5);
        eqs!(upt.unmap_range(L1_SPAN, 2 * SLOT) => 2, upt.unmap_range(2 * L1_SPAN, PG) => 1);
        let freed = upt.take_freed_pt();
        eqs!(freed.len() => 5, upt.pt_pages => ubase, upt.l2_dma(1) => 0, upt.l2_dma(2) => 0);
        checks!(upt.keep_spare(freed).is_empty());
        eqs!(upt.spare_pages() => 5, upt.drain_spare() => 5,
            upt.spare_pages() => 0, upt.drain_spare() => 0, upt.pt_pages => ubase);

        /* After drain_spare(), keep_spare() must still retain spares without allocating. */
        ok!(upt.map_user_range(L1_SPAN, 0x4003_0000, PG, VM_RW, false));
        eqs!(upt.unmap_range(L1_SPAN, PG) => 1);
        let freed = upt.take_freed_pt();
        eqs!(freed.len() => 2);
        checks!(upt.keep_spare(freed).is_empty());
        eqs!(upt.spare_pages() => 2, upt.drain_spare() => 2, upt.spare_pages() => 0);
    }

    #[test]
    fn test_vm_mapping_trim_and_split() {
        const PG: u64 = 0x4000;
        let mk = |size, bo_offset, single_page| vm::VmMapping {
            size, bo_offset, prot: VM_RW, single_page, evicted: false, _bo: None,
        };
        let span = |m: Option<(u64, &vm::VmMapping)>| m.map(|(s, m)| (s, m.size, m.bo_offset));
        let mut maps = vm::Mappings::new();
        let mut dead: KVVec<kernel::sync::aref::ARef<gem::AuroraBo>> = KVVec::new();
        ok!(maps.reserve(8, GFP_KERNEL));
        maps.insert(4 * PG, vm::VmMapping { evicted: true, ..mk(16 * PG, 0, false) });
        maps.insert(24 * PG, mk(8 * PG, 0, false));
        eqs!(span(maps.find(4 * PG)) => Some((4 * PG, 16 * PG, 0)),
            span(maps.find(20 * PG - 8)) => Some((4 * PG, 16 * PG, 0)),
            maps.count_overlapping(36 * PG, 4 * PG) => 0);
        checks!(maps.find(20 * PG).is_none(), maps.find(4 * PG - 8).is_none(),
            maps.find(32 * PG).is_none(), !maps.clear(36 * PG, 4 * PG, &mut dead));
        eqs!(maps.count_overlapping(8 * PG, 4 * PG) => 1);
        checks!(maps.clear(8 * PG, 4 * PG, &mut dead));
        checks!(ok!(maps.find(4 * PG)).1.evicted, ok!(maps.find(12 * PG)).1.evicted,
            !ok!(maps.find(24 * PG)).1.evicted);
        eqs!(span(maps.find(4 * PG)) => Some((4 * PG, 4 * PG, 0)),
            span(maps.find(12 * PG)) => Some((12 * PG, 8 * PG, 8 * PG)),
            maps.count_overlapping(12 * PG, 16 * PG) => 2);
        checks!(maps.clear(12 * PG, 16 * PG, &mut dead), maps.find(12 * PG).is_none());
        eqs!(span(maps.find(28 * PG)) => Some((28 * PG, 4 * PG, 4 * PG)));
        checks!(maps.clear(6 * PG, 2 * PG, &mut dead));
        eqs!(span(maps.find(4 * PG)) => Some((4 * PG, 2 * PG, 0)));
        maps.insert(40 * PG, mk(8 * PG, 3 * PG, true));
        checks!(maps.clear(42 * PG, PG, &mut dead));
        eqs!(span(maps.find(43 * PG)) => Some((43 * PG, 5 * PG, 3 * PG)));
        checks!(maps.clear(0, 64 * PG, &mut dead), maps.is_empty(), dead.is_empty());
    }

    #[test]
    fn test_vm_mappings_match_page_model() {
        const PG: u64 = 0x4000;
        const PAGES: usize = 96;
        let (mut model, mut maps) = ([None::<(u32, u64)>; PAGES], vm::Mappings::new());
        let mut dead: KVVec<kernel::sync::aref::ARef<gem::AuroraBo>> = KVVec::new();
        let mut seed = 0x2545_f491_4f6c_dd1du64;
        for id in 1..=3000u32 {
            let first = xorshift64(&mut seed, PAGES as u64);
            let len = 1 + xorshift64(&mut seed, (PAGES as u64 - first).min(24));
            let (va, size) = (first * PG, len * PG);
            let rem = maps.count_overlapping(va, size);
            let cov = (first..first + len).any(|p| ok!(model.get(p as usize)).is_some());
            eqs!(rem != 0 => cov);
            ok!(dead.reserve(rem + 2, GFP_KERNEL));
            ok!(maps.reserve(2, GFP_KERNEL));
            eqs!(maps.clear(va, size, &mut dead) => cov);
            for p in first..first + len { *ok!(model.get_mut(p as usize)) = None; }
            if xorshift64(&mut seed, 3) != 0 {
                let bo_offset = xorshift64(&mut seed, 64) * PG;
                maps.insert(va, vm::VmMapping {
                    size, bo_offset, prot: id, single_page: false, evicted: false, _bo: None,
                });
                for p in first..first + len {
                    *ok!(model.get_mut(p as usize)) = Some((id, bo_offset + (p - first) * PG));
                }
            }
            maps.trim();
        }
        for (p, want) in model.iter().enumerate() {
            let va = p as u64 * PG;
            eqs!(maps.find(va + 8).map(|(s, m)| (m.prot, m.bo_offset + (va - s))) => *want);
        }
        let mut end = 0u64;
        for (s, m) in maps.iter() { checks!(s >= end && m.size != 0); end = s + m.size; }
    }

    #[test]
    fn test_asid_pick_stock_order() {
        use uat::pick_asid;
        const N: usize = chip::MAX_ASIDS;
        let put = |a: &mut [u64; N], i, v| { if let Some(x) = a.get_mut(i) { *x = v; } };
        let (mut ret, mut fen) = ([0u64; N], [0u64; N]);
        let all = (5..=62u32).fold(0u64, |m, a| m | (1u64 << a));
        let two = (1u64 << 5) | (1u64 << 7);
        eqs!(pick_asid(all, &ret, &fen, 0, 0) => Some((5, true)));
        put(&mut ret, 5, 1);
        put(&mut fen, 5, 10);
        eqs!(pick_asid(all, &ret, &fen, 0, 99) => Some((6, true)));
        put(&mut ret, 7, 2);
        eqs!(pick_asid(two, &ret, &fen, 0, 9) => Some((7, true)),
            pick_asid(two, &ret, &fen, 0, 10) => Some((5, true)),
            pick_asid(two, &ret, &fen, 1u64 << 5, 10) => Some((7, true)),
            pick_asid(1u64 << 5, &ret, &fen, 1u64 << 5, 10) => Some((5, false)));
        put(&mut fen, 7, 20);
        eqs!(pick_asid(two, &ret, &fen, 0, 9) => Some((5, false)));
        put(&mut fen, 7, 10);
        eqs!(pick_asid(two, &ret, &fen, 0, 9) => Some((5, false)),
            pick_asid(two, &ret, &fen, 1u64 << 5, 9) => Some((7, false)),
            pick_asid(0, &ret, &fen, 0, 99) => None);
    }

    #[test]
    fn test_owner_change_clears_work_slot() {
        let mut rec = [0u8; 0xc0];
        ok!(rec.get_mut(0x38..0x3c)).copy_from_slice(&2u32.to_le_bytes());
        ok!(rec.get_mut(0x10..0x18)).copy_from_slice(&0x1111_0000u64.to_le_bytes());
        cmd::put_sksm_queue_record_new_owner(&mut rec, false, 0x2222_8100, 0x2222_0000);
        check_words!(rd32, &rec; 0x38 => 0);
        check_words!(rd64, &rec; 0x10 => 0x2222_8100, 0x9c => 0x2222_0000);
        let mut m5 = [0u8; 0xc0];
        ok!(m5.get_mut(0x38..0x3c)).copy_from_slice(&2u32.to_le_bytes());
        cmd::put_sksm_queue_record_new_owner(&mut m5, true, 0x2222_8100, 0x2222_0000);
        check_words!(rd32, &m5; 0x38 => 2);
        check_words!(rd64, &m5; 0x70 => 0x2222_0000);
    }

    #[test]
    fn test_asid_bound_with_first_queue() {
        use vm::AsidBinding;
        const VMS: usize = 100;
        const ALL: u64 = !1u64;
        let mut free = ALL;
        let take = |free: &mut u64| -> Result<u32> {
            if *free == 0 { return Err(ENOSPC); }
            let a = free.trailing_zeros();
            *free &= !(1u64 << a);
            Ok(a)
        };
        let mut vms: KVec<AsidBinding> = KVec::new();
        for _ in 0..VMS { ok!(vms.push(AsidBinding::new(), GFP_KERNEL)); }
        let (mut queues, mut total, mut seed) = ([0u32; VMS], 0u32, 0x9e37_79b9_7f4a_7c15u64);
        for _ in 0..20_000 {
            let i = xorshift64(&mut seed, VMS as u64) as usize;
            let q = ok!(queues.get_mut(i));
            if (*q == 0 || xorshift64(&mut seed, 2) == 0) && total < chip::MAX_QUEUE_POOL {
                checks!(ok!(vms.get_mut(i)).attach(|| take(&mut free)).is_ok());
                *q += 1;
                total += 1;
            } else if *q > 0 {
                ok!(vms.get_mut(i)).detach(false, |a| { free |= 1u64 << a; true });
                *q -= 1;
                total -= 1;
            }
            let mut held = 0u64;
            for (b, &q) in vms.iter().zip(queues.iter()) {
                let bound = b.asid() != 0;
                eqs!(bound => q != 0);
                if bound { eqs!(held & (1u64 << b.asid()) => 0); held |= 1u64 << b.asid(); }
            }
            eqs!(held & free => 0, held | free => ALL);
        }
        for (b, q) in vms.iter_mut().zip(queues.iter_mut()) {
            while *q > 0 { b.detach(false, |a| { free |= 1u64 << a; true }); *q -= 1; }
        }
        eqs!(free => ALL);
        for b in vms.iter_mut() {
            eqs!(ok!(b.attach(|| take(&mut free))) => 1,
                b.detach(false, |a| { free |= 1u64 << a; true }) => Some(1));
        }
        let v0 = ok!(vms.first_mut());
        eqs!(free => ALL, v0.attach(|| Err(ENOSPC)).err() => Some(ENOSPC),
            v0.asid() => 0, v0.detach(false, |_| true) => None);
        let v1 = ok!(vms.get_mut(1));
        let a = ok!(v1.attach(|| take(&mut free)));
        eqs!(v1.detach(true, |_| true) => None, v1.asid() => a,
            ok!(v1.attach(|| take(&mut free))) => a, v1.detach(false, |_| false) => None,
            v1.asid() => a, ok!(v1.attach(|| take(&mut free))) => a,
            v1.detach(false, |x| { free |= 1u64 << x; true }) => Some(a), free => ALL);
    }

    #[test]
    fn test_gem_align_overflow_guard() {
        let pg = chip::PAGE_SIZE;
        checks!(gem::align_bo_size(0).is_err(), gem::align_bo_size(usize::MAX).is_err(),
            gem::align_bo_size(usize::MAX - pg + 2).is_err());
        eqs!(ok!(gem::align_bo_size(1)) => pg, ok!(gem::align_bo_size(pg)) => pg,
            ok!(gem::align_bo_size(pg + 1)) => pg * 2);
    }

    #[test]
    fn test_security_ring_prot_and_reserved_va_guards() {
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let csz = core::mem::size_of::<uapi::drm_aurora_pkt_compute>();
        let (ssz, rsz) = (core::mem::size_of::<uapi::drm_aurora_sub_hdr>(), 40usize);
        let comp = |sampler_count| uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x10_0000_4000, cdm_ctrl_stream_end: 0x10_0000_8000,
            sampler_count, ..Default::default()
        };
        let mut pkt = [0u8; 256];
        let ty = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        let o0 = put_pod(&mut pkt, 0, &pkt_hdr(ty, hsz + csz));
        let n = put_pod(&mut pkt, o0, &comp(u32::MAX));
        checks!(decode_kunit(ok!(pkt.get(..n))).is_err());
        pkt.fill(0);
        let o1 = put_pod(&mut pkt, 0, &pkt_hdr(ty, hsz + csz + ssz + rsz));
        let off = put_pod(&mut pkt, o1, &comp(16));
        put_pod(&mut pkt, off,
            &uapi::drm_aurora_sub_hdr { type_: 2, count: 1, size_bytes: (ssz + rsz) as u32 });
        eqs!(decode_kunit(ok!(pkt.get(..off + ssz + rsz))).err() => Some(EINVAL));
        for (id, rs, re, s, e, want) in [
            (0x6030, 0x7e_0000_0000, 0x7f_0000_0000, 0x70_0400_0000, 0x70_0401_0000, true),
            (0x8140, 0x70_0000_0000, 0x71_0000_0000, 0x10_0200_0000, 0x10_0201_0000, true),
            (0x8140, 0x70_0000_0000, 0x71_0000_0000, 0x10_0000_0000, 0x10_0200_0000, false),
            (0x6050, 0x70_0000_0000, 0x71_0000_0000, 0x11_0408_0000, 0x11_0409_0000, true),
            (0x6050, 0x70_0000_0000, 0x71_0000_0000, 0x12_0000_0000, 0x12_0001_0000, true),
            (0x6050, 0x70_0000_0000, 0x71_0000_0000, 0x40_0000_0000, 0x40_0010_0000, false),
        ] {
            eqs!(vm::Vm::va_overlaps_reserved(ok!(chip::lookup_by_id(id)), rs, re, s, e) => want);
        }
        checks!(vm::Vm::validate_user_prot(0, true).is_err(),
            vm::Vm::validate_user_prot(1u32 << 31, false).is_err(),
            vm::Vm::validate_user_prot(VM_RO, true).is_ok());
        let slot = stamp_slot!(1, 0x00ff_fffe);
        eqs!((ok!(slot.push(true)).1, ok!(slot.push(true)).1, ok!(slot.push(true)).1)
                => (0x00ff_ffff, 0x0100_0000, 0x0100_0001),
            slot.retire_hardirq(1, 1234) => 3, slot.in_flight() => 0,
            slot.retired_lockless() => 0x0100_0001);
    }

    #[test]
    fn test_m5_freelist_and_compute_encoder() {
        let mut fl = [0u8; 0x100];
        for (is_r, e7c, e80) in [(false, 1, 1), (true, 0, 4)] {
            cmd::encode_sksm_freelist_m5(
                &mut fl, 32, 0x11_0410_0000, 0x11_0490_0000, 0xffff_fc20_0040_0000, 8,
                chip::M5_J714.dir_entries(), chip::M5_J714.block_bytes(), chip::PAGE_SIZE, is_r,
            );
            check_words!(rd32, &fl; 0x7c => e7c, 0x80 => e80);
        }
        let (mut d, mut held) = (kbuf!(0x1000), kbuf!(0x1000));
        for (kc, ord, pred, curr) in [(0u32, 1u32, 1u32, 1u32), (1, 2, 1, 2), (2, 3, 2, 3)] {
            let (ch, local, shared) = (kc % 2, u64::from(kc / 2), u64::from(kc));
            eqs!(queue::compute_kick_count(false, shared, local) => kc / 2);
            cmd::encode_sksm_compute_m5(&mut d, &cmd::SksmComputeArgs {
                channel_index: ch, kick_ts: u64::from(kc) + 1,
                kick_count: queue::compute_kick_count(true, shared, local),
                parent_pipelined: kc == 0, stamp_val: (kc + 1) * 0x100, ..compute_args()
            });
            check_words!(rd64, &d; 4 => u64::from(ord), 0xf68 => u64::from(curr));
            check_words!(rd32, &d; 0xf20 => pred, 0xf70 => ord, 0xf58 => ch);
        }
        let reg_val = |d: &[u8], reg: u32| {
            (0..rd32(d, 0x748) as usize).map(|i| 0x40 + i * 12)
                .find(|&o| rd32(d, o) == reg).map(|o| rd64(d, o + 4))
        };
        let margs = cmd::SksmComputeArgs {
            matrix_ops: true, resource_control: 0x94b, resource_policy: 0x200_0040_0020,
            ..compute_args()
        };
        cmd::encode_sksm_compute_m5(&mut d, &margs);
        let op = margs.operand_gva;
        check_words!(rd16, &d; 0x18 => 39, 0x1e => 42);
        check_words!(rd32, &d; 0x748 => 42);
        for (r, v) in [(0x0d4a1, 0x94b), (0x0a599, 0x200_0040_0020),
            (0x0a5c9, op + 0x1e000), (0x140a8, op + 0x3d800)] { eqs!(reg_val(&d, r) => Some(v)); }
        cmd::encode_sksm_compute_m5(&mut d, &cmd::SksmComputeArgs { num_clusters: 4, ..margs });
        for (r, v) in [
            (0x10229, op + 0x78800), (0x140a8, op + 0x7a800), (0x10099, op + 0x3c405),
            (0x10091, op + 0x78400), (0x0a5c1, op + 5), (0x0a5c9, op + 0x3c000),
        ] { eqs!(reg_val(&d, r) => Some(v)); }
        cmd::encode_sksm_compute_m5(&mut d, &margs);
        cmd::encode_sksm_compute_m5(
            &mut held, &cmd::SksmComputeArgs { parent_pipelined: false, ..margs },
        );
        eqs!(reg_val(&d, 0x0a731) => Some(1), reg_val(&held, 0x0a731) => Some(0));
        let mut ke = [0u8; 0x200];
        let kick = |ke: &mut [u8], ts, prev, pipe, deps: &[(u32, u64, u64)],
                    v: (u64, u64, u64), g17d, sig| {
            cmd::encode_sksm_kick_entry(
                ke, 32, 2, ts, prev, pipe, deps, v.0, v.1, v.2, 32, 6, true, g17d, sig, false,
            );
        };
        for (pipe, cls) in [(false, 1u64), (true, 2)] {
            kick(&mut ke, 9, 8, pipe, &[], (0, 0, 0), false, false);
            check_words!(rd64, &ke; 0x180 => cls);
        }
        let vas = (0xffff_fc20_0010_0000, 0x70_0404_0000, 0xffff_fc20_0020_0000);
        kick(&mut ke, 1, 0, true, &[], vas, false, true);
        checks!(rd64(&ke, 0) & (1u64 << 63) != 0);
        eqs!(rd64(&ke, 0x150) >> 43 => 39, rd64(&ke, 0x140) => 0);
        let ultra = cmd::SksmComputeArgs {
            kick_count: 5, num_clusters: 8, matrix_ops: false, g17d: true, ..margs
        };
        cmd::encode_sksm_compute_m5(&mut d, &ultra);
        let pre = ultra.preempt_gva;
        for (r, v) in [
            (0x1a4d0, pre + 0x1480), (0x1a4e8, pre + 0x1498), (0x1a458, 0x10c0_88fc),
            (0x1a540, 0x0000_0001_0000_0001), (0x0a731, 0),
        ] { eqs!(reg_val(&d, r) => Some(v)); }
        check_words!(rd64, &d; 0x004 => 0);
        check_words!(rd32, &d; 0xf70 => 5, 0xf20 => 1);
        kick(&mut ke, 6, 0, true, &[(40, 3, 2)], vas, true, false);
        check_words!(rd64, &ke; 0x138 => 1 << 6, 0x140 => 1 << 62, 0x180 => 2 | (1 << 2));
    }

    #[test]
    fn test_m5_render_kick_and_few_primitives() {
        let mut ke = [0u8; 0x200];
        let rkick = |ke: &mut [u8], fs, qid, ts, prev, deps: &[(u32, u64, u64)],
                     progs: [Option<(u64, u8)>; 4], g17d, parent_prev| {
            let (fw, low, ws) = if fs {
                (0xffff_fc20_0010_4000, 0x71_0008_4000, 0xffff_fc20_0020_0080)
            } else { (0xffff_fc20_0010_0000, 0x71_0008_0000, 0xffff_fc20_0020_0000) };
            cmd::encode_sksm_render_kick_entry(
                ke, true, fs, qid, 2, ts, prev, deps, fw, low, ws, 0,
                progs, g17d, parent_prev, false,
            );
        };
        let ta_p = [Some((0x60, 89)), None, None, None];
        let fs_p = [Some((0xa0, 86)), Some((0x7c0, 17)), Some((0xee0, 24)), Some((0x1600, 12))];
        rkick(&mut ke, false, 0, 1, 0, &[], ta_p, false, None);
        check_words!(rd64, &ke; 0x180 => 1, 0x140 => 0);
        rkick(&mut ke, false, 0, 2, 1, &[(1, 1, 2), (2, 7, 2)], ta_p, false, None);
        check_words!(rd64, &ke; 0x180 => 0x1a);
        rkick(&mut ke, true, 1, 1, 0, &[(0, 1, 1)], fs_p, false, Some(4));
        eqs!(rd64(&ke, 0x180) => 0xd, rd64(&ke, 0x020) & 0xffff_ffff => 0b11);
        rkick(&mut ke, true, 1, 6, 5, &[(0, 6, 1)], [None; 4], true, Some(4));
        eqs!(rd64(&ke, 0x180) => 1 | (3 << 2) | (1 << 4), rd64(&ke, 0x020) & 0xffff_ffff => 0b111,
            rd64(&ke, 0x038) => 4 | (1 << 40), rd64(&ke, 0x140) => 0);
        rkick(&mut ke, false, 0, 6, 5, &[], [None; 4], true, None);
        check_words!(rd64, &ke; 0x140 => 1 << 62);

        let (mut ta, mut fs) = (kbuf!(0x1000), kbuf!(0x3000));
        let ta_regs = |ta: &[u8]| descriptor_regs(ta, 0x60, rd32(ta, 0x768) as usize);
        for few in [false, true] {
            let pkt = uapi::drm_aurora_pkt_render {
                width_px: 256, height_px: 256, layers: 1, samples: 1, sample_size_bytes: 8,
                utile_width_px: 32, utile_height_px: 32, vdm_ctrl_stream_base: 0x10_1000_0000,
                render_flags: if few {
                    uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES
                } else { 0 },
                ..Default::default()
            };
            let rargs = cmd::SksmRenderArgs {
                heapmeta_va: 0x10_0210_1000, ta_kick_ts: 1, fs_kick_ts: 1, pass_seq: 1,
                num_clusters: 2, gtp_va: [
                    0x10_0218_0000, 0x10_0238_0000, 0x10_02b8_0000, 0,
                    0x10_02b8_4000, 0x10_02b8_8000, 0x10_02b8_c000, 0x10_02b9_0000,
                ],
                ..render_args(&pkt)
            };
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &rargs);
            for (class, hint) in [
                (resources::MESH_CLASS_NONE, 0x00c0_c000u64),
                (resources::MESH_CLASS_MESH, 0x010a_c000),
                (resources::MESH_CLASS_TASK, 0x012b_4000),
            ] {
                cmd::encode_sksm_render_m5(
                    &mut ta, &mut fs, &cmd::SksmRenderArgs { mesh_class: class, ..rargs },
                );
                check_words!(rd64, &ta; 0x937 => hint);
            }
            cmd::encode_sksm_render_m5(
                &mut ta, &mut fs,
                &cmd::SksmRenderArgs { render_channel: 1, cluster_affinity: 1, ..rargs },
            );
            check_words!(rd64, &ta; 0x8be => 1, 0x18 => 2 | (1 << 32));
            check_words!(rd64, &fs; 0x2158 => 1);
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &rargs);
            let plain = ta_regs(&ta);
            checks!(!plain.iter().any(|&(r, _)| r == 0x1ca48));
            let storage = 0x10_8200_0000u64 | (0x200 << 48);
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &cmd::SksmRenderArgs {
                mesh_class: resources::MESH_CLASS_TASK, mesh_storage: storage, ..rargs
            });
            let bound = ta_regs(&ta);
            let at = ok!(bound.iter().position(|&(r, _)| r == 0x10799));
            eqs!(bound.len() => plain.len() + 1, *ok!(bound.get(at + 1)) => (0x1ca48, storage));
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &rargs);
            let (mut seg_ctrl, mut gtp1) = (u64::MAX, u64::MAX);
            for &(reg, val) in &ta_regs(&ta) {
                if reg == 0x1c890 { seg_ctrl = val; }
                if reg == 0x1c041 { gtp1 = val; }
            }
            if few { eqs!(seg_ctrl => 1, gtp1 => 0); }
            else { eqs!(seg_ctrl => 0x0020_0440); checks!(gtp1 != 0); }
            let fs_regs = descriptor_regs(&fs, 0xa0, rd32(&fs, 0x7a8) as usize);
            let first_16068 = fs_regs.iter().find(|&&(r, v)| r == 0x16068 && v != 0)
                .map_or(0, |&(_, v)| v);
            checks!(fs_regs.iter().any(|&(r, _)| r == 0x160a8));
            eqs!(fs_regs.len() => 92, first_16068 & 0xffff_ffff => 0x0003_6011,
                (rd64(&fs, 0x1fa8) >> 32) & 0x300 => 0x300);
        }
    }

    #[test]
    fn test_m5_publication_and_compute_stamps() {
        use fence::m5_compute_stamp as done;
        for raw in [0x100, 0x201, 0x2ff, 0x301, 0x8000_0200] {
            checks!(!target::stamp_passed(raw, 0x200, true));
            eqs!(done(raw, 1) => 1);
        }
        checks!(target::stamp_passed(0x201, 0x200, false),
            target::stamp_passed(0, 0xffff_ff00, true),
            queue::target_stamp_drained(0x8000_0000, None, true),
            queue::target_stamp_drained(0x201, None, true),
            !queue::target_stamp_drained(0x8000_0000, Some(0), true),
            !queue::target_stamp_drained(0x201, Some(0), true),
            queue::target_stamp_drained(0, Some(0), true));
        eqs!(done(0x200, 1) => 2, done(0x300, 1) => 3, done(1, 0xff_ffff) => 0xff_ffff,
            done(0, 0xff_ffff) => 0, done(0x100, 0x100_0000) => 1);
    }

    #[test]
    fn test_m5_render_stamp() {
        for (a, b, prev, want) in [
            (0x200, 0x201, 1, 1), (0x2ff, 0x200, 1, 1), (0x100, 0x200, 1, 1),
            (0x200, 0x300, 1, 2), (0x300, 0x200, 1, 2), (0, 0xffff_ff00, 0xff_fffe, 0xff_ffff),
            (0, 0x100, 0xff_ffff, 0), (0x100, 0x100, 0x100_0000, 1), (0x8000_0200, 0x200, 1, 1),
        ] { eqs!(fence::m5_render_stamp(a, b, prev) => want); }
    }

    #[test]
    fn test_m5_render_template() {
        use template::{Path, FRAGMENT_BYTES, TA_BYTES};
        let st = |usc_offset, rsrc_spec| uapi::drm_aurora_usc_stage {
            usc_offset, rsrc_spec, ..Default::default()
        };
        let pkt = |vdm: u64, clear: u32, usc: u32| uapi::drm_aurora_pkt_render {
            width_px: 1920, height_px: 1080, layers: 1, samples: 1, sample_size_bytes: 8,
            utile_width_px: 32, utile_height_px: 32, vdm_ctrl_stream_base: vdm,
            isp_scissor_base: vdm + 0x100, isp_dbias_base: vdm + 0x200,
            isp_oclqry_base: vdm + 0x300, depth_base: 0x10_0400_0000,
            stencil_base: 0x10_0500_0000, zls_ctrl: 0x8_c000, depth_clear_value: clear,
            isp_bgobjvals: clear >> 24, bg: st(usc, 0x41), eot: st(usc + 0x40, 0x42),
            partial_bg: st(usc + 0x80, 0x43), partial_eot: st(usc + 0xc0, 0x44),
            ..Default::default()
        };
        fn args(p: &uapi::drm_aurora_pkt_render, n: u64, slot: u64) -> cmd::SksmRenderArgs<'_> {
            cmd::SksmRenderArgs {
                kick_record_va: 0xffff_fc20_0031_0000 + n * 0x100,
                scene_va: 0xffff_fc20_0032_0480 + n * 0x40,
                pm_scratch: 0x0204_0040 + n, pm_metric: 0x0202_0041 + n,
                tilemap_va: 0x10_0210_0000 + n * 0x4000,
                layermeta_va: 0x10_0210_1000 + n * 0x4000,
                heapmeta_va: 0x10_0210_2000 + n * 0x4000,
                deflake_va: 0x10_0208_0000 + n * 0x1_0000,
                ta_status_va: 0x10_0208_4000 + n * 0x40, fs_status_va: 0x10_0208_8000 + n * 0x40,
                fs_status_fw_va: 0xffff_fc20_0033_8000 + n * 0x40,
                aux_fb_va: 0x10_0208_c000 + n * 0x100,
                ta_usage_fw_va: 0xffff_fc20_0033_4000 + n * 0x20,
                fs_usage_fw_va: 0xffff_fc20_0033_8000 + n * 0x20,
                timestamp_va: 0xffff_fc20_0034_0000 + n * 0x20,
                ta_desc_low_va: 0x71_0008_0000 + slot * 0x8000,
                fs_desc_low_va: 0x71_0008_4000 + slot * 0x8000,
                ordinal: n, ta_kick_ts: 0x100 + n, fs_kick_ts: 0x100 + n, pass_seq: n as u8,
                stamp_val: 0x100 + n as u32, num_clusters: 2, fragment_busy: n % 2 == 1,
                fs_aux_control: if n % 2 == 1 { 0 } else { 3 },
                work_state_word: 0x40 + n as u32, ta_ids: 0x5_0000_0007 + (n << 32),
                fs_ids: 0x5_0000_0006 + (n << 32), ..render_args(p)
            }
        }
        let slot_mem = |fill: u8| -> KVec<u8> { kbuf!(TA_BYTES + FRAGMENT_BYTES, fill) };
        let encode = |st: &mut KVec<u8>, slot, a: &cmd::SksmRenderArgs<'_>,
                      tpl: &mut template::TemplateSlot| -> Option<Path> {
            let (t, f) = st.as_mut_slice().split_at_mut(TA_BYTES);
            Some(template::encode(ok!(t.try_into()), ok!(f.try_into()), slot, a, tpl).1)
        };
        let full = |a: &cmd::SksmRenderArgs<'_>| -> KVec<u8> {
            let mut st = slot_mem(0);
            let (t, f) = st.as_mut_slice().split_at_mut(TA_BYTES);
            cmd::encode_sksm_render_m5(t, f, a);
            st
        };
        let (p0, p1, p2) = (
            pkt(0x10_1000_0000, 0x3f80_0000, 0x400), pkt(0x10_1100_0000, 0x1200_0000, 0x800),
            pkt(0x10_1200_0000, 0x3f00_0000, 0xc00),
        );
        let mut tpl = ok!(template::TemplateSlot::new());
        let (mut s1, a2) = (slot_mem(0), args(&p2, 2, 1));
        eqs!(encode(&mut slot_mem(0), 0, &args(&p0, 0, 0), &mut tpl) => Some(Path::Full),
            encode(&mut s1, 1, &args(&p1, 1, 1), &mut tpl) => Some(Path::Verified));
        checks!(s1 == full(&args(&p1, 1, 1)));
        eqs!(encode(&mut s1, 1, &a2, &mut tpl) => Some(Path::Patched));
        let want = full(&a2);
        let (mut z, mut f, mut stock) = (slot_mem(0), slot_mem(0xff), slot_mem(0));
        checks!(s1 == want);
        eqs!(encode(&mut z, 1, &a2, &mut tpl) => Some(Path::Patched),
            encode(&mut f, 1, &a2, &mut tpl) => Some(Path::Patched));
        let mut mark = |at, len| { for b in stock.iter_mut().skip(at).take(len) { *b = 1; } };
        for (at, len) in [
            (0x04, 8), (0x10, 8), (0x28, 8), (0x760, 8), (0x7a0, 4), (0x7a4, 4), (0x7a8, 8),
            (0x7b0, 2), (0x7d6, 8), (0x86e, 4), (0x8b6, 4), (0x8be, 4), (0x8c2, 4), (0x8c6, 8),
            (0x8ce, 8), (0x8fe, 8), (0x906, 8), (0x937, 8), (0x93f, 8),
        ] { mark(at, len); }
        for (at, len) in [
            (0x04, 8), (0x20, 8), (0x30, 8), (0x40, 8), (0x90, 1), (0x7a0, 8), (0xec0, 8),
            (0x15e0, 8), (0x1d00, 8), (0x1d20, 8), (0x1d30, 8), (0x1d40, 8),
            (0x1d58 + 18 * 16 + 8, 8), (0x1d58 + 21 * 16 + 8, 8), (0x1f7c, 8), (0x1f9c, 8),
            (0x1fa8, 8), (0x2108, 4), (0x2150, 4), (0x2158, 8), (0x2160, 8), (0x2168, 8),
            (0x2198, 8), (0x21a0, 8), (0x21d9, 8),
        ] { mark(TA_BYTES + at, len); }
        let programs: [(usize, &[u32]); 5] = [
            (0x60, &[
                0x1c039, 0x1c9c8, 0x1c031, 0x1c9c0, 0x10111, 0x1c9b0, 0x1c880, 0x1c880,
                0x10119, 0x1c9b8, 0x1c950, 0x1c079, 0x1c9d8, 0x1ca30, 0x16c39, 0x1c910,
                0x1ca10, 0x014a1, 0x0a349, 0x10209, 0x1c9f0, 0x14320, 0x14318,
            ]),
            (TA_BYTES + 0xa0, &[
                0x15381, 0x153b9, 0x15371, 0x16098, 0x15301, 0x15309, 0x15311, 0x16429,
                0x16060, 0x16461, 0x16090, 0x160e0, 0x01499, 0x0a341, 0x1ca28, 0x0a741,
                0x10211, 0x10420, 0x14080,
            ]),
            (TA_BYTES + 0x7c0, &[0x15381, 0x153b9]),
            (TA_BYTES + 0xee0, &[0x15381, 0x153b9, 0x15371, 0x15309]),
            (TA_BYTES + 0x1600, &[0x15371, 0x15309, 0x153b9]),
        ];
        for (base, regs) in programs {
            let mut taken = [false; 32];
            for i in 0..rd32(&want, base + 0x708) as usize {
                let reg = rd32(&want, base + i * 12);
                if let Some((_, t)) =
                    regs.iter().zip(taken.iter_mut()).find(|(r, t)| **r == reg && !**t)
                { *t = true; mark(base + i * 12 + 4, 8); }
            }
            checks!(taken.iter().take(regs.len()).all(|&t| t));
        }
        checks!(z.iter().zip(f.iter()).map(|(a, b)| u8::from(a == b)).eq(stock.iter().copied()));
        for (forget, slot, a) in [(false, 2, args(&p0, 3, 2)), (true, 1, args(&p1, 4, 1))] {
            if forget { tpl.forget_slots(); }
            let mut s = slot_mem(0xee);
            eqs!(encode(&mut s, slot, &a, &mut tpl) => Some(Path::Patched));
            checks!(s == full(&a));
        }
        let wide = uapi::drm_aurora_pkt_render { width_px: 2560, ..p1 };
        eqs!(encode(&mut s1, 1, &args(&wide, 5, 1), &mut tpl) => Some(Path::Full));
    }

    #[test]
    fn test_stamp_slot_fault_publish_and_detach() {
        const FAULT: u32 = uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT;
        const LOST: u32 = uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST;
        let mk = |qid, st: &mut uapi::drm_aurora_vm_status_page| kernel::sync::Arc::pin_init(
            fence::StampSlot::new(qid, core::ptr::from_mut(st)), GFP_KERNEL,
        );
        let (mut vm_st, mut lost, mut timed): (uapi::drm_aurora_vm_status_page, _, _) =
            Default::default();
        let (slot, lost_slot, timed_slot) =
            (ok!(mk(7, &mut vm_st)), ok!(mk(8, &mut lost)), ok!(mk(9, &mut timed)));
        eqs!(vm_st.error => 0);
        slot.note_fault_hardirq(FAULT);
        eqs!(vm_st.status => FAULT, vm_st.error => EIO.to_errno());
        slot.note_fault_hardirq(LOST);
        eqs!(vm_st.status => LOST, vm_st.error => EIO.to_errno());
        lost_slot.note_fault_hardirq(LOST);
        eqs!(lost.error => ENODEV.to_errno());
        timed_slot.note_fault_errno_hardirq(FAULT, ETIMEDOUT.to_errno());
        eqs!(timed.error => ETIMEDOUT.to_errno());
        timed_slot.note_fault_hardirq(LOST);
        eqs!(timed.status => LOST, timed.error => ETIMEDOUT.to_errno());
        timed_slot.detach_pages();
        slot.detach_pages();
        slot.note_fault_hardirq(FAULT);
        eqs!(vm_st.status => LOST);
    }

    #[test]
    fn test_ring_hostile_packets_rejected() {
        checks!(decode_kunit(&[0u8; 4]).is_err());
        let mut raw = [0u8; 8];
        for (ty, want_ok) in [
            (0xdead, false), (uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16, false),
            (uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_NOP as u16, true),
        ] {
            put_pod(&mut raw, 0, &pkt_hdr(ty, 8));
            eqs!(decode_kunit(&raw).is_ok() => want_ok);
        }
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rsz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let mut rbuf = [0u8; 512];
        let rhdr = pkt_hdr(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16, hsz + rsz);
        for (width_px, samples) in [(65536, 1), (64, 3)] {
            let o = put_pod(&mut rbuf, 0, &rhdr);
            let n = put_pod(&mut rbuf, o, &uapi::drm_aurora_pkt_render {
                width_px, height_px: 64, layers: 1, samples, ..Default::default()
            });
            checks!(decode_kunit(ok!(rbuf.get(..n))).is_err());
        }
    }

    #[test]
    fn test_tier3_scratch_helpers() {
        use uapi::drm_aurora_scratch_helper as Helper;
        use uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_VERTEX_SCRATCH as SCRATCH;
        let limits = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8103)));
        let classic = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8132)));
        let decode = |lim: &ring::RenderLimits, render: bool, flags, list: &[Helper], copies| {
            let mut buf = [0u8; 512];
            let start = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
            let (ty, mut off) = if render {
                (uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER,
                    put_pod(&mut buf, start, &uapi::drm_aurora_pkt_render {
                        width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 8,
                        utile_width_px: 32, utile_height_px: 32, render_flags: flags,
                        vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
                        ..Default::default()
                    }))
            } else {
                (uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE,
                    put_pod(&mut buf, start, &uapi::drm_aurora_pkt_compute {
                        cdm_ctrl_stream_base: 0x10_0000_4000, cdm_ctrl_stream_end: 0x10_0000_8000,
                        ..Default::default()
                    }))
            };
            for _ in 0..copies {
                let size = core::mem::size_of::<uapi::drm_aurora_sub_hdr>()
                    + core::mem::size_of_val(list);
                off = put_pod(&mut buf, off, &uapi::drm_aurora_sub_hdr {
                    type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_SCRATCH_HELPERS as u16,
                    count: list.len() as u16, size_bytes: size as u32,
                });
                for h in list { off = put_pod(&mut buf, off, h); }
            }
            put_pod(&mut buf, 0, &pkt_hdr(ty as u16, off));
            ring::decode_packet(buf.get(..off).ok_or(EFAULT)?, lim, None)
        };
        let h = Helper { binary: 0x4001, config: 1 << 16, data: 0x10_0000_4000 };
        let none = Helper::default();
        let fs = ok!(decode(&limits, true, 0, &[none, h], 1));
        let vs = ok!(decode(&limits, true, SCRATCH, &[h, none], 1));
        let cs = ok!(decode(&limits, false, 0, &[h], 1));
        eqs!(fs.helpers[0].binary => 0, fs.helpers[1].data => h.data,
            vs.helpers[0].config => h.config, cs.helpers[0].binary => h.binary,
            decode(&classic, true, 0, &[none, h], 1).err() => Some(EOPNOTSUPP),
            decode(&limits, true, 0, &[h, none], 1).err() => Some(EINVAL),
            decode(&limits, true, SCRATCH, &[], 0).err() => Some(EINVAL),
            decode(&limits, true, 0, &[h], 1).err() => Some(EINVAL),
            decode(&limits, false, 0, &[h], 2).err() => Some(EINVAL));
        for bad in [none, Helper { binary: 2, ..h }, Helper { config: 1, ..h },
                    Helper { data: 1, ..h }, Helper { data: 1 << 39, ..h }] {
            eqs!(decode(&limits, false, 0, &[bad], 1).err() => Some(EINVAL));
        }
    }

    #[test]
    fn test_render_attachments_decode() {
        let (hsz, rsz, ssz) = (
            core::mem::size_of::<uapi::drm_aurora_pkt_hdr>(),
            core::mem::size_of::<uapi::drm_aurora_pkt_render>(),
            core::mem::size_of::<uapi::drm_aurora_sub_hdr>(),
        );
        let att = |pointer, size| uapi::drm_aurora_attachment { pointer, size, pad: 0, flags: 0 };
        let decode = |list: &[uapi::drm_aurora_attachment], count, lim: &ring::RenderLimits| {
            let (mut buf, sub_b) = ([0u8; 1024], ssz + core::mem::size_of_val(list));
            let off = put_pod(&mut buf, 0, &pkt_hdr(
                uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16, hsz + rsz + sub_b,
            ));
            let off = put_pod(&mut buf, off, &uapi::drm_aurora_pkt_render {
                width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 8,
                utile_width_px: 32, utile_height_px: 32, vdm_ctrl_stream_base: 0x10_1000_0000,
                isp_scissor_base: 0x10_1000_1000, ..Default::default()
            });
            let mut off = put_pod(&mut buf, off, &uapi::drm_aurora_sub_hdr {
                type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_ATTACHMENTS as u16,
                count, size_bytes: sub_b as u32,
            });
            for a in list { off = put_pod(&mut buf, off, a); }
            ring::decode_packet(buf.get(..off).ok_or(EFAULT)?, lim, None)
        };
        let (two, list) = (
            ring::RenderLimits::KUNIT,
            [att(0x40_0000_0000, 0x10_0000), att(0x40_0100_0000, 0x1000)],
        );
        let one = ring::RenderLimits { attachments: false, ..two };
        let (cmd, full) = (ok!(decode(&list, 2, &two)), [att(0x1000, 0x1000); 17]);
        checks!(decode(&full[..16], 16, &two).is_ok());
        eqs!(ok!(cmd.attachments.ranges.get(..cmd.attachments.count))
                => &[(0x40_0000_0000, 0x40_0010_0000), (0x40_0100_0000, 0x40_0100_1000)],
            decode(&list, 2, &one).err() => Some(EOPNOTSUPP),
            decode(&list, 1, &two).err() => Some(EINVAL),
            decode(&[], 0, &two).err() => Some(EINVAL),
            decode(&full, 17, &two).err() => Some(EINVAL));
        for a in [
            att(0x1000, 0), att(u64::MAX, 2),
            uapi::drm_aurora_attachment { pad: 1, ..att(0x1000, 0x1000) },
            uapi::drm_aurora_attachment { flags: 1, ..att(0x1000, 0x1000) },
        ] { eqs!(decode(&[a], 1, &two).err() => Some(EINVAL)); }
    }

    fn pkt_hdr_put(buf: &mut [u8], ty: u32, psz: usize) -> (usize, usize) {
        let sz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>() + psz;
        let hdr = uapi::drm_aurora_pkt_hdr { type_: ty as u16, flags: 0, size_bytes: sz as u32 };
        (put_pod(buf, 0, &hdr), sz)
    }
    fn pkt_decode_render(
        r: &uapi::drm_aurora_pkt_render, lim: &ring::RenderLimits,
    ) -> kernel::error::Result {
        let mut b = [0u8; 512];
        let (o, sz) = pkt_hdr_put(&mut b, uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER,
            core::mem::size_of_val(r));
        put_pod(&mut b, o, r);
        ring::decode_packet(b.get(..sz).ok_or(EFAULT)?, lim, None).map(|_| ())
    }
    fn pkt_decode_compute(
        c: &uapi::drm_aurora_pkt_compute, lim: &ring::RenderLimits,
    ) -> kernel::error::Result {
        let mut b = [0u8; 128];
        let (o, sz) = pkt_hdr_put(&mut b, uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE,
            core::mem::size_of_val(c));
        put_pod(&mut b, o, c);
        ring::decode_packet(b.get(..sz).ok_or(EFAULT)?, lim, None).map(|_| ())
    }
    fn pb_graph_enc(dst: &mut [u8], lay: cmd::PbLayout, scratch: u64, blocks: &[u64]) {
        cmd::encode_sksm_pb_graph(dst, lay, 0xffff_fe00_0010_0000, 0x10_0200_0000, scratch,
            0xffff_fe00_0020_0000, blocks, 0x10_0204_0000, 0x10_0206_0000, 3);
    }
    fn wire_buf_fill(n: usize, v: u8) -> KVVec<u8> {
        let mut b = wire_buf(n); b.fill(v); b
    }
    fn wire_buf_u32(n: usize, fill: u32) -> KVVec<u32> {
        let mut v: KVVec<u32> = ok!(KVVec::with_capacity(n, GFP_KERNEL));
        ok!(v.resize(n, fill, GFP_KERNEL)); v
    }

    #[test]
    fn test_render_limits_match_stock() {
        use uapi::drm_aurora_pkt_render as Pkt;
        let dr = pkt_decode_render;
        let good = Pkt {
            width_px: 64, height_px: 64, layers: 1, samples: 4, sample_size_bytes: 8,
            utile_width_px: 32, utile_height_px: 16, vdm_ctrl_stream_base: 0x10_1000_0000,
            isp_scissor_base: 0x10_1000_1000, zls_ctrl: 0x0400_0022, ppp_ctrl: 0x203,
            ..Default::default()
        };
        let m5 = ring::RenderLimits::KUNIT;
        let g17p = ring::RenderLimits { samples8: false, ..m5 };
        let classic = ring::RenderLimits { samples8: false, classic: true, ..m5 };
        let single = ring::RenderLimits { render_prior: false, ..m5 };
        let lims = [&m5, &g17p, &classic];
        for (w, h) in [(16, 16), (32, 16), (32, 32)] {
            let r = Pkt { utile_width_px: w, utile_height_px: h, ..good };
            for lim in lims { checks!(dr(&r, lim).is_ok()); }
        }
        let older = Pkt { ta_prior_render: 2, frag_prior_render: 3, ..good };
        let prior = Pkt { ta_prior_render: 1, ta_prior_compute: 2,
            frag_prior_render: 1, frag_prior_compute: 3, ..good };
        checks!(dr(&older, &m5).is_ok(), dr(&prior, &m5).is_ok());
        eqs!(dr(&older, &single).err() => Some(EINVAL));
        for id in [0x8122, 0x6030, 0x8132, 0x6040, 0x8140] {
            let one = ring::RenderLimits::for_queue(ok!(chip::lookup_by_id(id)), 1);
            checks!(dr(&older, &one).is_ok());
        }
        /* The M5 command set takes exact counts only on two render pairs. */
        let a18 = chip::select_sksm_for_fw(ok!(chip::lookup_by_id(0x8140)), [27, 2, 0]);
        let m5_pro = ok!(chip::select_t6050(0x0b03_1100, 0x0011_020a));
        for spec in [ok!(chip::lookup_by_id(0x8142)), m5_pro, a18] {
            eqs!(spec.render_pairs() => 1);
            let one = ring::RenderLimits::for_queue(spec, 1);
            checks!(spec.m5.is_some(), dr(&prior, &one).is_ok());
            eqs!(dr(&older, &one).err() => Some(EINVAL));
        }
        for bad in [
            Pkt { ta_prior_render: 1 << 32, ..good }, Pkt { ta_prior_compute: 1 << 32, ..good },
            Pkt { frag_prior_render: u64::MAX, ..good },
            Pkt { frag_prior_compute: 1 << 32, ..good },
        ] { eqs!(dr(&bad, &m5).err() => Some(EINVAL)); }
        let bad: [fn(&mut Pkt); 10] = [
            |r| { r.utile_width_px = 16; r.utile_height_px = 32; }, |r| r.utile_width_px = 8,
            |r| r.samples = 0, |r| r.samples = 3, |r| r.layers = 0, |r| r.sample_size_bytes = 64,
            |r| r.vdm_ctrl_stream_base = 0, |r| r.vdm_ctrl_stream_base |= 2,
            |r| r.isp_scissor_base = 0, |r| r.isp_scissor_base |= 1,
        ];
        for edit in bad {
            let mut r = good; edit(&mut r);
            for lim in lims { eqs!(dr(&r, lim).err() => Some(EINVAL)); }
        }
        let r8 = Pkt { samples: 8, sample_size_bytes: 4, ..good };
        let r4 = Pkt { isp_scissor_base: good.isp_scissor_base + 4, ..good };
        checks!(dr(&r8, &m5).is_ok(), dr(&r4, &classic).is_ok());
        eqs!(dr(&r8, &g17p).err() => Some(EINVAL), dr(&r4, &m5).err() => Some(EINVAL));
        let cbad: [fn(&mut Pkt); 5] = [
            |r| r.zls_ctrl = 0x2, |r| r.zls_ctrl |= 1,
            |r| r.zls_ctrl = (r.zls_ctrl & !(3 << 25)) | (1 << 25),
            |r| r.ppp_ctrl = 0x4, |r| r.isp_zls_pixels = 0x8000_0000,
        ];
        for edit in cbad {
            let mut r = good; edit(&mut r);
            eqs!(dr(&r, &classic).err() => Some(EINVAL)); checks!(dr(&r, &m5).is_ok());
        }
        /* Stock's tile buffers: 128 KiB on M6 (G18G), 64 KiB on M5,
         * 32 KiB on G13/G14, G15G and G15C, 48 KiB on G15S, G16G, G16S, G16C and G17P. */
        for c in crate::chip::CHIPS.iter() {
            let want = if c.is_hal400() {
                131072
            } else if c.m5.is_some() && !c.is_g17p_silicon() {
                65536
            } else if c.is_tier3()
                || (c.is_classic() && !c.classic_layout().supports_render_scs)
                || c.chip_id == 0x8122
            {
                32768
            } else {
                49152
            };
            assert_eq!(c.max_tile_buffer_bytes, want);
        }
        /* G18G (HAL400) admits up to 128 KiB single-sample utiles and 96 KiB 2x/4x MSAA utiles. */
        let g18 = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8152)));
        let g18_1x_128 = Pkt {
            samples: 1, utile_width_px: 32, utile_height_px: 32, sample_size_bytes: 128, ..good
        };
        let g18_1x_136 = Pkt { sample_size_bytes: 136, ..g18_1x_128 };
        let g18_4x_48 = Pkt {
            samples: 4, utile_width_px: 32, utile_height_px: 16, sample_size_bytes: 48, ..good
        };
        let g18_4x_64 = Pkt { sample_size_bytes: 64, ..g18_4x_48 };
        let g18_2x_48 = Pkt {
            samples: 2, utile_width_px: 32, utile_height_px: 32, sample_size_bytes: 48, ..good
        };
        let g18_2x_64 = Pkt { sample_size_bytes: 64, ..g18_2x_48 };
        checks!(
            dr(&g18_1x_128, &g18).is_ok(),
            dr(&g18_4x_48, &g18).is_ok(),
            dr(&g18_2x_48, &g18).is_ok(),
        );
        eqs!(
            dr(&g18_1x_136, &g18).err() => Some(EINVAL),
            dr(&g18_4x_64, &g18).err() => Some(EINVAL),
            dr(&g18_2x_64, &g18).err() => Some(EINVAL),
        );
    }

    #[test]
    fn test_compute_stream_bounds_match_stock() {
        use uapi::drm_aurora_pkt_compute as Pkt;
        let base = 0x10_0000_4000u64;
        let dc = |b, e, lim| pkt_decode_compute(&Pkt {
            cdm_ctrl_stream_base: b, cdm_ctrl_stream_end: e, ..Default::default() }, lim);
        let df = |r, c, f, lim| pkt_decode_compute(&Pkt {
            prior_render: r, prior_compute: c, compute_flags: f,
            cdm_ctrl_stream_base: base, cdm_ctrl_stream_end: base + 4, ..Default::default() }, lim);
        let sksm = ring::RenderLimits::KUNIT;
        let classic = ring::RenderLimits {
            classic: true, compute_flags: sksm.compute_flags & !ring::COST_MASK, ..sksm };
        let tier3 = ring::RenderLimits {
            scratch_va: Some((0x10_0000_0000, 0x70_0000_0000)), ..classic };
        for lim in [&sksm, &classic] {
            checks!(dc(base, base + 4, lim).is_ok());
            for (b, e) in [(0, 0x100), (base | 2, base + 0x100), (base, base + 0x102),
                (base, base), (base + 0x100, base)] { eqs!(dc(b, e, lim).err() => Some(EINVAL)); }
        }
        checks!(dc(base, base, &tier3).is_ok(), dc(base, base + 4, &tier3).is_ok());
        for (b, e) in [(0, 0), (0, 0x100), (base | 2, base | 2), (base, base + 2),
            (base + 4, base)] { eqs!(dc(b, e, &tier3).err() => Some(EINVAL)); }
        let huge = base + (1 << 31) + 4;
        checks!(dc(base, huge, &sksm).is_ok(), dc(base, huge - 4, &classic).is_ok(),
            dc(base, huge - 4, &tier3).is_ok());
        eqs!(dc(base, huge, &classic).err() => Some(EINVAL),
            dc(base, huge, &tier3).err() => Some(EINVAL));
        for f in [ring::COST_AUTO, ring::COST_LIGHT, ring::COST_HEAVY] {
            checks!(df(0, u64::from(u32::MAX), f, &sksm).is_ok());
            eqs!(df(0, 1 << 32, f, &sksm).err() => Some(EINVAL),
                df(0, 1, f, &classic).err() => Some(EINVAL));
        }
        checks!(df(1, 1, 0, &sksm).is_ok(), df(2, 0, 0, &sksm).is_ok(),
            df(u64::from(u32::MAX), 0, 0, &sksm).is_ok());
        for (r, c, f) in [(0, 1, ring::COST_LIGHT | ring::COST_HEAVY),
            (1 << 32, 0, 0), (0, 2, 0), (0, 1 << 40, 0)] {
            eqs!(df(r, c, f, &sksm).err() => Some(EINVAL));
        }
    }

    #[test]
    fn test_compute_waits_for_the_named_render_only() {
        use crate::queue::{fs_kick_through as fkt, RenderLog, RenderMark, Through, RENDER_LOG};
        let rt = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER;
        let ct = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE;
        let (mut renders, mut computes, mut targets) = (0, 0, [None; 10]);
        for (&(t, prior), dst) in [(rt, 0), (rt, 0), (rt, 0), (ct, 2), (rt, 0),
            (rt, 0), (ct, 4), (ct, 1), (ct, 6), (ct, 0)].iter().zip(targets.iter_mut()) {
            let mut c = ring::DecodedCmd::zeroed();
            c.pkt_type = t as u16; c.compute.prior_render = prior;
            ring::number(&mut c, &mut renders, &mut computes);
            *dst = ring::render_target(&c);
        }
        eqs!(renders => 5,
            targets => [None, None, None, Some(2), None, None, Some(2), Some(5), None, None]);
        let (mut log, mut replay) = (ok!(RenderLog::new()), ok!(RenderLog::new()));
        let mk = |seq, pair, kick| RenderMark { seq, kick, stamp: seq, pair, initbm: false };
        for seq in 1..=5u64 { log.note(mk(seq, 0, 100 + seq)); }
        for (s, k) in [(2, 105), (4, 104)] { replay.note(mk(s, 0, k)); }
        let (last, ov) = (Some((44u32, 105u64)), Some((44, 104)));
        eqs!(log.through(2, 0) => Through::At(mk(2, 0, 102)),
            fkt(last, log.through(2, 0)) => Some((44, 102)),
            fkt(last, log.through(5, 0)) => Some((44, 105)),
            log.render_wait(2, 0, last, ov) => ov, log.render_wait(2, 0, last, last) => last,
            replay.render_wait(2, 0, last, ov) => last,
            log.through(5, 1) => Through::Nothing, fkt(None, log.through(5, 1)) => None,
            fkt(Some((44, 103)), log.through(5, 0)) => Some((44, 103)),
            fkt(None, log.through(5, 0)) => None);
        for (s, p, k) in [(6, 1, 201), (7, 0, 106)] { log.note(mk(s, p, k)); }
        eqs!(log.through(6, 1) => Through::At(mk(6, 1, 201)),
            log.through(6, 0) => Through::At(mk(5, 0, 105)),
            log.through(7, 0) => Through::At(mk(7, 0, 106)));
        log.note(mk(4, 0, 107));
        eqs!(log.through(4, 0) => Through::At(mk(4, 0, 107)),
            log.through(3, 0) => Through::At(mk(3, 0, 103)));
        let mut classic = ok!(RenderLog::new());
        for seq in 1..=3 { classic.note(mk(seq, 0, (1 << 24) - 2 + seq)); }
        for (seq, tgt) in [(1, 0xffff_ff00), (2, 0), (3, 0x100)] {
            let exp = mk(seq, 0, (1 << 24) - 2 + seq);
            eqs!(classic.through(seq, 0) => Through::At(exp), exp.classic_target() => tgt);
        }
        let (mut long, n) = (ok!(RenderLog::new()), RENDER_LOG as u64 + 3);
        for seq in 1..=n { long.note(mk(seq, 0, 1000 + seq)); }
        long.note(mk(2, 0, 9999));
        eqs!(long.through(n, 0) => Through::At(mk(n, 0, 1000 + n)),
            long.through(3, 0) => Through::Newest,
            long.through(4, 0) => Through::At(mk(4, 0, 1004)),
            long.through(n, 1) => Through::Newest);
    }

    #[test]
    fn test_g17p_render_waits_for_compute_replay() {
        use crate::queue::{render_compute_hold, CompThrough, ComputeLog, ComputeMark, KeepReason};
        let mut r = ring::DecodedCmd::zeroed();
        r.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16; r.cseq = 5;
        let mut log = ok!(ComputeLog::new());
        let mk = |seq, kick| ComputeMark { seq, kick, stamp: kick, ch: 0 };
        for (s, k) in [(2, 9), (3, 10), (4, 11)] { log.note(mk(s, k)); }
        let hold = |r: &ring::DecodedCmd, first| render_compute_hold(r, 4, first);
        eqs!(hold(&r, Some(3)) => None);
        r.render.ta_prior_compute = 4; eqs!(hold(&r, Some(3)) => None);
        r.render.frag_prior_compute = 3;
        eqs!(hold(&r, None) => None, hold(&r, Some(3)) => Some(KeepReason::Replay));
        r.render.ta_prior_compute = 1; eqs!(hold(&r, Some(3)) => Some(KeepReason::Barrier));
        log.note(mk(3, 12)); r.render.ta_prior_compute = 3;
        eqs!(hold(&r, Some(4)) => None, log.through(2, 0) => CompThrough::At(mk(2, 9)),
            log.through(3, 0) => CompThrough::At(mk(3, 12)));
        r.render.ta_prior_compute = 2;
        eqs!(hold(&r, Some(4)) => Some(KeepReason::Replay), hold(&r, None) => None);
    }

    #[test]
    fn test_render_exact_compute_prior_and_log() {
        use crate::queue::{
            comp_kick_through as ckt, resolve_render_compute_deps as rdeps, CompThrough,
            ComputeLog, ComputeMark, RenderLog, RenderMark, Through, COMPUTE_LOG, RENDER_LOG,
        };
        let (mut renders, mut computes) = (0u64, 0u64);
        for _ in 0..4 {
            let mut c = ring::DecodedCmd::zeroed();
            c.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
            ring::number(&mut c, &mut renders, &mut computes);
        }
        let mut r = ring::DecodedCmd::zeroed();
        r.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        (r.render.ta_prior_compute, r.render.frag_prior_compute) = (3, 1);
        ring::number(&mut r, &mut renders, &mut computes);
        eqs!(computes => 4, ring::render_compute_targets(&r) => (Some(2), Some(4)));
        (r.render.ta_prior_compute, r.render.frag_prior_compute) = (5, 0);
        eqs!(ring::render_compute_targets(&r) => (None, None));
        let mut log = ok!(ComputeLog::new());
        let mk = |seq, ch, kick| ComputeMark { seq, kick, stamp: seq, ch };
        for (s, c, k) in [(1, 0, 10), (2, 1, 20), (3, 0, 11), (4, 2, 30)] { log.note(mk(s, c, k)); }
        let pk = [Some((50u32, 11u64)), Some((51, 20)), Some((52, 30))];
        eqs!(ckt(pk[0], log.through(2, 0)) => Some((50, 10)),
            ckt(pk[1], log.through(2, 1)) => Some((51, 20)),
            ckt(pk[2], log.through(2, 2)) => None);
        let (mut ta, mut fs) = ([(0u32, 0u64, 0u64); 8], [(0u32, 0u64, 0u64); 4]);
        type Dep = (u32, u64, u64);
        type Case<'a> = (Option<u64>, Option<u64>, bool, &'a [Dep], &'a [Dep]);
        let cases: [Case<'_>; 3] = [
            (Some(2), Some(4), false, &[(50, 10, 1), (51, 20, 1)], &[(50, 11, 1), (52, 30, 1)]),
            (None, Some(2), true, &[(50, 10, 1), (51, 20, 1)], &[]),
            (Some(2), Some(4), true, &[(50, 11, 1), (51, 20, 1), (52, 30, 1)], &[]),
        ];
        for (tt, ft, prom, wta, wfs) in cases {
            let (tn, fn_) = rdeps(&log, &pk, tt, ft, prom, 1, &mut ta, &mut fs);
            eqs!(tn => wta.len(), &ta[..tn] => wta, fn_ => wfs.len(), &fs[..fn_] => wfs);
        }
        let (mut long, n) = (ok!(ComputeLog::new()), COMPUTE_LOG as u64 + 3);
        for seq in 1..=n { long.note(mk(seq, 0, 500 + seq)); }
        eqs!(long.through(3, 0) => CompThrough::Newest,
            long.through(4, 0) => CompThrough::At(mk(4, 0, 504)),
            long.through(n, 1) => CompThrough::Newest);
        // Stale-slot hole guard: skipping seq LOG+1 must ignore 128-stale slot 1.
        let (mut ch, mut rh) = (ok!(ComputeLog::new()), ok!(RenderLog::new()));
        let rmk = |seq, pair, kick| RenderMark { seq, kick, stamp: seq, pair, initbm: false };
        for (s, k) in [(1, 10), (2, 11)] { ch.note(mk(s, 0, k)); rh.note(rmk(s, 0, k)); }
        for seq in 3..=(COMPUTE_LOG as u64) { ch.note(mk(seq, 1, 100 + seq)); }
        for seq in 3..=(RENDER_LOG as u64) { rh.note(rmk(seq, 1, 100 + seq)); }
        ch.note(mk(COMPUTE_LOG as u64 + 2, 1, 900));
        rh.note(rmk(RENDER_LOG as u64 + 2, 1, 900));
        eqs!(ch.through(5, 0) => CompThrough::Newest, ch.through(1, 0) => CompThrough::Newest,
            ch.through(5, 1) => CompThrough::At(mk(5, 1, 105)),
            rh.through(5, 0) => Through::Newest, rh.through(1, 0) => Through::Newest,
            rh.through(5, 1) => Through::At(rmk(5, 1, 105)));
    }

    #[test]
    fn test_m5_tvb_proactive_promotion() {
        use crate::queue::{
            m5_tvb_should_latch as latch, m5_tvb_should_promote as prom,
            M5_TVB_PROMOTE_THRESHOLD_PAGES as THRESH,
        };
        eqs!(THRESH => (cmd::M5_TVB_BLOCKS * cmd::M5_PB_BLOCK_PAGES * 3 / 4) as u32);
        checks!(!latch(THRESH - 1, 1280, 720), latch(THRESH, 64, 64),
            latch(0, 1920, 1080), latch(0, 2560, 1440));
        let (mut drn, mut ndef, mut ndrn) = (0u32, 0u32, 0u32);
        checks!(prom(true, false, 1, 0, || false, || { drn += 1; true }));
        for (l, p, s, i) in [(false, false, 1, 0), (true, true, 1, 0),
            (true, false, 0, 0), (true, false, 1, 1)] {
            checks!(!prom(l, p, s, i, || { ndef += 1; false }, || { ndrn += 1; true }));
        }
        checks!(!prom(true, false, 1, 0, || true, || { ndrn += 1; true }),
            !prom(true, false, 1, 0, || false, || false));
        eqs!(drn => 1, ndef => 0, ndrn => 0);
    }

    #[test]
    fn test_progress_timeline_ordering() {
        use uapi::drm_aurora_queue_progress as Prog;
        let mut page = Prog { ring_cons: 0, pad: 0, completed_timeline: 0 };
        let (sa, sb) = (stamp_slot!(21, 0), stamp_slot!(22, 0));
        let ((f5, s5), (f6, _), (f7, s7), (f8, s8)) = (
            ok!(sa.push(false)), ok!(sb.push(true)), ok!(sb.push(true)), ok!(sa.push(false)),
        );
        // SAFETY: `page` outlives `tl` and `tl.detach()` runs before `page` drops.
        let tl = ok!(unsafe { shim::ProgressTimeline::new(&raw mut page.completed_timeline) });
        let so = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        for (f, v) in [(&f5, 5), (&f6, 6), (&f7, 7), (&f8, 8)] {
            tl.arm_syncobj(ok!(shim::TimelineNode::new()), &so, f, f, v);
        }
        eqs!(page.completed_timeline => 0, sb.retire_hardirq(s7, 1) => 2,
            page.completed_timeline => 0, sa.retire_hardirq(s5, 1) => 1,
            page.completed_timeline => 7);
        tl.detach(); eqs!(sa.retire_hardirq(s8, 1) => 1, page.completed_timeline => 7);
    }

    #[test]
    fn test_progress_timeline_waits_for_untracked_predecessor() {
        use kernel::dma_fence::{FenceChain, RawDmaFence};
        let mut page = uapi::drm_aurora_queue_progress {
            ring_cons: 0, pad: 0, completed_timeline: 0 };
        let (so, slot) = (ok!(kernel::drm::syncobj::SyncObj::new_kunit()), stamp_slot!(23, 0));
        let ((f1, s1), (f3, s3)) = (ok!(slot.push(false)), ok!(slot.push(false)));
        so.add_point(ok!(FenceChain::new()), &f1, 1);
        let c1 = ok!(so.fence_get()); checks!(!shim::fence_is_signaled(c1.raw()));
        // SAFETY: `page` outlives `tl` and `tl.detach()` runs before `page` drops.
        let tl = ok!(unsafe { shim::ProgressTimeline::new(&raw mut page.completed_timeline) });
        let stub = shim::fence_stub();
        so.add_point(ok!(FenceChain::new()), &stub, 2);
        tl.arm_syncobj(ok!(shim::TimelineNode::new()), &so, &stub, &stub, 2);
        let c2 = ok!(so.fence_get());
        checks!(!shim::fence_is_signaled(c2.raw())); eqs!(page.completed_timeline => 0);
        so.add_point(ok!(FenceChain::new()), &f3, 3);
        tl.arm_syncobj(ok!(shim::TimelineNode::new()), &so, &f3, &f3, 3);
        eqs!(page.completed_timeline => 0, slot.retire_hardirq(s1, 1) => 1);
        ok!(shim::fence_wait(c1.raw(), 1000)); ok!(shim::fence_wait(c2.raw(), 1000));
        eqs!(page.completed_timeline => 2, slot.retire_hardirq(s3, 1) => 1,
            page.completed_timeline => 3);
        tl.detach();
    }

    #[test]
    fn test_classic_tracker_claim_capacity() {
        let mut tr = ok!(fw::ClassicEngineTrack::new());
        for _ in 0..fw::CLASSIC_COMP_MAX_PIPES {
            ok!(tr.claim_compute(1, true, false));
            ok!(tr.claim_render(1, true));
        }
        eqs!(tr.claim_compute(1, true, false).err() => Some(ENOMEM),
            tr.claim_render(1, true).err() => Some(ENOMEM));
        tr.release_render(1, true);
        ok!(tr.claim_render(1, true));
    }

    #[test]
    fn test_classic_mesh_renders_exclude_other_vms() {
        let slot = stamp_slot!(3);
        let ((plain, _), (mesh, last)) = (ok!(slot.push(false)), ok!(slot.push(false)));
        let (mut tr, mut wait) = (ok!(fw::ClassicEngineTrack::new()), None);
        ok!(tr.claim_render(1, false));
        tr.note_render(1, &plain, false, false); tr.release_render(1, false);
        checks!(!tr.render_blockers(2, false, &mut wait), wait.is_none(),
            !tr.render_blockers(2, true, &mut wait), wait.is_some());
        wait = None; checks!(!tr.render_blockers(1, true, &mut wait), wait.is_none());
        ok!(tr.claim_render(1, true)); checks!(tr.render_blockers(2, false, &mut wait));
        tr.note_render(1, &mesh, true, false); tr.release_render(1, true);
        for m in [false, true] {
            wait = None; checks!(!tr.render_blockers(2, m, &mut wait), wait.is_some());
        }
        eqs!(slot.retire_hardirq(last, 1) => 2);
        wait = None; checks!(!tr.render_blockers(2, true, &mut wait), wait.is_none());
    }

    #[test]
    fn test_classic_initbm_runs_alone() {
        use vm::classic_initbm;
        checks!(classic_initbm(0, false, 1, 1), classic_initbm(2, true, 1, 1),
            classic_initbm(2, false, 1, 2), !classic_initbm(2, false, 1, 1));
        let slot = stamp_slot!(3);
        let ((other, os), (prime, ps)) = (ok!(slot.push(false)), ok!(slot.push(false)));
        let (mut tr, mut wait) = (ok!(fw::ClassicEngineTrack::new()), None);
        checks!(!tr.engine_busy(&mut wait), wait.is_none());
        ok!(tr.claim_render(2, false)); checks!(tr.engine_busy(&mut wait), wait.is_none());
        tr.note_render(2, &other, false, false); tr.release_render(2, false);
        checks!(tr.engine_busy(&mut wait), wait.is_some());
        let turn = fw::ClassicTurn { queue: 5, prio: 2 };
        tr.hold_drain(turn, wait.take(), 100);
        checks!(tr.drain_holder(6, 100), !tr.drain_holder(5, 100));
        eqs!(slot.retire_hardirq(os, 1) => 1);
        checks!(tr.drain_holder(6, 200), !tr.drain_holder(6, 200 + fw::CLASSIC_WAITER_GRACE_NS),
            !tr.engine_busy(&mut wait));
        tr.hold_drain(turn, None, 300); tr.release_drain(5); checks!(!tr.drain_holder(6, 300));
        ok!(tr.claim_render(1, false));
        tr.note_render(1, &prime, false, true); tr.release_render(1, false);
        checks!(tr.initbm_blocker().is_some()); eqs!(slot.retire_hardirq(ps, 2) => 1);
        checks!(tr.initbm_blocker().is_none(), !tr.engine_busy(&mut wait));
    }

    #[test]
    fn test_classic_initbm_live_count() {
        use core::sync::atomic::{AtomicU32, Ordering};
        let live = ok!(kernel::sync::Arc::new(AtomicU32::new(0), GFP_KERNEL));
        let cnt = || live.load(Ordering::Acquire);
        let (a, b) = (stamp_slot!(3), stamp_slot!(4));
        let (_, s1) = ok!(a.push(false));
        a.note_initbm(s1, &live); a.note_initbm(s1, &live); eqs!(cnt() => 1);
        let ((_, s2), (_, s3)) = (ok!(a.push(false)), ok!(b.push(false)));
        b.note_initbm(s3, &live); eqs!(cnt() => 2);
        a.note_initbm(s1, &live); eqs!(cnt() => 2, a.retire_hardirq(s2, 1) => 2, cnt() => 1);
        b.abort_all(ECANCELED); eqs!(cnt() => 0);
        let (_, s4) = ok!(a.push(false));
        a.note_initbm(s4, &live); eqs!(cnt() => 1);
        checks!(a.rollback(s4, ECANCELED)); eqs!(cnt() => 0);
    }

    const ADM_A: u64 = 1;
    const ADM_B: u64 = 2;
    const ADM_C: u64 = 3;
    const ADM_EX: bool = true;
    const ADM_CO: bool = false;
    fn adm_ended(mask: u64) -> impl Fn(&u32) -> bool { move |job| mask & (1 << job) != 0 }
    fn adm_run(steps: &[(bool, u64, u32, u64, Option<u32>)]) -> admission::Admission<u32> {
        let mut g = admission::Admission::<u32>::new();
        for &(ex, c, j, m, want) in steps {
            let e = adm_ended(m);
            eqs!(if ex { g.exclusive(c, &j, e) } else { g.compute(c, &j, e) } => want);
        }
        g
    }
    #[test]
    fn test_admission_one_client_s_exclusive_commands_run_together() {
        checks!(adm_run(&[(ADM_EX, ADM_A, 1, 0, None), (ADM_EX, ADM_A, 2, 0, None),
            (ADM_EX, ADM_A, 1, 0, None)]).busy());
    }
    #[test]
    fn test_admission_another_client_s_exclusive_command_waits_for_the_running_one() {
        adm_run(&[(ADM_EX, ADM_A, 1, 0, None), (ADM_EX, ADM_B, 2, 0, Some(1)),
            (ADM_EX, ADM_B, 2, 0, Some(1)), (ADM_EX, ADM_B, 2, 1 << 1, None)]);
    }
    #[test]
    fn test_admission_the_first_refused_client_goes_before_the_holder_s_next_command() {
        adm_run(&[(ADM_EX, ADM_A, 1, 0, None), (ADM_EX, ADM_B, 2, 0, Some(1)),
            (ADM_EX, ADM_A, 3, 0, Some(2)), (ADM_EX, ADM_C, 4, 0, Some(1)),
            (ADM_EX, ADM_A, 3, 1 << 1, Some(2)), (ADM_EX, ADM_B, 2, 1 << 1, None),
            (ADM_EX, ADM_A, 3, 1 << 1, Some(2)), (ADM_EX, ADM_A, 3, 1 << 1 | 1 << 2, None)]);
    }
    #[test]
    fn test_admission_a_refused_command_that_ended_gives_up_its_place() {
        adm_run(&[(ADM_EX, ADM_A, 1, 0, None), (ADM_EX, ADM_B, 2, 0, Some(1)),
            (ADM_EX, ADM_A, 3, 1 << 2, None)]);
    }
    #[test]
    fn test_admission_a_client_with_the_limit_in_flight_waits_for_one_of_its_own() {
        let mut g = admission::Admission::<u32>::new();
        for j in 0..16u32 { eqs!(g.exclusive(ADM_A, &j, adm_ended(0)) => None); }
        eqs!(g.exclusive(ADM_A, &40, adm_ended(0)) => Some(0),
            g.exclusive(ADM_A, &40, adm_ended(1 << 5)) => None);
    }
    #[test]
    fn test_admission_other_clients_compute_waits_for_a_exclusive_command() {
        checks!(!adm_run(&[(ADM_CO, ADM_B, 9, 0, None)]).busy());
        adm_run(&[(ADM_EX, ADM_A, 1, 0, None), (ADM_CO, ADM_A, 2, 0, None),
            (ADM_CO, ADM_B, 3, 0, Some(1)), (ADM_CO, ADM_C, 4, 0, Some(1)),
            (ADM_CO, ADM_C, 4, 1 << 1, None), (ADM_CO, ADM_B, 3, 1 << 1, None)]);
    }
    #[test]
    fn test_admission_a_compute_command_that_waited_runs_before_more_exclusive_work() {
        adm_run(&[(ADM_EX, ADM_A, 1, 0, None), (ADM_CO, ADM_B, 2, 0, Some(1)),
            (ADM_EX, ADM_A, 3, 0, Some(2)), (ADM_CO, ADM_B, 2, 1 << 1, None),
            (ADM_EX, ADM_A, 3, 1 << 1, Some(2)), (ADM_EX, ADM_A, 3, 1 << 1 | 1 << 2, None),
            (ADM_CO, ADM_B, 4, 1 << 1 | 1 << 2, Some(3))]);
    }
    #[test]
    fn test_admission_a_waiting_compute_command_does_not_hold_its_own_client_s_exclusive() {
        adm_run(&[(ADM_EX, ADM_A, 1, 0, None), (ADM_CO, ADM_B, 2, 0, Some(1)),
            (ADM_EX, ADM_B, 3, 0, Some(1)), (ADM_EX, ADM_B, 3, 1 << 1, None)]);
    }
    #[test]
    fn test_admission_a_waiting_compute_command_that_ended_gives_up_its_turn() {
        checks!(!adm_run(&[(ADM_EX, ADM_A, 1, 0, None), (ADM_CO, ADM_B, 2, 0, Some(1)),
            (ADM_EX, ADM_A, 3, 1 << 2, None),
            (ADM_CO, ADM_B, 5, 1 << 1 | 1 << 2 | 1 << 3, None)]).busy());
    }
    #[test]
    fn test_admission_a_waiting_compute_command_and_a_refused_client_both_get_their_turn() {
        let (f, c) = (1 << 1, 1 << 1 | 1 << 3);
        checks!(!adm_run(&[(ADM_EX, ADM_A, 1, 0, None), (ADM_EX, ADM_B, 2, 0, Some(1)),
            (ADM_CO, ADM_C, 3, 0, Some(1)), (ADM_EX, ADM_A, 4, 0, Some(3)),
            (ADM_CO, ADM_C, 3, f, None), (ADM_EX, ADM_B, 2, f, Some(3)),
            (ADM_EX, ADM_A, 4, f, Some(3)), (ADM_EX, ADM_A, 4, c, Some(2)),
            (ADM_EX, ADM_B, 2, c, None), (ADM_EX, ADM_A, 4, c, Some(2)),
            (ADM_EX, ADM_A, 4, c | 1 << 2, None),
            (ADM_CO, ADM_C, 5, c | 1 << 2 | 1 << 4, None)]).busy());
    }
    #[test]
    fn test_admission_the_turn_s_client_passes_the_next_one_once() {
        let (a, c, m) = (1 << 1, 1 << 3, 1 << 4);
        /* C's queue offers its exclusive command 4 before its compute command 3, which B waits
         * for: C goes on. A's compute command 5 then takes no turn before B has gone. */
        adm_run(&[(ADM_EX, ADM_A, 1, 0, None), (ADM_EX, ADM_B, 2, 0, Some(1)),
            (ADM_CO, ADM_C, 3, 0, Some(1)), (ADM_EX, ADM_C, 4, 0, Some(1)),
            (ADM_EX, ADM_B, 2, a, Some(3)), (ADM_EX, ADM_C, 4, a, None),
            (ADM_CO, ADM_C, 3, a, None), (ADM_CO, ADM_A, 5, a | c, Some(4)),
            (ADM_EX, ADM_B, 2, a | c | m, None), (ADM_CO, ADM_A, 5, a | c | m, Some(2)),
            (ADM_EX, ADM_C, 6, a | c | m, Some(5))]);
    }
    #[test]
    fn test_admission_everything_ended_leaves_nothing_behind() {
        checks!(!adm_run(&[(ADM_EX, ADM_A, 1, 0, None), (ADM_EX, ADM_B, 2, 0, Some(1)),
            (ADM_CO, ADM_C, 3, 0, Some(1)), (ADM_CO, ADM_C, 3, 0b1110, None)]).busy());
    }
    #[test]
    fn test_admission_job_ends_with_its_command() {
        let (slot, dropped) = (stamp_slot!(3), ok!(admission::Job::new()));
        drop(admission::Ticket::new(dropped.clone()));
        checks!(dropped.ended(), dropped.wait_committed(1).is_ok());
        let job = ok!(admission::Job::new());
        let ticket = admission::Ticket::new(job.clone());
        checks!(!job.ended(), job.fence().is_none());
        eqs!(job.wait_committed(1).err() => Some(ETIMEDOUT));
        let (fence, stamp) = ok!(slot.push(false)); ticket.commit(&fence);
        checks!(!job.ended(), job.wait_committed(1).is_ok(), job.fence().is_some());
        eqs!(slot.retire_hardirq(stamp, 1) => 1);
        checks!(job.ended(), job != dropped && job == job.clone());
    }

    #[test]
    fn test_sksm_policy_matches_stock() {
        use uapi::{
            drm_aurora_queue_priority_DRM_AURORA_PRIORITY_HIGH as HIGH,
            drm_aurora_queue_priority_DRM_AURORA_PRIORITY_LOW as LOW,
            drm_aurora_queue_priority_DRM_AURORA_PRIORITY_MEDIUM as MEDIUM,
            drm_aurora_queue_priority_DRM_AURORA_PRIORITY_REALTIME as REALTIME,
        };
        for (p, m5, want) in [
            (HIGH, false, (1, 2, 0x0f, 0x2000)), (MEDIUM, false, (2, 2, 0x0f, 0x2000)),
            (LOW, false, (3, 2, 0x0f, 0x2000)), (HIGH, true, (1, 0, 20, 8192)),
            (MEDIUM, true, (2, 2, 4, 8192)), (LOW, true, (3, 0, 20, 8192)),
        ] {
            let s = ok!(cmd::SksmPolicy::of(p, m5));
            eqs!((s.prio, s.policy, s.qos_class, s.qos_share) => want);
        }
        checks!(cmd::SksmPolicy::of(REALTIME, false).is_err());
        let med = ok!(cmd::SksmPolicy::of(MEDIUM, true));
        let hi = ok!(cmd::SksmPolicy::of(HIGH, true));
        let (mut rec, mut g17p) = ([0u8; 0x80], [0u8; 0xc0]);
        cmd::encode_sksm_queue_record(&mut rec, true, 1, 2, 3, 4, &med, 7);
        check_words!(rd32, &rec; 0x28 => 2, 0x2c => 2, 0x3c => 2);
        eqs!((&rec[0x30..0x36], rd32(&rec, 0x34) >> 16) => (&[0u8; 6][..], 0xffff));
        rec[0x40..0x44].copy_from_slice(&5u32.to_le_bytes());
        cmd::put_sksm_queue_record_policy(&mut rec, true, &med); eqs!(rd32(&rec, 0x40) => 5);
        cmd::put_sksm_queue_record_policy(&mut rec, true, &hi);
        check_words!(rd32, &rec; 0x28 => 1, 0x3c => 0, 0x40 => u32::MAX);
        eqs!(&rec[0x30..0x38] => &[0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff]);
        let low = ok!(cmd::SksmPolicy::of(LOW, false));
        cmd::encode_sksm_queue_record(&mut g17p, false, 1, 2, 3, 4, &low, 7);
        check_words!(rd32, &g17p; 0x28 => 3, 0x40 => 2, 0x48 => 7);
    }

    #[test]
    fn test_packet_flags_match_stock() {
        use uapi::{
            drm_aurora_compute_flags_DRM_AURORA_COMPUTE_AS_BUILD as AS_BUILD,
            drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS as NO_QUERY,
            drm_aurora_compute_flags_DRM_AURORA_COMPUTE_USES_MATRIX as MATRIX,
            drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION as VISIBLE,
            drm_aurora_render_flags_DRM_AURORA_RENDER_DBIAS_IS_INT as DBIAS,
            drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES as FEW,
            drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT as MESH,
            drm_aurora_render_flags_DRM_AURORA_RENDER_NO_VERTEX_CLUSTERING as NO_CLUSTER,
            drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES as EMPTY,
            drm_aurora_render_flags_DRM_AURORA_RENDER_SHADER_WRITES as WRITES,
            drm_aurora_render_flags_DRM_AURORA_RENDER_SPLIT_EMPTY_TILES as SPLIT,
            drm_aurora_render_flags_DRM_AURORA_RENDER_VERTEX_SCRATCH as SCRATCH,
            drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS as WHOLE,
        };
        const BASE_COMMON: u32 = EMPTY | DBIAS | FEW;
        const COMMON: u32 = BASE_COMMON | MESH;
        let render = |flags, lim: &ring::RenderLimits| pkt_decode_render(
            &uapi::drm_aurora_pkt_render {
                render_flags: flags, width_px: 64, height_px: 64, layers: 1, samples: 1,
                sample_size_bytes: 8, utile_width_px: 32, utile_height_px: 32,
                vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
                ..Default::default()
            },
            lim,
        );
        let compute = |flags, lim: &ring::RenderLimits| pkt_decode_compute(
            &uapi::drm_aurora_pkt_compute {
                cdm_ctrl_stream_base: 0x10_0000_4000, cdm_ctrl_stream_end: 0x10_0000_8000,
                compute_flags: flags, ..Default::default()
            },
            lim,
        );
        for (id, takes, ctakes) in [
            (0x8122, COMMON | SPLIT | NO_CLUSTER, AS_BUILD | NO_QUERY),
            (0x6030, COMMON | SPLIT | NO_CLUSTER, AS_BUILD | NO_QUERY),
            (0x6031, BASE_COMMON | SPLIT | NO_CLUSTER, AS_BUILD | NO_QUERY),
            (0x6032, BASE_COMMON | SPLIT | NO_CLUSTER, AS_BUILD | NO_QUERY),
            (0x6034, BASE_COMMON | SPLIT | NO_CLUSTER, AS_BUILD | NO_QUERY),
            (0x8132, COMMON | SPLIT, AS_BUILD | NO_QUERY),
            (0x8140, COMMON | SPLIT, AS_BUILD | NO_QUERY),
            (
                0x6050, COMMON | SPLIT | WRITES | WHOLE,
                MATRIX | VISIBLE | NO_QUERY | ring::COST_MASK,
            ),
        ] {
            let spec = ok!(chip::lookup_by_id(id));
            let lim = ring::RenderLimits::of(spec);
            checks!(render(takes, &lim).is_ok());
            for bit in 0..32 {
                let f = 1u32 << bit;
                let rexp = if takes & f != 0 { Ok(()) }
                    else if f == SCRATCH && spec.is_classic() { Err(EOPNOTSUPP) }
                    else { Err(EINVAL) };
                eqs!(render(f, &lim) => rexp,
                    compute(f, &lim) => if ctakes & f != 0 { Ok(()) } else { Err(EINVAL) });
            }
        }
        /* M1 and M2 refuse `SPLIT_EMPTY_TILES`; M3 and later and A18 Pro take it on every firmware.
         * `DRM_AURORA_FEAT_SPLIT_EMPTY_TILES` is reported exactly where it is taken. */
        let refuse = [0x8103, 0x6000, 0x6001, 0x6002, 0x8112, 0x6020, 0x6021, 0x6022];
        let take = [
            0x8122, 0x6030, 0x6031, 0x6032, 0x6034, 0x8132, 0x6040, 0x6041, 0x8140, 0x6050, 0x8142,
            0x8152,
        ];
        for spec in &chip::CHIPS {
            let takes = take.contains(&spec.chip_id);
            checks!(takes != refuse.contains(&spec.chip_id));
            let lim = ring::RenderLimits::of(spec);
            eqs!(render(SPLIT, &lim) => if takes { Ok(()) } else { Err(EINVAL) },
                lim.takes_split_empty_tiles() => takes);
        }
    }

    #[test]
    fn test_uat_sparse_single_page_and_permissions() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let ro = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ;
        let wo = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let (p_wo, p_no) = (uat::encode_user_pte(0x5000_0000, wo),
            uat::encode_user_pte(0x5000_0000, 0));
        checks!(p_wo & (1 << 53) != 0, p_wo & (1 << 54) == 0,
            p_no & (1 << 53) != 0, p_no & (1 << 54) != 0);
        ok!(pt.map_user_range(0x1_0000_0000, 0x6000_0000, 4 * 16384, ro, true));
        ok!(pt.map_user_range(0x1_0000_0000, 0x7000_0000, 16384, ro, true));
        eqs!(pt.lookup(0x1_0000_0000) & uat::PTE_ADDR_MASK => 0x7000_0000);
        for i in 1..4u64 {
            eqs!(pt.lookup(0x1_0000_0000 + i * 16384) & uat::PTE_ADDR_MASK => 0x6000_0000);
        }
        eqs!(pt.unmap_range(0x1_0000_0000, 4 * 16384) => 4);
    }

    #[test]
    fn test_classic_qinfo_and_sched_ctx_encoders() {
        let (mut sctx, mut notif, mut qbuf) = ([0u8; 0x38], [0u8; 0x118], kbuf!(0x24c0));
        cmd::encode_classic_sched_ctx(&mut sctx);
        eqs!(sctx[0x00] => 0xff, sctx[0x01] => 0xff, sctx[0x05] => 0x01,
            sctx[0x26] => 0x02, sctx[0x33] => 0xff);
        cmd::encode_classic_notifier(&mut notif, 0xffff_fc20_0000_4000, 7);
        eqs!(rd64(&notif, 0x00) => 0xffff_fc20_0000_4000);
        check_words!(rd32, &notif; 0x24 => 7, 0x114 => 1);
        for (is_g15s, hdr) in [(false, 0x80u64), (true, 0x88u64)] {
            cmd::encode_classic_qinfo(&mut qbuf, is_g15s, 0xffff_fc20_0001_0000,
                0xffff_fc20_0002_0000, 0xffff_fc20_0003_0000, 0xffff_fc20_0004_0000,
                0xffff_fc20_0005_0000);
            check_words!(rd64, &qbuf; 0x18 => 0xffff_fc20_0004_0000 + hdr,
                0x78 => 0xffff_fc20_0005_0000, 0x80 => if is_g15s { 4 } else { 0 });
        }
    }

    #[test]
    fn test_initdata_mmio_regmap_all_chips() {
        let (esz, mut hw) = (core::mem::size_of::<abi::FwRegmapEntry>(), kbuf!(0x2000));
        for spec in &chip::CHIPS {
            hw.fill(0);
            if spec.is_tier3() {
                /* Tier 3 builds its own 60-slot regmap (`v27_2_hw`), not an `MmioProfile`. */
                let cfg = ok!(v27_2_hw::lookup_v27_2_hw(spec.chip_id));
                let _ = ok!(v27_2_hw::populate_v27_2_regmap(
                    cfg, spec.default_sgx_phys, 0x100_0000, None, &mut hw,
                ));
                let s17 = v27_2_hw::V27_2_REGMAP_OFFSET + 17 * esz;
                checks!(rd64(&hw, s17 + 8) >= v27_2_hw::V27_2_MMIO_VA_BASE,
                    rd32(&hw, s17 + 0x10) != 0);
                eqs!(rd64(&hw, s17) => spec.default_sgx_phys);
                continue;
            }
            initdata::populate_mmio_regmap(spec, spec.default_sgx_phys, None, &mut hw);
            let s17 = 0x640 + 17 * esz;
            checks!(rd64(&hw, 0x640) != 0, rd64(&hw, 0x648) >= initdata::FW_MMIO_APERTURE_42BIT,
                rd32(&hw, s17 + 0x10) != 0);
            eqs!(rd64(&hw, s17) => spec.default_sgx_phys);
            if spec.chip_id == 0x6050 {
                let s3 = ok!(spec.mmio.windows.iter().find(|w| w.slot == 3));
                for i in 1..s3.count() { eqs!(s3.instance(i) - s3.instance(i - 1) => 0x200_0000); }
                eqs!(rd32(&hw, 0x640 + 3 * esz + 0x10) => s3.elem_size * s3.count() as u32);
            }
        }
        let ultra = ok!(chip::select_t6050(0x0b06_1100, 0x0002_040a));
        let win = |s: u8| ultra.mmio.windows.iter().find(|w| w.slot == s);
        eqs!((ok!(win(3)).count(), ok!(win(20)).count(), ok!(win(24)).count()) => (8, 12, 8),
            ok!(win(20)).instance(8) => 0x35a_8000, ok!(win(24)).instance(4) => 0x40_00ec_0000,
            (ok!(win(13)).count(), ok!(win(59)).count()) => (1, 4));
        hw.fill(0); initdata::populate_mmio_regmap(ultra, ultra.default_sgx_phys, None, &mut hw);
        for (slot, total) in [(20usize, 12 * 0x40000u32), (24, 8 * 0x10000), (59, 4 * 0x60000)] {
            let o = 0x640 + slot * esz;
            eqs!(rd64(&hw, o) => ultra.default_sgx_phys + ok!(win(slot as u8)).instance(0),
                rd32(&hw, o + 0x10) => total);
        }
    }

    #[test]
    fn test_classic_governor_as_stock() {
        use power::{
            demand, smooth, top_of, utilization, Governor, FLOOR, PSTATE_MAX as PMAX,
            RAMP_WINDOW_NS as RAMP, WINDOW_NS as W,
        };
        const TOP: u32 = 9;
        const T: u64 = 1_000_000_000;
        eqs!(utilization(W / 4, W) => 25, utilization(2 * W, W) => 100,
            utilization(0, 0) => 100, utilization(u64::MAX, u64::MAX) => 100,
            smooth(100, 0, W) => 75, smooth(100, 0, 4 * W) => 0,
            demand(FLOOR, 70, 0, TOP) => TOP, demand(4, 50, 0, TOP) => 5,
            demand(TOP, 5, 80, TOP) => TOP, demand(6, 20, 20, TOP) => 5,
            demand(TOP, 0, 5, TOP) => FLOOR, demand(FLOOR, 25, 24, TOP) => FLOOR,
            (top_of(10), top_of(11), top_of(12), top_of(0)) => (9, 10, PMAX, FLOOR));
        let started = |top| {
            let mut g = Governor::new(TOP); eqs!(g.govern(T, TOP, false) => FLOOR); g.top = top; g
        };
        let mut g = started(TOP);
        for dt in [1_000_000, 3_000_000] { g.busy(T + dt); }
        for dt in [6_000_000, 9_000_000] { g.idle(T + dt); }
        eqs!(g.govern(T + W - 1, TOP, false) => FLOOR,
            g.govern(T + W, TOP, false) => FLOOR, g.average => 6);
        let (mut g, mut now, mut passes) = (started(TOP), T + 8 * W, 0);
        g.busy(T); for n in 1..=8 { eqs!(g.govern(T + n * W, TOP, true) => TOP); }
        eqs!(g.steady_until(TOP) => Some(now + W), g.next_check(now, TOP) => Some(W),
            g.govern(now + W - 1, TOP, true) => TOP, g.steady_until(TOP) => Some(now + W));
        g.idle(now); eqs!(g.steady_until(TOP) => None);
        while g.decaying() {
            eqs!(g.next_check(now, TOP) => Some(W));
            now += W; g.govern(now, TOP, false); passes += 1; checks!(passes <= 10);
        }
        checks!(g.demand == FLOOR && passes > 1); eqs!(g.next_check(now, TOP) => None);
        let (mut g, mut t) = (started(PMAX), T);
        for _ in 0..20 { g.busy(t); g.idle(t + 200_000); t += 250_000; }
        g.busy(t); eqs!(g.govern(t, PMAX, true) => PMAX);
        let mut g = started(PMAX);
        g.busy(T); g.idle(T + 2_500_000); g.busy(T + RAMP);
        eqs!(g.govern(T + RAMP, PMAX, true) => FLOOR + 1);
        let (mut g, mut now) = (started(PMAX), T);
        for _ in 0..10 {
            g.busy(now); checks!(g.govern(now + 2_500_000, PMAX, true) <= FLOOR + 1);
            g.idle(now + 2_500_000); now += 16_666_667;
            checks!(g.govern(now, PMAX, false) <= FLOOR + 1);
        }
        eqs!(g.demand => FLOOR);
    }

    #[test]
    fn test_classic_clpc_busy_share() {
        use power::{
            classic_next_check, permille_of, ClpcBusyAction as A, ClpcBusyShare,
            CLPC_BUSY_IDLE_RESET_NS as IDLE_RST, CLPC_BUSY_LONG_NS as LONG_NS,
            CLPC_BUSY_WINDOW_NS as WIN,
        };
        const T0: u64 = 2_000_000_000;
        eqs!(
            permille_of(0, WIN) => 0,
            permille_of(WIN / 4, WIN) => 250,
            permille_of(2 * WIN, WIN) => 1000,
            permille_of(0, 0) => 1000,
            classic_next_check(None, Some(IDLE_RST)) => Some(IDLE_RST),
            classic_next_check(Some(20_000_000), Some(IDLE_RST)) => Some(20_000_000),
            classic_next_check(Some(IDLE_RST), Some(5_000_000)) => Some(5_000_000),
            classic_next_check(None, None) => None
        );

        // Light paced workload: 2 ms busy per 20 ms over 200 ms -> ~100 permille, then idle clear.
        let mut s = ClpcBusyShare::new();
        let mut t = T0;
        let mut got = None;
        for _ in 0..10 {
            if let Some(act) = s.on_publish(t) { got = Some(act); }
            if let Some(act) = s.on_drain(t + 2_000_000) { got = Some(act); }
            t += 20_000_000;
        }
        let act = got.or_else(|| s.on_service(T0 + WIN, false));
        eqs!(act => Some(A::Set(100)));
        // After drain, idle-clear timer is armed even if governor is at FLOOR.
        checks!(s.next_check(T0 + WIN).is_some());
        // Once idle reaches CLPC_BUSY_IDLE_RESET_NS from last drain, emits Clear and stops timer.
        let last_drain = T0 + 9 * 20_000_000 + 2_000_000;
        eqs!(
            s.on_service(last_drain + IDLE_RST - 1, false) => None,
            s.on_service(last_drain + IDLE_RST, false) => Some(A::Clear),
            s.next_check(last_drain + IDLE_RST) => None
        );

        // Sustained continuous run while below top lifts immediately at CLPC_BUSY_LONG_NS.
        let mut s2 = ClpcBusyShare::new();
        eqs!(s2.on_publish(T0) => None);
        eqs!(s2.on_drain(T0 + 20_000_000) => None);
        eqs!(s2.on_publish(T0 + 110_000_000) => None);
        eqs!(s2.on_drain(T0 + 120_000_000) => None);
        eqs!(s2.on_service(T0 + WIN, false) => Some(A::Set(150)));
        // Next burst within idle-reset keeps below_top; running LONG_NS lifts to 1000.
        let t_burst = T0 + WIN + 10_000_000;
        eqs!(s2.on_publish(t_burst) => None);
        eqs!(s2.steady_until() => None);
        eqs!(s2.on_service(t_burst + LONG_NS, true) => Some(A::Set(1000)));
        checks!(s2.steady_until().is_some());

        // Resume after >= IDLE_RST clears stale busy share so cold bursts start at top column.
        let mut s3 = ClpcBusyShare::new();
        let _ = s3.on_publish(T0);
        let _ = s3.on_drain(T0 + 5_000_000);
        eqs!(s3.on_publish(T0 + 5_000_000 + IDLE_RST) => Some(A::Clear));

        // High-duty partial window (>= 800 permille over >= LONG_NS) lifts immediately to 1000
        // even with brief drain gaps that prevent a single unbroken LONG_NS run (SKSM/G18 #5366).
        let mut s4 = ClpcBusyShare::new();
        eqs!(s4.on_publish(T0) => None);
        eqs!(s4.on_drain(T0 + 20_000_000) => None);
        eqs!(s4.on_publish(T0 + 110_000_000) => None);
        eqs!(s4.on_drain(T0 + 120_000_000) => None);
        eqs!(s4.on_service(T0 + WIN, false) => Some(A::Set(150)));
        let t1 = T0 + WIN + 1_000_000;
        eqs!(s4.on_publish(t1) => None);
        eqs!(s4.on_drain(t1 + 25_000_000) => None);
        eqs!(s4.on_publish(t1 + 27_000_000) => None);
        eqs!(s4.on_service(t1 + LONG_NS, true) => Some(A::Set(1000)));
        s4.clear_active();
        eqs!(s4.next_check(t1 + LONG_NS) => None);
    }

    #[test]
    fn test_m5_region_c_freelist_and_canonical_resv() {
        let mut rc = kbuf!(0x1ca0);
        initdata::encode_m5_region_c(&mut rc, 13, 0x1_8244, 3500);
        check_words!(rd32, &rc; 0x0024 => 0xbb8, 0x0030 => 1, 0x0034 => 1, 0x0038 => 1,
            0x0040 => 0x78, 0x0062 => 1, 0x0066 => 1, 0x006a => 3, 0x007c => 1,
            0x0088 => 0x1_8244, 0x008c => 1300, 0x0090 => 1300, 0x009c => 1400, 0x07c8 => 3500,
            0x07e4 => 0x3f19_999a, 0x07f4 => 1, 0x09a0 => 0x28, 0x09c0 => 2, 0x09c4 => 40,
            0x09d4 => 50, 0x09e0 => 50, 0x1c30 => 250, 0x1c80 => 0x300, 0x1c84 => 0x100);
        check_words!(rd16, &rc; 0x0058 => 0xffff, 0x005a => 0x28, 0x005c => 0xffff);
        eqs!(*ok!(rc.get(0x006e)) => 1, *ok!(rc.get(0x1c45)) => 1);
        let mut fl = [0u8; 0x100];
        cmd::encode_sksm_freelist_m5(&mut fl, 1, 0x11_0000_0000, 0x11_0001_0000,
            0xffff_fe00_0000_0000, 8, 8192, 0x40_0000, 0x4000, false);
        check_words!(rd32, &fl; 0x7c => 1, 0x80 => 1);
        cmd::encode_sksm_freelist_m5(&mut fl, 129, 0x12_0000_0000, 0x12_0001_0000,
            0xffff_fe00_0000_0000, 16, 16384, 0x40_0000, 0x4000, true);
        check_words!(rd32, &fl; 0x7c => 0, 0x80 => 4);
        let m5 = ok!(chip::CHIPS.iter().find(|c| c.chip_id == 0x6050));
        let ov = |a, b| vm::Vm::va_overlaps_reserved(m5, 0x10_0000_0000, 0x10_0200_0000, a, b);
        checks!(ov(0x80_0400_0000, 0x80_0440_0000), ov(0x81_0000_0000, 0x81_0004_0000),
            !ov(0x71_0000_0000, 0x71_0004_0000));
    }

    fn assert_disjoint_aligned(ranges: &[(u64, u64)]) {
        let mask = (chip::PAGE_SIZE as u64) - 1;
        for (i, &(a, an)) in ranges.iter().enumerate() {
            if an == 0 { continue; }
            eqs!(a & mask => 0, an & mask => 0);
            for &(b, bn) in ok!(ranges.get(i + 1..)) {
                checks!(bn == 0 || a + an <= b || b + bn <= a);
            }
        }
    }

    #[test]
    fn test_graph_range_tables_and_classic_spans() {
        use queue::{
            ClientPerm as Cp, CompObj as Co, RendObj as Ro, SksmComputeLayout as CLay,
            SksmRenderLayout as RLay,
        };
        let (m5, g17p) = (ok!(chip::lookup_by_id(0x6050)), ok!(chip::lookup_by_id(0x8140)));
        let page = chip::PAGE_SIZE as u64;
        for (spec, is_m5, ckib, rkib) in [
            (g17p, false, 23_616, 51_872), (m5, true, 40_976, 13_152),
        ] {
            let mut all: KVec<(u64, u64)> = KVec::new();
            let mut check = |cl: &[(u64, u64)], lo: &[(u64, u64)]| {
                assert_disjoint_aligned(cl);
                for &(va, n) in lo.iter().filter(|r| r.1 != 0) { checks!(cl.contains(&(va, n))); }
                for &(va, n) in cl.iter().filter(|r| r.1 != 0) {
                    checks!(vm::Vm::va_overlaps_reserved(spec, 0, 0, va, va + page),
                        vm::Vm::va_overlaps_reserved(spec, 0, 0, va + n - page, va + n));
                    ok!(all.push((va, n), GFP_KERNEL));
                }
            };
            for qid in 32..64u32 {
                let lay = CLay::new(is_m5, qid);
                check(&lay.client_ranges(), &lay.lower_ranges());
                eqs!(lay.pinned_bytes() => ckib * 1024);
            }
            for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
                let lay = RLay::new(cmd::PbLayout::new(is_m5, 24 << 30), pair);
                check(&lay.client_ranges(), &lay.lower_ranges());
                let (n, blk, stride) = lay.tvb_geometry();
                checks!(n >= 1 && blk as u64 <= stride);
                eqs!(lay.range(Ro::Tvb).1 => (n as u64 - 1) * stride + blk as u64,
                    lay.pinned_bytes() => rkib * 1024);
            }
            assert_disjoint_aligned(&all);
        }
        for m in &queue::SKSM_COMPUTE_MAPS {
            checks!(m.perm(true) != Cp::FwRw);
            if matches!(m.obj, Co::KickRing | Co::Descriptors) {
                for m5 in [false, true] { checks!(matches!(m.perm(m5), Cp::Ro | Cp::None)); }
            }
        }
        for m in &queue::SKSM_RENDER_MAPS {
            checks!(m.perm(true) != Cp::FwRw);
            if matches!(m.obj, Ro::TaKickRing | Ro::FsKickRing | Ro::Descriptors) {
                for m5 in [false, true] { eqs!(m.perm(m5) => Cp::Ro); }
            }
        }
        let ranges = &vm::CLASSIC_RENDER_CLIENT_RANGES;
        eqs!(vm::CLASSIC_RENDER_POOL_BYTES => 268_176 * 1024,
            ranges.len() => 6 + vm::CLASSIC_RENDER_SLOTS);
        for s in 0..vm::CLASSIC_RENDER_SLOTS {
            let (base, size) = *ok!(ranges.get(6 + s));
            checks!(size >= 0x28_0000 + vm::CLASSIC_TILEMAP_BYTES as u64);
            if s + 1 < vm::CLASSIC_RENDER_SLOTS {
                checks!(base + size <= ok!(ranges.get(7 + s)).0);
            }
        }
    }

    #[test]
    fn test_sksm_pool_tables() {
        const GVA: u64 = 0x70_0410_0000;
        let g17p = |is_render| queue::SksmPoolLayout::new(false, is_render, GVA);
        let m5 = |board| queue::SksmPoolLayout::m5_with_blocks(
            board, false, GVA, resources::DEFAULT_POOL_BLOCKS);
        /* Layout, then offset, stride and tag of its run list. */
        for (l, runs, stride, tag) in [
            (g17p(false), 0x20_0000usize, 8usize, 0x100u64 << 52),
            (g17p(true), 0x20_0000, 0x40, 0x100u64 << 52),
            (m5(&chip::M5_J714), 0x80_0000, 8, 0),
            (m5(&chip::M5_J813), 0x40_0000, 0x40, 0x200u64 << 52),
        ] {
            let (first, pages) = (GVA + l.table_bytes as u64, l.blocks * l.blk_bytes / 0x1000);
            let (spans, mut mis, mut out) = (l.table_spans(), 0usize, 0usize);
            for q in 0..l.table_bytes / 8 {
                let off = q * 8;
                let want = if q < pages {
                    first + q as u64 * 0x1000
                } else if off >= runs && (off - runs) % stride == 0
                    && (off - runs) / stride < l.blocks
                {
                    (first + ((off - runs) / stride * l.blk_bytes) as u64) | tag
                } else { 0 };
                if l.table_qword(q) != want { mis += 1; }
                if want != 0 && !spans.iter().any(|&(o, n)| (o..o + n).contains(&off)) { out += 1; }
            }
            let written: usize = spans.iter().map(|&(_, n)| n).sum();
            eqs!(mis => 0, out => 0, l.total => l.table_bytes + l.blocks * l.blk_bytes);
            checks!(written * 8 <= l.table_bytes);
        }
    }

    #[test]
    fn test_isp_bgobjvals() {
        let mut pkt = uapi::drm_aurora_pkt_render { isp_bgobjvals: 0x5a, ..Default::default() };
        eqs!(cmd::isp_bgobjvals(&pkt) => 0x35a);
        pkt.isp_bgobjvals = 0x0012_345a; eqs!(cmd::isp_bgobjvals(&pkt) => 0x0012_345a);
    }

    #[test]
    fn test_tvb_firmware_step_and_budget() {
        for (m5, slots, bytes) in [
            (true, cmd::PbLayout::new(true, 24 << 30).slots, 0x80000u64),
            (false, cmd::G17P_PB_BLOCK_SLOTS, 0x20000),
        ] {
            let lay = tvb::Layout::new(cmd::PbLayout::new(m5, 24 << 30));
            let (lim, room) = (128u64 << 20, (128u64 << 20) - (128u64 << 20) / 8);
            eqs!(lay.step(48, room - 10 * bytes, lim) => 10,
                lay.step(48, room - 10 * bytes + 1, lim) => 0,
                lay.step(48, u64::MAX, lim) => 0, lay.step(48, 0, 0) => 10,
                lay.step(slots - 4, room - 3 * bytes, lim) => 3,
                lay.step(slots - 1, 0, lim) => 0, lay.step(slots, 0, lim) => 0);
        }
    }

    #[test]
    fn test_tvb_firmware_append() {
        let m5_pb = cmd::PbLayout::new(true, 24 << 30);
        for (m5, size, slots, table, ctl, stride) in [
            (true, m5_pb.bytes(), m5_pb.slots, 0x4000, 0x300, 17u32),
            (false, 0x48000, 0xd1a, 0x40000, 0x20000, 5),
        ] {
            let lay = tvb::Layout::new(cmd::PbLayout::new(m5, 24 << 30));
            let gva = target::target_arena_start(m5, false);
            let first = ((gva - 0x10_0000_0000) / 0x8000) as u32;
            let (mut words, total) = (wire_buf_u32(size / 4, 0xfeed_beef), slots - 3);
            let (before, after) = ([total, total, total - 8], [total, total, total - 2]);
            for (i, &w) in after.iter().enumerate() { *ok!(words.get_mut(ctl / 4 + i)) = w as u32; }
            let pb = fw::FwObj::kunit_view(words.as_mut_ptr().cast(), size, true);
            let (mut exts, mut pend) = (ok!(KVec::with_capacity(1, GFP_KERNEL)), Some(gva));
            let append = ok!(lay.plan(before, after, gva, 10));
            checks!(append.commit(&pb, &mut pend, &mut exts), pend.is_none());
            eqs!(exts.first() => Some(&gva), words[ctl / 4] => 7,
                words[ctl / 4 + 1] => 7, words[ctl / 4 + 2] => after[2] as u32);
            for i in 0..10 {
                let s = (total + i) % slots;
                eqs!(words[table / 4 + s * 2] => first + i as u32 * stride,
                    words[table / 4 + s * 2 + 1] => 0);
            }
            for at in [table + 7 * 8, table + (total - 1) * 8, 0x8000, 0x34, 0x3c, 0x40, 0x54] {
                eqs!(words[at / 4] => 0xfeed_beef);
            }
        }
    }

    #[test]
    fn test_tvb_firmware_request_identity() {
        let mut req = fw::TvbGrowReq { token: 52, vm_slot: 7, buffer_slot: 3, counter: 0x1234,
            subpipe: 2, halt_count: 0x1_0000_0003 };
        checks!(req.current(true, req.halt_count), !req.current(false, req.halt_count),
            !req.current(true, req.halt_count + 1),
            req.matches(52, 7), !req.matches(52, 8), !req.matches(53, 7));
        eqs!(tvb::pair(3) => Some(1));
        for s in [0, 1, 2 + fw::SKSM_RENDER_GRAPH_SLOTS as u32, u32::MAX] {
            checks!(tvb::pair(s).is_none());
        }
        req.vm_slot = -1; checks!(req.matches(52, 8), !req.matches(53, 8));
        for grew in [true, false] {
            let mut reply = [0u8; 64]; req.reply(&mut reply, grew);
            let exp = [abi::DEVCTL_TVB_GROW_REPLY, u32::from(grew), 3, u32::MAX, 0x1234, 2, 3, 1];
            for (i, w) in exp.into_iter().enumerate() { eqs!(rd32(&reply, 4 * i) => w); }
        }
    }

    #[test]
    fn test_tvb_firmware_unknown_and_backpressure() {
        let mut q = ok!(KBox::new(fw::TvbGrowQueue::new(), GFP_KERNEL));
        let mut req = fw::TvbGrowReq { buffer_slot: 2, vm_slot: -1, ..Default::default() };
        checks!(q.owner(req).is_none());
        req.buffer_slot = u32::MAX; checks!(q.owner(req).is_none());
        for c in 0..31 { req.counter = c; checks!(q.enqueue(req), q.enqueue(req)); }
        req.counter = 31;
        #[repr(align(8))]
        struct Slot(abi::FwEventRecord);
        let mut rec = Slot(abi::FwEventRecord {
            tag: abi::EVENT_TAG_TVB_GROW.to_le(), words: [0; 17] });
        rec.0.words[2] = req.counter.to_le();
        let (mut cons, mut consumer) = (255, 255u32.to_le());
        for full in [true, false] {
            // SAFETY: the aligned slot and cursor are private to this test.
            let ev = unsafe {
                fw::take_event(&rec.0, &mut consumer, &mut cons, false, |r| q.enqueue(r))
            };
            eqs!(ev.is_none() => full, cons => if full { 255 } else { 0 },
                u32::from_le(consumer) => cons);
            if full { checks!(q.finish()); }
        }
        checks!(!q.finish());
    }

    #[test]
    fn test_tvb_firmware_race_rollback() {
        for m5 in [true, false] {
            let lay = tvb::Layout::new(cmd::PbLayout::new(m5, 24 << 30));
            let (gva, before) = (target::target_arena_start(m5, false), [48, 48, 40]);
            checks!(lay.plan(before, [48, 48, 48], gva, 10).is_some(),
                lay.plan([1, 1, 2], [1, 1, 2], gva, 1).is_none(),
                lay.plan(before, before, target::target_arena_end(m5, false), 1).is_none());
            for after in [[49, 49, 40], [48, 47, 40], [48, 48, 39], [48, 48, 49]] {
                checks!(lay.plan(before, after, gva, 10).is_none());
            }
            let mut words = wire_buf_u32(0x48000 / 4, 0);
            let pb = fw::FwObj::kunit_view(words.as_mut_ptr().cast(), 0x48000, true);
            let (mut exts, mut pend) = (KVec::new(), Some(gva));
            let append = ok!(lay.plan(before, before, gva, 10));
            checks!(!append.commit(&pb, &mut pend, &mut exts),
                exts.is_empty(), words.iter().all(|&v| v == 0));
            eqs!(pend => Some(gva));
        }
    }

    #[test]
    fn test_pb_growth_matches_stock() {
        use crate::abi::put_u32;
        use cmd::{
            G17P_PB_BLOCK_SLOTS as SLOTS, G17P_PB_BLOCK_TABLE as BT, G17P_PB_CONTROL as CTL,
            SksmPbGrowth,
        };
        let mut blocks: KVec<u64> = ok!(KVec::with_capacity(112, GFP_KERNEL));
        for i in 0..48u64 { ok!(blocks.push(0x10_02e0_0000 + i * 0x28000, GFP_KERNEL)); }
        for i in 0..64u64 { ok!(blocks.push(0x10_4200_8000 + i * 0x28000, GFP_KERNEL)); }
        let lay = cmd::PbLayout::new(false, 24 << 30);
        let graph = |n| {
            let mut out = wire_buf(0x48000);
            pb_graph_enc(&mut out, lay, 0x10_0202_0000, ok!(blocks.get(..n))); out
        };
        let (fresh, add) = (graph(112), ok!(blocks.get(48..)));
        let mut g = graph(48);
        let r = ok!(cmd::encode_sksm_pb_growth(&mut g, 48, add, true));
        eqs!(r => SksmPbGrowth { total: 112, pages: Some(448) });
        for o in [CTL, CTL + 4] { put_u32(&mut g, o, r.total); }
        checks!(g[..] == fresh[..]);
        let (mut g, mut before) = (graph(48), graph(48));
        put_u32(&mut g, CTL + 8, 5); put_u32(&mut before, CTL + 8, 5);
        eqs!(ok!(cmd::encode_sksm_pb_growth(&mut g, 48, add, false)) =>
            SksmPbGrowth { total: 112, pages: None });
        checks!(ok!(g.get(..BT + 48 * 8)) == ok!(before.get(..BT + 48 * 8)),
            ok!(g.get(BT + 48 * 8..BT + 112 * 8)) == ok!(fresh.get(BT + 48 * 8..BT + 112 * 8)),
            ok!(g.get(BT + 112 * 8..)) == ok!(before.get(BT + 112 * 8..)));
        let mut g = graph(48);
        for s in 0xcd0..0xd10usize { put_u32(&mut g, BT + s * 8, 0x10 * s as u32); }
        for (o, v) in [(CTL, 0xd10), (CTL + 4, 0xd10), (CTL + 8, 0xcd0)] { put_u32(&mut g, o, v); }
        let r = ok!(cmd::encode_sksm_pb_growth(&mut g, 64, add, true));
        let fnew = rd32(&fresh, BT + 48 * 8);
        eqs!(r => SksmPbGrowth { total: 0x36, pages: Some(512) });
        check_words!(rd32, &g; BT + 0xd19 * 8 => fnew + 9 * 5, BT => fnew + 10 * 5,
            0x8000 => 0xcd00, 0x8000 + 63 * 16 + 12 => 0x10 * 0xd0f + 3,
            0x8000 + 64 * 16 => fnew, 0x8000 + 127 * 16 + 12 => fnew + 63 * 5 + 3,
            0x34 => 512, 0x3c => 0x36, 0x40 => 0xcd0, 0x54 => 511);
        let oob = 0x0f_ffff_8000u64.wrapping_sub(*ok!(blocks.get(48)));
        for (tot, com, rd, skew, err) in [
            (0xd00, 0xd00, 0, 0, ENOSPC), (48, 47, 0, 0, EINVAL),
            (SLOTS as u32, SLOTS as u32, 0, 0, EINVAL), (48, 48, SLOTS as u32, 0, EINVAL),
            (48, 48, 0, 0x4000, EINVAL), (48, 48, 0, oob, EINVAL),
        ] {
            let (mut g, mut want) = (graph(48), graph(48));
            for (o, v) in [(CTL, tot), (CTL + 4, com), (CTL + 8, rd)] { put_u32(&mut g, o, v); }
            want[..].copy_from_slice(&g);
            let mut added = [0u64; 64];
            for (a, &b) in added.iter_mut().zip(add.iter()) { *a = b.wrapping_add(skew); }
            eqs!(cmd::encode_sksm_pb_growth(&mut g, 48, &added, true) => Err(err));
            checks!(g[..] == want[..]);
        }
    }

    #[test]
    fn test_pb_growth_counts_listed_blocks() {
        const BASE: usize = cmd::G17P_TVB_BLOCKS;
        const CTL: usize = cmd::G17P_PB_CONTROL;
        let lay = cmd::PbLayout::new(false, 24 << 30);
        let base: [u64; BASE] = core::array::from_fn(|i| 0x10_02e0_0000 + i as u64 * 0x28000);
        let added: [u64; 64] = core::array::from_fn(|i| 0x10_4200_8000 + i as u64 * 0x28000);
        /* Firmware took `taken` blocks of the drained heap. Growth accepts that, so the header has
         * to count the blocks in the page list, not the blocks the heap owns. */
        for taken in 0..=BASE as u32 {
            let mut pb = wire_buf(lay.bytes());
            pb_graph_enc(&mut pb, lay, 0x10_0202_0000, &base);
            abi::put_u32(&mut pb, CTL + 8, taken);
            let pages = (BASE as u32 + 64 - taken) * 4;
            eqs!(ok!(cmd::encode_sksm_pb_growth(&mut pb, BASE, &added, true)) =>
                cmd::SksmPbGrowth { total: BASE as u32 + 64, pages: Some(pages) });
            check_words!(rd32, &pb; 0x34 => pages, 0x54 => pages - 1);
            let entry = |i: u32| rd32(&pb, cmd::G17P_PB_PAGE_LIST + i as usize * 4);
            checks!((0..pages).all(|i| entry(i) != 0));
            eqs!(entry(pages - 1) => ((added[63] - 0x10_0000_0000) / 0x8000) as u32 + 3);
        }
    }

    #[test]
    fn test_pb_growth_leaves_out_older_list() {
        const BASE: usize = cmd::G17P_TVB_BLOCKS;
        const CTL: usize = cmd::G17P_PB_CONTROL;
        let lay = cmd::PbLayout::new(false, 24 << 30);
        let base: [u64; BASE] = core::array::from_fn(|i| 0x10_02e0_0000 + i as u64 * 0x28000);
        let first: [u64; 64] = core::array::from_fn(|i| 0x10_4200_8000 + i as u64 * 0x28000);
        let second: [u64; 19] = core::array::from_fn(|i| 0x10_6000_8000 + i as u64 * 0x28000);
        let mut pb = wire_buf(lay.bytes());
        pb_graph_enc(&mut pb, lay, 0x10_0202_0000, &base);
        /* Before the second growth, firmware took 30 of the 96 blocks. Growth adds only 19, so the
         * new page list is shorter than the older one and doesn't overwrite its last entries. */
        for (blocks, added, taken) in [(BASE, &first[..], 0), (BASE + 64, &second[..], 30)] {
            abi::put_u32(&mut pb, CTL + 8, taken);
            let grown = ok!(cmd::encode_sksm_pb_growth(&mut pb, blocks, added, true));
            let entry = |i: u32| rd32(&pb, cmd::G17P_PB_PAGE_LIST + i as usize * 4);
            /* The blocks are in address order, so a page that is listed twice breaks the order. */
            checks!((1..rd32(&pb, 0x34)).all(|i| entry(i) > entry(i - 1)));
            let total = (blocks + added.len()) as u32;
            eqs!(grown => cmd::SksmPbGrowth { total, pages: Some((total - taken) * 4) });
            for o in [CTL, CTL + 4] { abi::put_u32(&mut pb, o, total); }
        }
        checks!(rd32(&pb, cmd::G17P_PB_PAGE_LIST + 85 * 4 * 4) != 0);
    }

    #[test]
    fn test_m5_tvb_chunks() {
        let (mut chunks, mut i) = ([0; 3], 0);
        ok!(queue::tvb_chunks(145, true, |n| { chunks[i] = n; i += 1; Ok(()) }));
        eqs!(chunks => [64, 64, 17]);
        for err in [ENOMEM, ENOSPC, EIO] {
            let mut made = 0;
            let res = queue::tvb_chunks(145, true, |n| {
                if made != 0 { return Err(err); }
                made += n; Ok(())
            });
            eqs!(made => 64, res => if err == EIO { Err(err) } else { Ok(()) },
                queue::tvb_chunks(64, true, |_| Err(err)) => Err(err));
        }
    }

    #[test]
    fn test_m5_tvb_initial_size_and_pb_header() {
        let slice = queue::sksm_render_compact_slice(true, false);
        for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
            let lay = queue::SksmRenderLayout::new(cmd::PbLayout::new(true, 24 << 30), pair);
            let g17 = queue::SksmRenderLayout::new(cmd::PbLayout::new(false, 24 << 30), pair);
            let (va, len) = lay.range(queue::RendObj::Tvb);
            let base = queue::SKSM_RENDER_COMPACT_BASE + u64::from(pair) * slice;
            eqs!(lay.tvb_geometry() => (cmd::M5_TVB_BLOCKS, 0x80000, 0x88000),
                lay.tvb_bytes() => cmd::M5_TVB_BLOCKS * 0x80000,
                va => base + 0x01c0_0000,
                len => (cmd::M5_TVB_BLOCKS as u64 - 1) * 0x88000 + 0x80000,
                g17.tvb_geometry() => (cmd::G17P_TVB_BLOCKS, 0x20000, 0x28000));
            checks!(va + len <= base + slice);
            for &(o, n) in &lay.client_ranges() {
                if n != 0 && (o, n) != (va, len) && (base..base + slice).contains(&o) {
                    checks!(o + n <= va || o >= va + len);
                }
            }
        }
        let lay = cmd::PbLayout::new(true, 24 << 30);
        eqs!((lay.slots, lay.slots / 3) => (2475, 825),
            (lay.pages_off, lay.page_bytes) => (0xc000, 0x28000));
        for (ram, slots) in [(16 << 30, 1650), (u64::MAX, 2673), (0, 66)] {
            eqs!(cmd::PbLayout::new(true, ram).slots => slots);
        }
        let (n, mut blocks) = (cmd::M5_TVB_BLOCKS, [0u64; 48]);
        for (i, b) in blocks.iter_mut().take(n).enumerate() {
            *b = 0x10_03c0_0000 + i as u64 * 0x88000;
        }
        let mut pb = wire_buf_fill(lay.bytes(), 0xee);
        pb_graph_enc(&mut pb, lay, 0x10_0203_0000, ok!(blocks.get(..n)));
        let pages = (n * 16) as u32;
        check_words!(rd32, &pb; 0x30 => 0x28000, 0x34 => pages, 0x38 => 2475, 0x3c => n as u32,
            0x54 => pages - 1, 0x58 => 0x80000, 0x7c => 2475 * 16, 0x80 => 825 * 16,
            0x300 => n as u32, 0x304 => n as u32, 0x308 => 0, 0x360 => 1);
        checks!(rd32(&pb, 0x34) < rd32(&pb, 0x80) && rd32(&pb, 0x80) < rd32(&pb, 0x7c),
            rd32(&pb, 0x7c) as usize * 4 <= rd32(&pb, 0x30) as usize);
        for slot in 0..lay.slots {
            let first = if slot < n {
                ((*ok!(blocks.get(slot)) - 0x10_0000_0000) / 0x8000) as u32
            } else { 0 };
            check_words!(rd32, &pb; 0x4000 + slot * 8 => first, 0x4000 + slot * 8 + 4 => 0);
            for p in 0..16usize {
                let w = if slot < n { first + p as u32 } else { 0 };
                eqs!(rd32(&pb, lay.pages_off + (slot * 16 + p) * 4) => w);
            }
        }
        checks!(pb[lay.pages_off + 2475 * 16 * 4..].iter().all(|&b| b == 0),
            pb[0x4000 + 2475 * 8..lay.pages_off].iter().all(|&b| b == 0));
    }

    #[test]
    fn test_m5_idle_growth() {
        const BASE: usize = cmd::M5_TVB_BLOCKS;
        const N: u32 = BASE as u32;
        const LAYOUT: cmd::PbLayout = cmd::PbLayout::new(true, 24 << 30);
        const SLOTS: u32 = LAYOUT.slots as u32;
        for (peak, cur, want) in [
            (128, BASE, None), (129, BASE, Some(25)), (512, BASE, Some(96)), (768, 96, None),
            (769, 96, Some(145)), (u32::MAX, 145, Some(825)), (u32::MAX, 825, None),
        ] { eqs!(LAYOUT.m5_idle_target(peak, cur) => want); }
        for (inv, b, want) in [
            ([N, N, 0, 0], BASE, true), ([N, N, 1, 0], BASE, true),
            ([1, 1, SLOTS + 1 - 96, 0], 96, true), ([1, 1, SLOTS + 1 - N, 0], BASE, true),
            ([N, N - 1, 0, 0], BASE, false), ([N, N, 0, 1], BASE, false),
            ([N, N, SLOTS - 1, 0], BASE, false), ([N, N, SLOTS, 0], BASE, false),
            ([SLOTS, SLOTS, SLOTS - N, 0], BASE, false),
        ] { eqs!(LAYOUT.m5_idle_inventory(inv, b) => want); }
        let mut pb = wire_buf(LAYOUT.bytes());
        let (h, list) = pb.split_at_mut(LAYOUT.pages_off);
        for (blocks, gva, read, n, total) in [
            (0, 0x10_03c0_0000, 2465, BASE, 6), (BASE, 0x10_8200_0000, 2465, 96, 86),
            (96, 0x10_a000_0000, 2465, 825, 815), (0, 0x10_03c0_0000, 0, BASE, N),
        ] {
            let addrs = (0..n - blocks).map(|i| gva + i as u64 * 0x88000);
            let (cur, pages) = LAYOUT.m5_idle_heap(h, blocks, addrs, read,
                |i, p| abi::put_u32(list, i * 4, p));
            abi::put_u32(h, 0x300, cur); eqs!((cur, pages) => (total, n as u32 * 16));
            check_words!(rd32, h; 0x34 => pages, 0x3c => total,
                0x40 => read as u32, 0x54 => pages - 1);
            for i in 0..LAYOUT.slots {
                let first = if i < BASE { 0x780 + i * 17 } else if i >= n { 0 }
                    else if i < 96 { 0x10400 + (i - BASE) * 17 } else { 0x14000 + (i - 96) * 17 };
                eqs!(rd32(h, 0x4000 + (read + i) % LAYOUT.slots * 8) => first as u32);
                if i < LAYOUT.slots / 3 {
                    for p in 0..16 {
                        let w = if i < n { (first + p) as u32 } else { 0 };
                        eqs!(rd32(list, (i * 16 + p) * 4) => w);
                    }
                }
            }
        }
        let (tot, pages) = LAYOUT.m5_idle_heap(h, BASE, [0x10_8200_0000].into_iter(), 1,
            |i, p| abi::put_u32(list, i * 4, p));
        eqs!((tot, pages) => (N + 1, N * 16));
        check_words!(rd32, list; 0 => 0x780 + 17, (BASE - 1) * 16 * 4 => 0x10400);
    }

    #[test]
    fn test_m5_growth_counts_listed_blocks() {
        const BASE: usize = cmd::M5_TVB_BLOCKS;
        let lay = cmd::PbLayout::new(true, 24 << 30);
        let base: [u64; BASE] = core::array::from_fn(|i| 0x10_03c0_0000 + i as u64 * 0x88000);
        /* Firmware took `taken` blocks of the drained heap. Growth accepts that, so the header has
         * to count the blocks in the page list, not the blocks the heap owns. */
        for taken in 0..=BASE as u32 {
            let mut pb = wire_buf(lay.bytes());
            pb_graph_enc(&mut pb, lay, 0x10_0202_0000, &base);
            let (h, list) = pb.split_at_mut(lay.pages_off);
            for (o, v) in [(0x308, taken), (0x360, 0)] { abi::put_u32(h, o, v); }
            checks!(lay.m5_idle_inventory([0x300, 0x304, 0x308, 0x360].map(|o| rd32(h, o)), BASE));
            eqs!(lay.m5_listed_blocks(rd32(h, 0x300), taken) => BASE - taken as usize);
            let added = (0..61usize).map(|i| 0x10_8200_0000 + i as u64 * 0x88000);
            let (_, pages) = lay.m5_idle_heap(h, BASE, added, taken as usize,
                |i, p| abi::put_u32(list, i * 4, p));
            check_words!(rd32, h; 0x34 => pages, 0x54 => pages - 1);
            checks!((0..pages as usize).all(|i| rd32(list, i * 4) != 0));
            eqs!(pages => (BASE as u32 + 61 - taken) * 16,
                rd32(list, (pages as usize - 1) * 4) => 0x10400 + 60 * 17 + 15);
        }
    }

    #[test]
    fn test_m5_growth_leaves_out_older_list() {
        const BASE: usize = cmd::M5_TVB_BLOCKS;
        let lay = cmd::PbLayout::new(true, 24 << 30);
        let base: [u64; BASE] = core::array::from_fn(|i| 0x10_03c0_0000 + i as u64 * 0x88000);
        let mut pb = wire_buf(lay.bytes());
        pb_graph_enc(&mut pb, lay, 0x10_0202_0000, &base);
        let (h, list) = pb.split_at_mut(lay.pages_off);
        /* Before the second growth, firmware took 30 of the 77 blocks. Growth adds only 19, so the
         * new page list is shorter than the older one and doesn't overwrite its last entries. */
        for (blocks, gva, added, taken) in
            [(BASE, 0x10_8200_0000, 61, 0), (77, 0x10_a000_0000u64, 19usize, 30u32)] {
            for (o, v) in [(0x308, taken), (0x360, 0)] { abi::put_u32(h, o, v); }
            checks!(lay.m5_idle_inventory([0x300, 0x304, 0x308, 0x360].map(|o| rd32(h, o)), blocks));
            let new = (0..added).map(|i| gva + i as u64 * 0x88000);
            let (total, pages) = lay.m5_idle_heap(h, blocks, new, taken as usize,
                |i, p| abi::put_u32(list, i * 4, p));
            for o in [0x300, 0x304] { abi::put_u32(h, o, total); }
            /* The blocks are in address order, so a page that is listed twice breaks the order. */
            checks!((1..rd32(h, 0x34) as usize).all(|i| rd32(list, i * 4) > rd32(list, i * 4 - 4)));
            eqs!(pages => (blocks + added) as u32 * 16 - taken * 16);
        }
        checks!(rd32(list, 66 * 16 * 4) != 0);
    }

    #[test]
    fn test_pb_page_list_reseed() {
        for is_m5 in [false, true] {
            let lay = cmd::PbLayout::new(is_m5, 24 << 30);
            let (n, stride) = if is_m5 {
                (cmd::M5_TVB_BLOCKS, 0x88000u64)
            } else {
                (cmd::G17P_TVB_BLOCKS, 0x28000)
            };
            let mut blocks = [0u64; 48];
            for (i, b) in blocks.iter_mut().take(n).enumerate() {
                *b = 0x10_02e0_0000 + i as u64 * stride;
            }
            let blks = ok!(blocks.get(..n));
            let (mut fresh, mut graph) = (wire_buf(lay.bytes()), wire_buf(lay.bytes()));
            pb_graph_enc(&mut fresh, lay, 0x10_0202_0000, blks);
            graph.copy_from_slice(&fresh);
            ok!(graph.get_mut(lay.pages_off..lay.pages_off + lay.page_bytes)).fill(0xee);
            ok!(cmd::encode_sksm_pb_shrink(&mut graph, lay, blks)); checks!(graph[..] == fresh[..]);
            graph.fill(0xee); pb_graph_enc(&mut graph, lay, 0x10_0202_0000, blks);
            checks!(graph[..] == fresh[..]);
        }
    }

    #[test]
    fn test_freelist_reencode_matches_fresh() {
        for is_r in [false, true] {
            let (mut f, mut u) = (([0u8; 0x80], [0u8; 0x40]), ([0xeeu8; 0x80], [0xeeu8; 0x40]));
            for (c, st) in [(&mut f.0, &mut f.1), (&mut u.0, &mut u.1)] {
                cmd::encode_sksm_freelist_g17p(c, st, 130, 0x70_6010_0000, 0x70_6030_0000,
                    0xffff_fe00_0030_0000, 48, is_r);
            }
            checks!(f.0 == u.0 && f.1 == u.1);
            eqs!(rd32(&f.0, 0x60) => if is_r { 3 } else { 2 }, f.1 => [0u8; 0x40]);
            let (mut fm5, mut um5) = ([0u8; 0x100], [0xeeu8; 0x100]);
            for c in [&mut fm5, &mut um5] {
                cmd::encode_sksm_freelist_m5(c, 130, 0x12_0010_0000, 0x12_0011_0000,
                    0xffff_fe00_0030_0000, 16, 2048, 0x80_0000, 0x4000, is_r);
            }
            checks!(fm5 == um5);
        }
    }

    #[test]
    fn test_m5_pool_owner_change_matches_create() {
        let state_va = 0xffff_fe00_0030_0000u64;
        for board in [&chip::M5_J714, &chip::M5_J716C] {
            let dir = board.dir_entries() as usize;
            for is_render in [true, false] {
                let (gva, slot, blocks) = if is_render {
                    (queue::M5_RENDER_POOL_ARENA.start, 131, 18)
                } else { (0x84_0000_0000, 32, resources::DEFAULT_POOL_BLOCKS) };
                let lay = queue::SksmPoolLayout::m5_with_blocks(board, is_render, gva, blocks);
                eqs!(lay.blk_bytes => board.block_bytes(), (dir * 8) % chip::PAGE_SIZE => 0,
                    lay.table_bytes => dir * 8 + chip::PAGE_SIZE);
                let (fl, first, pages) = (gva + (dir * 8) as u64, gva + lay.table_bytes as u64,
                    lay.blocks * (lay.blk_bytes >> 12));
                let (mut c_ctrl, mut c_row) = ([0u8; 0x100], [0u8; 0x40]);
                lay.encode_m5_freelist(slot, state_va, [0; 8], &mut c_ctrl, &mut c_row);
                for p in [0, 1, pages - 1] {
                    eqs!(lay.table_qword(p) => first + p as u64 * 0x1000);
                }
                for b in 0..lay.blocks {
                    eqs!(lay.table_qword(dir + b) => first + (b * lay.blk_bytes) as u64);
                }
                eqs!(lay.table_qword(pages) => 0, lay.table_qword(dir + lay.blocks) => 0);
                check_words!(rd64, &c_ctrl; 0x14 => gva, 0x30 => fl, 0x6c => state_va);
                check_words!(rd32, &c_ctrl; 0x1c => dir as u32, 0x24 => pages as u32,
                    0x38 => lay.blocks as u32, 0x40 => (lay.blk_bytes >> 12) as u32,
                    0x80 => if is_render { 4 } else { 1 });
                check_words!(rd64, &c_row; 0x00 => gva >> 7, 0x08 => (pages as u64) << 32,
                    0x10 => pages as u64 | ((dir as u64) << 32),
                    0x20 => (fl >> 6) | (((lay.blk_bytes as u64) >> 12) << 44),
                    0x28 => lay.blocks as u64, 0x38 => lay.blocks as u64);
                let (mut u_ctrl, mut u_row) = ([0xeeu8; 0x100], [0xeeu8; 0x40]);
                let sub = 0x1234_5678u64;
                lay.encode_m5_freelist(slot, state_va, sub.to_le_bytes(), &mut u_ctrl, &mut u_row);
                checks!(u_row == c_row,
                    u_ctrl[..0x74] == c_ctrl[..0x74], u_ctrl[0x7c..] == c_ctrl[0x7c..]);
                eqs!(rd64(&u_ctrl, 0x74) => sub);
            }
        }
        let m5_r = queue::SksmRenderLayout::new(cmd::PbLayout::new(true, 24 << 30), 2);
        let g17_r = queue::SksmRenderLayout::new(cmd::PbLayout::new(false, 24 << 30), 2);
        eqs!(m5_r.range(queue::RendObj::Pool) => (0, 0));
        checks!(g17_r.range(queue::RendObj::Pool).1 != 0);
    }

    #[test]
    fn test_classic_allocators_reencode_matches_fresh() {
        let mut fresh = wire_buf(chip::PAGE_SIZE);
        let mut used = wire_buf_fill(chip::PAGE_SIZE, 0xee);
        for d in [&mut fresh, &mut used] {
            vm::Vm::encode_classic_uma_manager(d, 0xffff_fe00_0040_0000, 35, 0xffff_fe00_0041_0000);
        }
        checks!(fresh[..] == used[..], ok!(fresh.get(0x98..)).iter().all(|&b| b == 0));
        check_words!(rd32, &fresh; 0x08 => 35, 0x1c => 16384, 0x24 => 8192, 0x2c => 8192);
        ok!(fresh.resize(0x8000, 0, GFP_KERNEL)); ok!(used.resize(0x8000, 0xee, GFP_KERNEL));
        vm::Vm::encode_classic_pb_block_list(&mut fresh);
        vm::Vm::encode_classic_pb_block_list(&mut used);
        checks!(fresh[..] == used[..]);
    }

    #[test]
    fn test_classic_reinit_idle_wait() {
        use kernel::time::{Instant, Monotonic};
        let s = Instant::<Monotonic>::now(); vm::Vm::wait_classic_reinit_idle(None);
        checks!(s.elapsed() < vm::CLASSIC_REINIT_IDLE);
        let idle = Instant::<Monotonic>::now(); vm::Vm::wait_classic_reinit_idle(Some(idle));
        checks!(idle.elapsed() >= vm::CLASSIC_REINIT_IDLE);
        let a = Instant::<Monotonic>::now(); vm::Vm::wait_classic_reinit_idle(Some(idle));
        checks!(a.elapsed() < vm::CLASSIC_REINIT_IDLE);
    }

    #[test]
    fn test_classic_quarantine_reclaim() {
        let before_wrap = 0xffff_ff00;
        let fs_done = fw::classic_stamp_done(before_wrap, Some(0));
        checks!(fw::classic_stamp_done(before_wrap, None),
            !fs_done, fw::classic_stamp_done(0, Some(0)),
            fw::classic_stamp_done(0, Some(before_wrap)),
            !fw::classic_stamp_done(0, Some(0x100)),
            !fw::classic_pipe_reclaimable(true, fs_done, 5, 5),
            fw::classic_pipe_reclaimable(true, fs_done, 5, 6));
        checks!(fw::classic_pipe_reclaimable(true, false, 4, 5),
            !fw::classic_pipe_reclaimable(false, false, 4, 5),
            !fw::classic_pipe_reclaimable(true, false, 5, 5),
            fw::classic_pipe_reclaimable(true, true, 5, 5),
            fw::classic_pipe_reclaimable(true, false, 5, 6),
            !fw::classic_pipe_reclaimable(false, true, 5, 6));
    }

    #[test]
    fn test_sksm_kill_hold() {
        use fw::{sksm_kill_now as kill, KillNow::{Beside as B, Hold as H, Now as N}};
        const MS: u64 = 1_000_000;
        let (t, f) = (true, false);
        for (m5, fail, comp, rend, stal, held, tok, press, want) in [
            (f, f, t, f, f, 0, t, f, H), (f, f, t, f, f, 30_000 * MS, t, t, H),
            (f, f, f, t, f, 0, t, f, H), (f, f, f, f, f, 0, t, f, N),
            (f, f, t, t, t, 0, f, f, N), (f, t, f, t, f, 0, f, f, N),
            (f, t, t, f, f, 4_999 * MS, t, f, H), (f, t, t, f, f, 5_000 * MS, t, f, B),
            (f, t, t, f, f, 0, t, t, B), (f, t, t, f, f, 5_000 * MS, f, t, H),
            (t, t, t, t, f, 0, f, f, N), (t, f, t, t, f, 25_999 * MS, t, t, H),
            (t, f, t, t, f, 26_000 * MS, f, f, N),
        ] { eqs!(kill(m5, fail, comp, rend, stal, held, tok, press) => want); }
        let ledger = ok!(kernel::sync::Arc::new(gem::Ledger::new(800, 400), GFP_KERNEL));
        let first = gem::MemReservation::kernel(&ledger, 700); checks!(!ledger.pressed());
        let second = gem::MemReservation::kernel(&ledger, 1); checks!(ledger.pressed());
        drop(second); checks!(!ledger.pressed());
        drop(first); checks!(!gem::Ledger::new(0, 0).pressed());
    }

    extern "C" fn sksm_noop_cb(_: *mut core::ffi::c_void) {}

    fn sksm_fence_err(f: &kernel::dma_fence::Fence) -> i32 {
        use kernel::dma_fence::RawDmaFence;
        // SAFETY: `f` is live and `error` is read after it signalled.
        unsafe { (*f.raw()).error }
    }

    fn sksm_fw_src(f: &kernel::dma_fence::Fence) -> Option<fence::FwSource> {
        use kernel::dma_fence::RawDmaFence;
        // SAFETY: `f` holds a live reference.
        unsafe { fence::fw_source(f.raw()) }
    }

    fn g17p_push_r(s: &fence::StampSlot, p: &[u64; 2]) -> Option<(kernel::dma_fence::Fence, u64)> {
        Value::value(s.push_full(
            &mut Value::value(s.prepare(false))?, None, fence::FwTimes::G17pRender(p.as_ptr()),
        ))
    }

    fn g17p_push_c(s: &fence::StampSlot, p: &[u64; 2]) -> Option<(kernel::dma_fence::Fence, u64)> {
        let (f, st) = Value::value(s.push_full(
            &mut Value::value(s.prepare(true))?, None, fence::FwTimes::G17pCompute([0; 2]),
        ))?;
        s.set_ticks(st, p.as_ptr());
        Some((f, st))
    }

    fn g17p_decide(
        s: &fence::StampSlot, out: &mut KVec<fence::SetMember>,
    ) -> fence::ReplayDecision {
        out.clear();
        s.restart_set(out);
        fence::decide_replay(out.iter().map(|m| m.group))
    }

    fn g17p_vec<T>(n: usize) -> KVec<T> {
        let mut v = KVec::new();
        ok!(v.reserve(n, GFP_KERNEL));
        v
    }

    fn qos_row(t: &[u8], q: usize) -> [u8; 2] { ok!(ok!(t.get(q * 8..q * 8 + 2)).try_into()) }

    fn make_fw_src(
        qid: u32, ts: u64, render: bool, vm: u32, gen: u64, has_host_ts: bool,
    ) -> fence::FwSource {
        fence::FwSource { qid, ts, render, vm, gen, has_host_ts }
    }

    macro_rules! worker_slot {
        ($q:expr, $w:expr) => {{ let s = stamp_slot!($q); s.set_replay_worker($w.as_raw()); s }};
    }

    #[test] fn test_sksm_watchdog_replay_keeps_account() {
        use fw::{sksm_head_watch as watch, sksm_renewal as renew, HeadWatch, Renewal};
        use kernel::dma_fence::RawDmaFence;
        const MS: u64 = 1_000_000;
        const POLL: u64 = 2000 * MS;
        let base = 1_000 * MS;
        let at = |ms: u64| base + ms * MS;
        let run = |h: &mut HeadWatch, until: u64| -> Option<u64> {
            loop {
                let now = h.next_expiry;
                if now > at(until) { return None; }
                if renew(h, (now - h.origin) / MS, 2000, false, true, None).is_none() {
                    return Some((now - base) / MS);
                }
                h.next_expiry = now + POLL;
            }
        };
        let mut head = watch(at(2000), None, POLL);
        eqs!(fw::restart_blamed_qid(0x29) => 41, run(&mut head, 29_000) => None, head.shared => 13);
        let acc = head.account();
        let worker = ok!(shim::Backlog::new(sksm_noop_cb, core::ptr::null_mut()));
        let (slot, unrun) = (worker_slot!(45, worker), [0u64; 2]);
        let (hang, s1) = ok!(g17p_push_c(&slot, &unrun));
        slot.set_head_watch(acc);
        eqs!(acc.origin => at(2000), slot.mark_g17p_restart(false) => (0, 1),
            slot.retire_hardirq(s1, 1) => 0);
        let mut parked: KVec<fence::Parked> = g17p_vec(fence::STAMP_RING_SIZE);
        slot.take_set(&mut parked);
        let p = ok!(parked.first());
        eqs!(p.fence.raw() => hang.raw(), p.watch => Some(acc));
        let mut prep = slot.prepare_replay(&p.fence, true, p.replays + 1, p.watch);
        ok!(slot.push_full(&mut prep, None, fence::FwTimes::G17pCompute([0; 2])));
        eqs!(slot.take_head_carry() => Some(acc), slot.take_head_carry() => None);
        let mut kept = watch(at(29_611), Some(acc), POLL);
        let (mut first, mut fresh, new) =
            (kept, watch(at(29_611), None, POLL), watch(at(40_000), None, POLL));
        eqs!(renew(&mut first, 31_611 - 2000, 2000, false, true, None) => Some(Renewal::Replayed),
            run(&mut kept, 60_000) => Some(35_611), kept.shared => 14,
            run(&mut fresh, 60_000) => Some(59_611));
        checks!(new.origin == at(40_000) && !new.replayed && new.shared == 0);
        slot.set_replay_worker(core::ptr::null_mut()); slot.abort_all(ENODATA);
    }

    #[test] fn test_sksm_watchdog_rules() {
        use fw::{sksm_allowance_ms as allow, sksm_renewal, HeadWatch};
        let r = |h: &mut HeadWatch, at, a, l, s, b| sksm_renewal(h, at, a, l, s, b).is_some();
        eqs!(allow(0) => 2000, allow(500) => 2000,
            allow(20_000) => 20_000, allow(u32::MAX) => 30_000);
        let (mut h1, mut h2, mut h3, mut h4) = (
            HeadWatch::default(), HeadWatch::default(), HeadWatch::default(), HeadWatch::default(),
        );
        checks!(!r(&mut h1, 2000, 2000, false, false, None),
            r(&mut h2, 2000, 10_000, false, false, None),
            r(&mut h2, 8000, 10_000, false, false, None));
        eqs!(h2.shared => 2);
        checks!(!r(&mut h2, 10_000, 10_000, false, false, None));
        for _ in 0..14 { checks!(r(&mut h3, 4000, 2000, false, true, None)); }
        checks!(!r(&mut h3, 30_000, 2000, false, true, None));
        for _ in 0..23 { checks!(r(&mut h4, 4000, 2000, false, false, Some(true))); }
        eqs!((h4.excused, h4.deferrals) => (15, 8));
        checks!(r(&mut h4, 60_000, 2000, false, false, Some(false)));
    }

    #[test] fn test_g17p_progress_rule_j700_row() {
        use fw::{g17p_progress_verdict as verdict, Progress};
        let (inn, hang, both) = (stamp_slot!(1), stamp_slot!(3), (1u64 << 5) | (1u64 << 6));
        let (inn3, hang3) = ([7_093_672_330u64, 0], [7_093_793_734u64, 0]);
        let ((_, si1), (_, sh1)) = (ok!(g17p_push_r(&inn, &inn3)), ok!(g17p_push_r(&hang, &hang3)));
        eqs!(
            inn.running_start() => Some(7_093_672_330), hang.running_start() => Some(7_093_793_734),
            verdict([
                (5, 7_093_672_330, inn.running_before(2), inn.vm_failed()),
                (6, 7_093_793_734, hang.running_before(2), hang.vm_failed()),
            ]) => Some(Progress { suspects: both, guilty: 0, failed: 0 }),
        );
        inn.note_running(2); hang.note_running(2);
        eqs!(inn.mark_g17p_restart(false) => (1, 0), hang.mark_g17p_restart(false) => (1, 0),
            inn.retire_hardirq(si1, 1) => 1, hang.retire_hardirq(sh1, 1) => 1);
        checks!(inn.running_before(3) && hang.running_before(3));
        let (frame, inn4, hang4) = ([100u64, 200], [7_096_786_816u64, 0], [7_096_782_320u64, 0]);
        let (_, si2) = ok!(g17p_push_r(&inn, &frame));
        eqs!(inn.retire_hardirq(si2, 1) => 1);
        checks!(!inn.running_before(3));
        let _ = (ok!(g17p_push_r(&inn, &inn4)), ok!(g17p_push_r(&hang, &hang4)));
        eqs!(verdict([
            (5, 7_096_786_816, inn.running_before(3), inn.vm_failed()),
            (6, 7_096_782_320, hang.running_before(3), hang.vm_failed()),
        ]) => Some(Progress { suspects: both, guilty: 1u64 << 6, failed: 0 }), verdict([]) => None);
    }

    #[test] fn test_g17p_progress_rule_slow_innocent() {
        use fw::{g17p_progress_verdict as verdict, Progress};
        let (slot, first, second) = (stamp_slot!(1), [7_093_672_330u64, 0], [7_096_786_816u64, 0]);
        let (_, s1) = ok!(g17p_push_r(&slot, &first));
        checks!(!slot.running_before(7));
        slot.note_running(7);
        eqs!(slot.mark_g17p_restart(false) => (1, 0), slot.retire_hardirq(s1, 1) => 1);
        let (_, s2) = ok!(g17p_push_r(&slot, &second));
        checks!(slot.running_before(8), !slot.running_before(9));
        eqs!(verdict([(5, 7_096_786_816, slot.running_before(8), false)])
            => Some(Progress { suspects: 1u64 << 5, guilty: 1u64 << 5, failed: 0 }));
        slot.note_running(8);
        eqs!(slot.mark_g17p_restart(false) => (1, 0), slot.retire_hardirq(s2, 1) => 1);
        checks!(!slot.running_before(10), !slot.vm_failed());
        eqs!(verdict([(5, 7_093_672_330, true, false), (6, 7_096_786_816, false, true)]) => Some(
            Progress { suspects: (1u64 << 5) | (1u64 << 6), guilty: 1u64 << 6, failed: 1u64 << 6 }
        ));
    }

    #[test] fn test_g17p_progress_rule_shared_starved() {
        use fw::{g17p_progress_verdict as verdict, progress_verdict, Progress};
        let (inn, hang, both) = (stamp_slot!(1), stamp_slot!(3), (1u64 << 5) | (1u64 << 6));
        let (inn3, hang3) = ([7_954_544_260u64, 0], [7_954_616_411u64, 0]);
        let ((_, si1), (_, sh1)) = (ok!(g17p_push_r(&inn, &inn3)), ok!(g17p_push_r(&hang, &hang3)));
        eqs!(verdict([
            (5, 7_954_544_260, inn.running_before(2), inn.vm_failed()),
            (6, 7_954_616_411, hang.running_before(2), hang.vm_failed()),
        ]) => Some(Progress { suspects: both, guilty: 0, failed: 0 }));
        inn.note_running(2); hang.note_running(2);
        eqs!(inn.mark_g17p_restart(false) => (1, 0), hang.mark_g17p_restart(false) => (1, 0),
            inn.retire_hardirq(si1, 1) => 1, hang.retire_hardirq(sh1, 1) => 1);
        let (inn4, hang4) = ([7_957_654_729u64, 0], [7_957_653_557u64, 0]);
        let _ = (ok!(g17p_push_r(&inn, &inn4)), ok!(g17p_push_r(&hang, &hang4)));
        checks!(inn.running_before(3) && hang.running_before(3));
        eqs!(
            progress_verdict([(5, true, false), (6, true, false)]).map(|p| p.guilty) => Some(both),
            verdict([
                (5, 7_957_654_729, inn.running_before(3), inn.vm_failed()),
                (6, 7_957_653_557, hang.running_before(3), hang.vm_failed()),
            ]) => Some(Progress { suspects: both, guilty: 1u64 << 6, failed: 0 }),
            verdict([(6, 7_911_553_213, true, false)]).map(|p| p.guilty) => Some(1u64 << 6),
            verdict([(5, 7_957_653_557, true, false), (6, 7_957_654_729, true, false)])
                .map(|p| p.guilty) => Some(1u64 << 5),
        );
    }

    #[test] fn test_g17p_collateral_mark() {
        let slot = stamp_slot!(10);
        checks!(!slot.collateral_before());
        let _ = ok!(slot.push(false));
        slot.note_collateral(); checks!(slot.collateral_before());
        slot.abort_all(ECANCELED); checks!(slot.collateral_before());
        let (_, stamp) = ok!(slot.push(false));
        eqs!(slot.retire_hardirq(stamp, 1) => 1);
        checks!(!slot.collateral_before(), slot.running_start().is_none(),
            slot.g17p_front().is_none());
    }

    #[test] fn test_sksm_qos_busy_intervals() {
        use qos::{QosOwner, SksmQos};
        let (qos, mut table) = (ok!(kernel::sync::Arc::pin_init(SksmQos::new(), GFP_KERNEL)),
            kbuf!(0x1000));
        qos.set_table(table.as_mut_ptr());
        let (slot, compute) = (stamp_slot!(40), [QosOwner { qid: 40, qos: 40, dm: 2 }]);
        let pub_q = |o: &[QosOwner]| -> u64 {
            let (_, s) = ok!(slot.push(true));
            checks!(qos.publish(o, 0x1234_0000, 3, 0x2000), slot.set_qos(s, &qos, o));
            s
        };
        let s1 = pub_q(&compute);
        eqs!(qos_row(&table, 40) => [40, 3]);
        check_words!(rd64, &table; 0x800 + 40 * 8 => 0x1234_0000, 0xe00 => 1, 0xe30 => 1);
        ok!(table.get_mut(0xe18..0xe20)).fill(0);
        let s2 = pub_q(&compute);
        check_words!(rd64, &table; 0xe00 => 1, 0xe18 => 0, 0xe30 => 2);
        eqs!(slot.retire_hardirq(s1, 1) => 1, qos_row(&table, 40) => [40, 3],
            slot.retire_hardirq(s2, 1) => 1, qos_row(&table, 40) => [0xff, 0]);
        let s3 = pub_q(&compute);
        eqs!(rd64(&table, 0xe00) => 2); checks!(slot.rollback(s3, ECANCELED));
        eqs!(qos_row(&table, 40) => [0xff, 0]);
        let render = [QosOwner { qid: 41, qos: 42, dm: 1 }, QosOwner { qid: 42, qos: 42, dm: 0 }];
        checks!(qos.publish(&render, 0x5678_0000, 3, 0x2000),
            !qos.publish(&[compute[0], compute[0]], 0x1234_0000, 3, 0x2000));
        eqs!(rd64(&table, 0xe00) => 4, rd64(&table, 0x600 + 42 * 4) & 0xffff_ffff => 2);
        qos.forget(42); eqs!(rd64(&table, 0x800 + 42 * 8) => 0x5678_0000);
        qos.complete(&render);
        eqs!(qos_row(&table, 41) => [0xff, 0], qos_row(&table, 42) => [0xff, 0],
            rd64(&table, 0x800 + 42 * 8) => 0);
        qos.forget(40); eqs!(rd64(&table, 0x800 + 40 * 8) => 0);
    }

    #[test] fn test_watchdog_keeps_qos_until_retirement() {
        use qos::{QosOwner, SksmQos};
        let (qos, mut table) = (ok!(kernel::sync::Arc::pin_init(SksmQos::new(), GFP_KERNEL)),
            kbuf!(0x1000));
        qos.set_table(table.as_mut_ptr());
        let (compute, slot) = ([QosOwner { qid: 32, qos: 33, dm: 2 }], stamp_slot!(32));
        let pub_q = |s: &fence::StampSlot| -> Option<(kernel::dma_fence::Fence, u64)> {
            let (f, st) = ok!(s.push(true));
            checks!(qos.publish(&compute, 0x1234_0000, 3, 0x2000), s.set_qos(st, &qos, &compute));
            Some((f, st))
        };
        let ((f1, s1), (f2, s2)) = (ok!(pub_q(&slot)), ok!(pub_q(&slot)));
        slot.time_out_all(ETIMEDOUT);
        eqs!(slot.in_flight() => 0, sksm_fence_err(&f1) => ETIMEDOUT.to_errno(),
            sksm_fence_err(&f2) => ETIMEDOUT.to_errno(), qos_row(&table, 32) => [33, 3]);
        qos.forget(33);
        eqs!(rd64(&table, 0x800 + 33 * 8) => 0x1234_0000,
            slot.retire_hardirq(s1, 1) => 0, qos_row(&table, 32) => [33, 3],
            slot.retire_hardirq(s2, 1) => 0, qos_row(&table, 32) => [0xff, 0],
            rd64(&table, 0x800 + 33 * 8) => 0);
        let (f3, _) = ok!(pub_q(&slot));
        slot.time_out_all(ETIMEDOUT); eqs!(qos_row(&table, 32) => [33, 3]);
        drop((f1, f2, f3, slot)); eqs!(qos_row(&table, 32) => [0xff, 0]);
        let slot = stamp_slot!(32);
        let (f4, _) = ok!(pub_q(&slot));
        slot.abort_all(ECANCELED);
        eqs!(sksm_fence_err(&f4) => ECANCELED.to_errno(), qos_row(&table, 32) => [0xff, 0]);
    }

    #[test] fn test_sksm_qos_ids() {
        let qos = ok!(kernel::sync::Arc::pin_init(qos::SksmQos::new(), GFP_KERNEL));
        eqs!(qos.acquire_id(0) => Some(2), qos.acquire_id(0) => Some(3));
        qos.release_id(2, 0);
        eqs!(qos.acquire_id(0) => Some(4));
        let mut held = 2;
        while qos.acquire_id(0).is_some() { held += 1; }
        eqs!(held => 126);
        for (id, f) in [(10, 0), (11, 20), (12, 0)] { qos.release_id(id, f); }
        eqs!(qos.acquire_id(5) => Some(10), qos.acquire_id(5) => Some(12),
            qos.acquire_id(5) => Some(11), qos.acquire_id(5) => None);
    }

    #[test] fn test_context_binding_keeps_bound_context() {
        let mut b = queue::ContextBinding::new(1u32);
        eqs!(b.rebind(2) => None, *b => 2, b.rebind(3) => Some(2), b.consumed() => Some(1),
            b.consumed() => None, b.rebind(4) => None, b.consumed() => Some(3));
    }

    #[test] fn test_g17p_restart_marks() {
        use fence::G17pFront;
        let slot = stamp_slot!(11);
        let (done, hung, unrun, mut later) = ([100u64, 200], [300u64, 0], [0u64; 2], [0u64; 2]);
        let ((f1, s1), (f2, _)) = (ok!(g17p_push_r(&slot, &done)), ok!(g17p_push_r(&slot, &hung)));
        let (f3, _) = ok!(g17p_push_r(&slot, &later));
        let (f4, s4) = ok!(g17p_push_r(&slot, &unrun));
        eqs!(slot.running_start() => Some(300), slot.g17p_front() => Some(G17pFront::Started));
        slot.note_collateral();
        eqs!(slot.mark_g17p_restart(false) => (1, 2), slot.running_start() => None,
            slot.g17p_front() => Some(G17pFront::Unstarted), slot.retire_hardirq(s1, 1) => 2,
            (sksm_fence_err(&f1), sksm_fence_err(&f2)) => (0, ECANCELED.to_errno()));
        checks!(!slot.collateral_before());
        slot.note_collateral(); later = [400, 500]; core::hint::black_box(&later);
        eqs!(slot.retire_hardirq(s4, 1) => 2,
            (sksm_fence_err(&f3), sksm_fence_err(&f4)) => (0, ENODATA.to_errno()));
        checks!(!slot.collateral_before());
        let (f5, _) = ok!(g17p_push_r(&slot, &hung));
        slot.note_collateral(); eqs!(slot.mark_g17p_restart(false) => (1, 0));
        slot.retire_hardirq(s4, 1);
        eqs!(sksm_fence_err(&f5) => ECANCELED.to_errno()); checks!(slot.collateral_before());
        let (f6, _) = ok!(g17p_push_r(&slot, &unrun));
        eqs!(slot.mark_g17p_restart(true) => (1, 0));
        slot.retire_hardirq(s4, 1);
        eqs!(sksm_fence_err(&f6) => EIO.to_errno(), slot.in_flight() => 0);
    }

    #[test] fn test_g17p_replay_decide() {
        use fence::{decide_replay as decide, ReplayDecision as D, ReplayGroup as G};
        const OK: G = G {
            innocent: true, abandoned: true, exhausted: false, ran: false, lost: false,
        };
        const RAN: G = G { abandoned: false, ran: true, ..OK };
        const LOST: G = G { abandoned: false, lost: true, ..OK };
        const GUILTY: G = G { innocent: false, ..OK };
        const LIVE: G = G { abandoned: false, ..OK };
        const EXH: G = G { exhausted: true, ..OK };
        for (set, exp) in [
            (&[OK][..], D::Replay), (&[OK, OK, OK], D::Replay), (&[], D::Refuse),
            (&[GUILTY], D::Refuse), (&[OK, GUILTY], D::Refuse), (&[OK, LIVE], D::Wait),
            (&[LIVE, GUILTY], D::Wait), (&[OK, EXH], D::Refuse), (&[EXH, OK], D::Replay),
            (&[EXH, EXH], D::Replay), (&[OK, OK, RAN, RAN], D::Fail), (&[OK, RAN, OK], D::Fail),
            (&[EXH, RAN], D::Fail), (&[RAN], D::Wait), (&[RAN, OK], D::Wait),
            (&[OK, LOST], D::Fail), (&[LOST, OK], D::Fail), (&[OK, RAN, LIVE], D::Wait),
            (&[OK, RAN, GUILTY], D::Refuse),
        ] { eqs!(decide(set.iter().copied()) => exp); }
        let mut seen = 0;
        eqs!(decide([LIVE, OK, OK].into_iter().inspect(|_| seen += 1)) => D::Wait, seen => 1);
    }

    #[test] fn test_g17p_restart_group() {
        use fence::{restart_group as group, ReplayGroup as G, RestartRecord as R};
        const T: bool = true;
        const F: bool = false;
        let ran = G { innocent: T, ran: T, ..G::default() };
        let ab = G { innocent: T, abandoned: T, ..G::default() };
        let lost = G { innocent: T, lost: T, ..G::default() };
        let live = G { innocent: T, ..G::default() };
        let g = G { innocent: F, ..G::default() };
        let exh = G { exhausted: T, ..ab };
        for (r, ret, kept, fail, rep, exp) in [
            (R::Render([100, 200]), T, T, F, 0, ran), (R::Render([0, 0]), T, T, F, 0, ab),
            (R::Render([7_093_672_330, 0]), T, T, F, 0, lost),
            (R::Render([0, 0]), T, F, F, 0, lost), (R::Render([0, 0]), F, T, F, 0, live),
            (R::Render([0, 0]), T, T, T, 0, g), (R::Compute([10, 20]), T, T, F, 0, ran),
            (R::Compute([5, 5]), T, T, F, 0, ab), (R::Compute([0, 0]), T, T, F, 0, ab),
            (R::Compute([5, 6]), T, T, F, 0, lost), (R::Compute([10, 0]), T, T, F, 0, lost),
            (R::None, T, T, F, 0, lost), (R::Render([0, 0]), T, T, F, fence::MAX_REPLAYS, exh),
        ] { eqs!(group(r, ret, kept, fail, rep) => exp); }
        checks!(!group(R::Render([0, 0]), T, T, F, fence::MAX_REPLAYS - 1).exhausted);
    }

    #[test] fn test_g17p_restart_engines_apart() {
        use fence::{decide_replay, ReplayDecision as D};
        use kernel::dma_fence::RawDmaFence;
        let worker = ok!(shim::Backlog::new(sksm_noop_cb, core::ptr::null_mut()));
        let (mut members, unrun) = (g17p_vec(fence::STAMP_RING_SIZE), [0u64; 2]);
        let (rend, comp) = (worker_slot!(1, worker), worker_slot!(33, worker));
        let ((r1, s1), mut c1_words) = (ok!(g17p_push_r(&rend, &unrun)), [0u64; 2]);
        let (c1, cs1) = ok!(g17p_push_c(&comp, &c1_words));
        comp.set_kick(cs1, 0x301); rend.note_firmware_consumer(&r1); comp.set_producer(cs1, &r1);
        eqs!(rend.mark_g17p_restart(false) => (0, 1), comp.mark_g17p_restart(false) => (0, 1),
            rend.retire_hardirq(s1, 1) => 0);
        c1_words = [10, 20]; core::hint::black_box(&c1_words);
        comp.note_compute_record(0x301, 10, 20);
        eqs!(comp.retire_hardirq(cs1, 1) => 0, g17p_decide(&rend, &mut members) => D::Fail);
        checks!(ok!(members.first()).group.lost); rend.abort_all(ENODATA);
        eqs!(sksm_fence_err(&r1) => ENODATA.to_errno(),
            g17p_decide(&comp, &mut members) => D::Wait);
        checks!(ok!(members.first()).group.ran); comp.release_kept(ok!(members.first()).published);
        checks!(shim::fence_is_signaled(c1.raw()));
        eqs!(sksm_fence_err(&c1) => ECANCELED.to_errno());
        let (rend, comp) = (worker_slot!(3, worker), worker_slot!(34, worker));
        let ((r2, s2), mut c2_words) = (ok!(g17p_push_r(&rend, &unrun)), [0u64; 2]);
        let (c2, cs2) = ok!(g17p_push_c(&comp, &c2_words)); comp.set_kick(cs2, 0x302);
        let (r3, s3) = ok!(g17p_push_r(&rend, &unrun));
        eqs!(rend.mark_g17p_restart(false) => (0, 2), comp.mark_g17p_restart(false) => (0, 1),
            rend.retire_hardirq(s2, 1) => 0, rend.retire_hardirq(s3, 1) => 0);
        c2_words = [30, 40]; core::hint::black_box(&c2_words);
        comp.note_compute_record(0x302, 30, 40); eqs!(comp.retire_hardirq(cs2, 1) => 0);
        let mut joint = g17p_vec(2 * fence::STAMP_RING_SIZE);
        rend.restart_set(&mut joint); comp.restart_set(&mut joint);
        joint.sort_unstable_by_key(|m| m.published);
        eqs!(decide_replay(joint.iter().map(|m| m.group)) => D::Fail,
            g17p_decide(&rend, &mut members) => D::Replay,
            g17p_decide(&comp, &mut members) => D::Wait);
        comp.release_kept(ok!(members.first()).published); eqs!(sksm_fence_err(&c2) => 0);
        checks!(!shim::fence_is_signaled(r2.raw()) && !shim::fence_is_signaled(r3.raw()));
        rend.abort_all(ENODATA);
    }

    #[test] fn test_g17p_restart_hold_and_replay() {
        use fence::{FwTimes, Parked, ReplayDecision as D};
        use kernel::dma_fence::RawDmaFence;
        let worker = ok!(shim::Backlog::new(sksm_noop_cb, core::ptr::null_mut()));
        let slot = worker_slot!(1, worker);
        let sig = |f: &kernel::dma_fence::Fence| shim::fence_is_signaled(f.raw());
        let (mut members, mut parked) =
            (g17p_vec(fence::STAMP_RING_SIZE), g17p_vec::<Parked>(fence::STAMP_RING_SIZE));
        let (unrun, mut first) = ([0u64; 2], [0u64; 2]);
        let replay = |p: &Parked, rep, buf: &[u64; 2]| {
            let mut pr = slot.prepare_replay(&p.fence, false, rep, p.watch);
            Value::value(slot.push_full(&mut pr, None, FwTimes::G17pRender(buf.as_ptr())))
        };
        let (f1, _) = ok!(g17p_push_r(&slot, &first));
        let (f2, s2) = ok!(g17p_push_r(&slot, &unrun));
        eqs!(slot.mark_g17p_restart(false) => (0, 2)); checks!(slot.kept_since().is_some());
        eqs!(slot.retire_hardirq(s2, 1) => 0);
        checks!(!sig(&f1) && !sig(&f2));
        eqs!(g17p_decide(&slot, &mut members) => D::Replay);
        slot.take_set(&mut parked);
        let p1 = ok!(parked.first());
        eqs!(slot.in_flight() => 0, parked.len() => 2, p1.fence.raw() => f1.raw());
        checks!(slot.kept_since().is_none());
        first = [100, 200]; core::hint::black_box(&first);
        let (again, s3) = ok!(replay(p1, p1.replays + 1, &first));
        eqs!(again.raw() => f1.raw()); checks!(slot.attach_timestamps(s3, None).is_none());
        eqs!(slot.retire_hardirq(s3, 1) => 1, sksm_fence_err(&f1) => 0); checks!(sig(&f1));

        let (fx, sx) = ok!(g17p_push_r(&slot, &unrun));
        eqs!(slot.mark_g17p_restart(false) => (0, 1), slot.retire_hardirq(sx, 1) => 0);
        let mut taken: KVec<Parked> = g17p_vec(fence::STAMP_RING_SIZE);
        slot.take_set(&mut taken);
        let (again, sy) = ok!(replay(ok!(taken.first()), fence::MAX_REPLAYS, &unrun));
        eqs!(again.raw() => fx.raw(), slot.mark_g17p_restart(false) => (0, 1),
            slot.retire_hardirq(sy, 1) => 0, g17p_decide(&slot, &mut members) => D::Replay);
        checks!(ok!(members.first()).group.exhausted);
        slot.abort_all(ENODATA); eqs!(sksm_fence_err(&fx) => ENODATA.to_errno());

        let p2 = ok!(parked.get(1));
        let (_, s4) = ok!(replay(p2, p2.replays + 1, &unrun));
        checks!(slot.rollback(s4, EIO), !sig(&f2));
        p2.fence.set_error(ENODATA); p2.fence.signal();
        eqs!(sksm_fence_err(&f2) => ENODATA.to_errno());

        let mut later = [0u64; 2];
        let (f5, s5) = ok!(g17p_push_r(&slot, &later));
        eqs!(slot.mark_g17p_restart(false) => (0, 1));
        later = [100, 200]; core::hint::black_box(&later);
        eqs!(slot.retire_hardirq(s5, 1) => 0, g17p_decide(&slot, &mut members) => D::Wait);
        slot.release_kept(ok!(members.first()).published);
        checks!(sig(&f5)); eqs!(sksm_fence_err(&f5) => 0);

        let mut ran = [0u64; 2];
        let ((f6, _), (f7, s7)) = (ok!(g17p_push_r(&slot, &unrun)), ok!(g17p_push_r(&slot, &ran)));
        eqs!(slot.mark_g17p_restart(false) => (0, 2));
        ran = [100, 200]; core::hint::black_box(&ran);
        eqs!(slot.retire_hardirq(s7, 1) => 0, g17p_decide(&slot, &mut members) => D::Fail);
        slot.abort_all(ENODATA);
        eqs!(sksm_fence_err(&f6) => ENODATA.to_errno(), sksm_fence_err(&f7) => ENODATA.to_errno());

        let (comp, zero, started) = (worker_slot!(44, worker), [5u64, 5], [10u64, 20]);
        let (c1, cs1) = ok!(g17p_push_c(&comp, &started));
        let (c2, _) = ok!(g17p_push_c(&comp, &zero));
        eqs!(comp.mark_g17p_restart(false) => (1, 1)); comp.retire_hardirq(cs1, 1);
        eqs!(sksm_fence_err(&c1) => ECANCELED.to_errno()); checks!(!sig(&c2));
        comp.fail_kept_compute(ECANCELED); eqs!(sksm_fence_err(&c2) => ECANCELED.to_errno());
        slot.set_replay_worker(core::ptr::null_mut());
        comp.set_replay_worker(core::ptr::null_mut()); drop(worker);
    }

    #[test] fn test_graph_release_kills_once() {
        use queue::{graph_release, GraphRelease as R};
        const T: bool = true; const F: bool = false;
        let q = |kill| R::Quarantine { kill };
        for (h, st, dr, ack, k, fail, ex, exp) in [
            (T, F, T, F, F, F, F, R::Release), (T, F, F, F, F, F, F, q(T)),
            (T, F, F, F, T, F, F, q(F)), (T, F, T, F, T, F, F, q(F)),
            (T, F, T, T, F, F, F, q(T)), (F, F, T, F, F, F, F, q(F)),
            (F, T, F, F, F, F, F, R::Free), (F, T, T, F, T, F, F, R::Free),
        ] { eqs!(graph_release(h, st, dr, ack, k, fail, ex) => exp); }
    }

    #[test] fn test_next_freelist_gen_wraps_nonzero() {
        use queue::next_freelist_gen as f;
        eqs!(f(0) => 1, f(1) => 2, f(41) => 42, f(u64::MAX) => 1);
    }

    #[test] fn test_g17p_compute_pool_settled_before_release() {
        use core::sync::atomic::AtomicU64;
        use queue::{compute_quarantine_pool_settled as s, quarantine_restarted_since_kill as rsk};
        checks!(s(true, true, || false, false, false), s(false, false, || false, false, false),
            s(false, true, || true, false, false), !s(false, true, || false, false, false),
            s(false, true, || false, true, false), s(false, true, || false, false, true));
        /* Recovery triggered by ContextKill itself must not count as a post-kill restart. */
        let ack_rgen = AtomicU64::new(0);
        checks!(!rsk(true, false, 6, 5, &ack_rgen),
            !rsk(true, true, 6, 5, &ack_rgen),
            !s(false, true, || false, rsk(true, true, 6, 5, &ack_rgen), false),
            rsk(true, true, 7, 5, &ack_rgen),
            s(false, true, || false, rsk(true, true, 7, 5, &ack_rgen), false),
            !rsk(false, false, 5, 5, &AtomicU64::new(0)),
            rsk(false, false, 6, 5, &AtomicU64::new(0)));
    }

    #[test] fn test_failed_context_killed_once_before_pooling() {
        use queue::{graph_release, quarantine_settled, GraphRelease as R};
        const T: bool = true; const F: bool = false;
        let q = |kill| R::Quarantine { kill };
        for (h, st, dr, ack, k, fail, ex, exp) in [
            (T, F, T, F, F, F, F, R::Release), (T, F, T, F, F, T, F, q(T)),
            (T, F, T, F, T, T, F, q(F)), (F, T, T, F, F, T, F, R::Free),
        ] { eqs!(graph_release(h, st, dr, ack, k, fail, ex) => exp); }
        for (k, ack, dr, r, st, exp) in [
            (T, F, T, F, F, F), (T, F, T, T, F, F), (T, T, F, F, F, T), (T, F, F, F, T, T),
            (F, F, T, F, F, T), (F, F, F, T, F, T), (F, F, F, F, F, F),
        ] { eqs!(quarantine_settled(k, ack, || dr, r, st) => exp); }
    }

    #[test] fn test_quarantine_never_frees_while_firmware_runs() {
        use queue::{quarantine_exit, quarantine_settled, QuarantineExit as E};
        let (prod, done, rprod, rdone) = (25u32, 25u32, 8_061_051u32, 8_061_051u32);
        checks!(!quarantine_settled(true, false, || false, false, false),
            !quarantine_settled(true, false, || true, true, false),
            quarantine_settled(true, true, || false, false, false));
        let (finfo, far, esr): (u64, u64, u64) =
            (0x0082_6912_0211, 0xffff_fc20_07bc_c012, 0x9600_0007);
        eqs!(quarantine_exit(false, || prod == done) => E::Recycle,
            quarantine_exit(false, || rprod == rdone) => E::Recycle,
            quarantine_exit(false, || false) => E::Keep,
            quarantine_exit(true, || true) => E::Free, quarantine_exit(true, || false) => E::Free,
            fw::restart_blamed_qid(0xffff_ffff) => -1, 1u64 << 6 => 0x40,
            ((finfo >> 17) & 0x3f, (finfo >> 9) & 0xff) => (9, 0x1),
            esr & 0x3f => 0x07, esr & (1 << 6) => 0,
            far.wrapping_sub(0xffff_fc20_0000_0000) & 0x3fff => 0x12);
        checks!(finfo & 0x10 != 0);
    }

    #[test] fn test_compute_fault_pending() {
        let t = 7 * 0x100;
        for (f, c, st, tgt, exp) in [
            (None, false, 0, t, false), (Some(5 * 0x100), true, 4 * 0x100, t, true),
            (Some(5 * 0x100), false, 4 * 0x100, t, true),
            (Some(7 * 0x100), true, 6 * 0x100, t, false),
            (Some(7 * 0x100), false, 6 * 0x100, t, true),
            (Some(5 * 0x100), true, 7 * 0x100, t, false),
            (Some(0x100), true, 0xffff_ff00, 0x100, false),
            (Some(0xffff_ff00), true, 0xffff_fe00, 0x100, true),
        ] { eqs!(queue::compute_fault_pending(f, c, st, tgt) => exp); }
        let slot = stamp_slot!(32);
        eqs!(slot.compute_fault() => None);
        slot.note_compute_fault(5 * 0x100); slot.note_compute_fault(3 * 0x100);
        eqs!(slot.compute_fault() => Some(5 * 0x100));
        slot.note_compute_fault(0);
        eqs!(slot.compute_fault() => Some(5 * 0x100));
        slot.note_compute_fault(9 * 0x100);
        eqs!(slot.compute_fault() => Some(9 * 0x100));
    }

    #[test] fn test_g17p_failed_open_owner() {
        use queue::{failed_open_owner, OpenOwner as O};
        const T: bool = true; const F: bool = false;
        let (asid, unit) = (|f: u64| ((f >> 17) & 0x3f) as u32, |f: u64| ((f >> 9) & 0xff) as u32);
        let (g1, g2): (u64, u64) = (0x0081_a90c_0211, 0x0081_a90c_2211);
        let guilty = (1u64 << asid(g1)) | (1u64 << asid(g2));
        eqs!(fw::restart_blamed_qid(0x22) => 34, (asid(g1), unit(g1)) => (6, 0x1),
            fw::restart_blamed_qid(0x21) => 33, (asid(g2), unit(g2)) => (6, 0x11),
            guilty => 1u64 << 6);
        checks!(g1 & 0x10 != 0, g2 & 0x10 != 0);
        let failed = |a: u32| guilty & (1u64 << a) != 0;
        for (g, a, o, h, ok, r, exp) in [
            (T, 6, T, T, T, F, O::Close), (T, 6, T, T, T, T, O::Later),
            (T, 5, T, T, T, F, O::Keep), (T, 8, T, T, T, F, O::Keep), (F, 6, T, T, T, F, O::Keep),
            (T, 6, F, T, T, F, O::Keep), (T, 6, T, F, T, F, O::Keep),
            (T, 6, T, T, F, F, O::Keep), (T, 6, T, T, F, T, O::Keep),
        ] { eqs!(failed_open_owner(g, failed(a), o, h, ok, r) => exp); }
    }

    #[test] fn test_queue_closes_once() {
        use queue::Closed;
        let mut c = Closed::default();
        eqs!(c => Closed::Open); checks!(c.close(true));
        eqs!(c => Closed::ForOpenClient); checks!(!c.close(false), !c.close(true));
        eqs!(c => Closed::ForOpenClient);
        let mut c = Closed::default();
        checks!(c.close(false)); eqs!(c => Closed::ByClient);
        checks!(!c.close(true)); eqs!(c => Closed::ByClient);
    }

    #[test] fn test_g17p_guilty_restart_tells_worker() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use kernel::time::{delay::fsleep, Delta};
        static RUNS: AtomicU32 = AtomicU32::new(0);
        extern "C" fn count(_: *mut core::ffi::c_void) { RUNS.fetch_add(1, Ordering::AcqRel); }
        let ran_since = |before: u32, ms: u32| {
            for _ in 0..ms {
                if RUNS.load(Ordering::Acquire) != before { return true; }
                fsleep(Delta::from_millis(1));
            }
            RUNS.load(Ordering::Acquire) != before
        };
        let worker = ok!(shim::Backlog::new(count, core::ptr::null_mut()));
        let slot = worker_slot!(33, worker);
        let ((f, _), before) = (ok!(slot.push(true)), RUNS.load(Ordering::Acquire));
        eqs!(slot.mark_g17p_restart(true) => (1, 0));
        slot.abort_all(EIO); eqs!(sksm_fence_err(&f) => EIO.to_errno(), slot.in_flight() => 0);
        slot.kick_worker(); checks!(ran_since(before, 1000));
        slot.set_replay_worker(core::ptr::null_mut());
        let settled = RUNS.load(Ordering::Acquire);
        slot.kick_worker(); checks!(!ran_since(settled, 20)); drop(worker);
    }

    #[test] fn test_g17p_restart_keeps_surviving_kicks() {
        let slot = stamp_slot!(1);
        let push = |p: &[u64; 2], k: u64| {
            let pushed = g17p_push_r(&slot, p);
            if let Some((_, s)) = pushed.as_ref() { slot.set_kick(*s, k); }
            pushed
        };
        let (done, running, unrun) = ([100u64, 200], [7_093_672_330u64, 0], [0u64; 2]);
        let (k1, k2, k3, k4) =
            (0x200_0000_0009, 0x200_0000_000a, 0x200_0000_000b, 0x200_0000_000c);
        let _ = (ok!(push(&done, k1)), ok!(push(&running, k2)));
        let ((_, s3), (_, s4)) = (ok!(push(&unrun, k3)), ok!(push(&unrun, k4)));
        eqs!(slot.surviving_kick() => None, slot.mark_g17p_restart(false) => (1, 2),
            slot.surviving_kick() => Some(k4),
            queue::surviving_kick(Some((1, k4)), slot.surviving_kick()) => Some((1, k4)),
            slot.retire_hardirq(s3, 1) => 3, slot.surviving_kick() => Some(k4),
            slot.retire_hardirq(s4, 1) => 1, slot.surviving_kick() => None,
            queue::surviving_kick(Some((1, k4)), None) => None);
        let _ = ok!(push(&unrun, k4 + 1));
        eqs!(slot.mark_g17p_restart(true) => (1, 0), slot.surviving_kick() => None);
        let comp = stamp_slot!(44);
        let (_, cs) = ok!(comp.push_full(
            &mut ok!(comp.prepare(true)), None, fence::FwTimes::G17pCompute([0; 2]),
        ));
        comp.set_kick(cs, k1);
        eqs!(comp.mark_g17p_restart(false) => (1, 0), comp.surviving_kick() => None,
            queue::surviving_kick(Some((44, k1)), comp.surviving_kick()) => None);
    }

    #[test] fn test_progress_since() {
        let slot = stamp_slot!(16);
        eqs!(slot.progress_since() => None);
        let (before, (_, s1)) = (fence::now_ns(), ok!(slot.push(true)));
        let (first, (_, s2)) = (ok!(slot.progress_since()), ok!(slot.push(true)));
        checks!(first >= before);
        eqs!(slot.progress_since() => Some(first), slot.retire_hardirq(s1, 1) => 1);
        checks!(ok!(slot.progress_since()) >= first);
        let later = fence::now_ns();
        slot.note_progress(later);
        eqs!(slot.progress_since() => Some(later), slot.retire_hardirq(s2, 1) => 1,
            slot.progress_since() => None);
        slot.note_progress(fence::now_ns()); eqs!(slot.progress_since() => None);
        let _ = ok!(slot.push(true)); checks!(slot.progress_since().is_some());
        slot.abort_all(ETIMEDOUT); eqs!(slot.progress_since() => None);
    }

    #[test] fn test_fw_wait_sources() {
        use kernel::dma_fence::RawDmaFence;
        let slot = stamp_slot!(5);
        let (f, _) = ok!(slot.push(true));
        let src = make_fw_src(37, 0x12_3456_789a, true, 3, 2, false);
        eqs!(sksm_fw_src(&f) => None); fence::export_source(&f, src);
        eqs!(sksm_fw_src(&f) => Some(src), src.dep_word() => 0x12_3456_789a | (37 << 40));
        let mut waits = queue::FwWaits::new();
        checks!(waits.adopt(&f, src.vm, false), waits.untaken());
        for (c, ch) in [(true, 0), (false, 1), (true, 2), (false, 0), (true, 1)] {
            let mut deps = [(0, 0, 0); 8];
            checks!(waits.settled(c, ch, src.gen));
            eqs!(waits.take(c, ch, &mut deps) => 1,
                deps[0] => (src.qid, src.ts, if c { 1 } else { 2 }));
            checks!(!waits.untaken(), waits.settled(c, ch, src.gen));
            eqs!(waits.take(c, ch, &mut deps) => 0);
        }
        checks!(!waits.settled(true, 0, src.gen + 1));
        let (f2, s2) = ok!(slot.push(false));
        let top = fence::FwSource { qid: crate::chip::MAX_QIDS - 1, render: false, ..src };
        fence::export_source(&f2, top);
        let (stub, mut leaves) = (shim::fence_stub(), [const { None }; 8]);
        eqs!(sksm_fw_src(&f2) => Some(top), sksm_fw_src(&stub) => None,
            shim::fence_leaves(&f, &mut leaves) => Some(1),
            shim::fence_leaves(&stub, &mut leaves[1..]) => Some(0),
            leaves[0].as_ref().map(|l| l.raw()) => Some(f.raw()),
            slot.retire_hardirq(s2, 1) => 2, shim::fence_leaves(&f, &mut leaves[1..]) => Some(0));
    }

    #[test] fn test_fw_wait_host_ts_decoupling() {
        use queue::{publication_waits, settle_inputs, FwWaits};
        const VM: u32 = 9;
        let slot = stamp_slot!(11);
        let ((f, _), src) = (ok!(slot.push(true)), make_fw_src(11, 0x200, false, VM, 4, true));
        fence::export_source(&f, src);
        eqs!(sksm_fw_src(&f) => Some(src));
        let (mut qa, mut nqa, mut deps) = (FwWaits::new(), FwWaits::new(), [(0, 0, 0); 8]);
        checks!(!qa.adopt(&f, VM, false), !qa.untaken(), !qa.has_host_ts(),
            nqa.adopt(&f, VM, true), nqa.untaken(), nqa.has_host_ts(),
            nqa.settled(false, 0, src.gen));
        eqs!(nqa.take(false, 0, &mut deps) => 1, deps[0] => (src.qid, src.ts, 1));
        let (mut ins, mut host, mut failed) = (KVec::new(), KVec::new(), false);
        ok!(ins.push(f.clone(), GFP_KERNEL));
        let (mut fw_nqa, mut fw_qa, mut pubs) = (FwWaits::new(), FwWaits::new(), KVec::new());
        ok!(settle_inputs(&mut ins, &mut host, &mut failed, true, true, &mut fw_nqa, VM, src.gen));
        checks!(host.is_empty() && !failed && fw_nqa.untaken() && fw_nqa.has_host_ts());
        ok!(settle_inputs(&mut ins, &mut host, &mut failed, true, false, &mut fw_qa, VM, src.gen));
        eqs!((host.len(), ins.len()) => (1, 0));
        checks!(!fw_qa.untaken() && !fw_qa.has_host_ts(),
            !ok!(publication_waits(&f, VM, false, &mut pubs)), pubs.is_empty());
        slot.abort_all(ECANCELED);
    }

    #[test] fn test_fw_wait_transitive_host_ts_and_settle() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{deferred_no_query_access, ForeignTsWriters, FwWaits, FOREIGN_TS_MAX};
        const VM: u32 = 12;
        let (slot_p, slot_q) = (stamp_slot!(31), stamp_slot!(32));
        let (f_p, s_p) = ok!(slot_p.push(true));
        let src_p = make_fw_src(31, 0x300, false, VM, 7, true);
        fence::export_source(&f_p, src_p);
        let (mut q_w, mut q_for) = (FwWaits::new(), ForeignTsWriters::new());
        let mut deps = [(0, 0, 0); 8];
        checks!(q_w.adopt(&f_p, VM, true), q_w.has_host_ts(), q_w.settled(false, 0, src_p.gen),
            q_for.can_record(&q_w));
        eqs!(q_w.take(false, 0, &mut deps) => 1);
        q_for.record(&q_w);
        let pending = q_for.first_pending();
        checks!(pending.is_some(), !slot_q.host_timestamps_pending());
        eqs!(pending.as_ref().map(|f| f.raw()) => Some(f_p.raw()));
        let (f_q1, s_q1) = ok!(slot_q.push(false));
        let exp_q = |f: &kernel::dma_fence::Fence, ts| {
            let s = make_fw_src(32, ts, true, VM, 7, slot_q.host_timestamps_pending());
            fence::export_source(f, s);
        };
        exp_q(&f_q1, 0x400);
        let snap = q_for.snapshot_pending();
        let foreign_f = ok!(snap[0].as_ref());
        eqs!(foreign_f.raw() => f_p.raw());
        let out_q1 = ok!(shim::OutFence::new()).arm(&[f_q1.raw(), foreign_f.raw()], None);
        eqs!(slot_q.retire_hardirq(s_q1, 1) => 1);
        let (mut r_w, mut q2_w, mut untaken) = (FwWaits::new(), FwWaits::new(), FwWaits::new());
        checks!(shim::fence_is_signaled(f_q1.raw()), !shim::fence_is_signaled(out_q1.raw()),
            !r_w.adopt(&out_q1, VM, false), q2_w.adopt(&out_q1, VM, true), q2_w.has_host_ts(),
            untaken.adopt(&f_p, VM, true), untaken.has_host_ts());
        let (f_q2, s_q2) = ok!(slot_q.push(false));
        exp_q(&f_q2, 0x401);
        let out_q2 = ok!(shim::OutFence::new()).arm(&[f_q2.raw(), f_p.raw()], None);
        eqs!(slot_p.retire_hardirq(s_p, 1) => 1);
        checks!(shim::fence_is_signaled(out_q1.raw()), !shim::fence_is_signaled(out_q2.raw()),
            q_for.first_pending().is_none(),
            untaken.settled(true, 0, src_p.gen), !untaken.has_host_ts(),
            q_w.settled(false, 0, src_p.gen), !q_w.has_host_ts(),
            r_w.adopt(&out_q2, VM, false), !r_w.has_host_ts());
        let mut cap_for = ForeignTsWriters::new();
        let mut cap_slots: KVec<kernel::sync::Arc<fence::StampSlot>> = KVec::new();
        let mut cap_stamps: KVec<u64> = KVec::new();
        for i in 0..=FOREIGN_TS_MAX {
            let slot = stamp_slot!(40 + i as u32);
            let (f, s) = ok!(slot.push(true));
            let src = make_fw_src(40 + i as u32, 0x500 + i as u64, false, VM, 7, true);
            fence::export_source(&f, src);
            let mut w = FwWaits::new();
            checks!(w.adopt(&f, VM, true));
            if i < FOREIGN_TS_MAX {
                checks!(cap_for.can_record(&w));
            } else {
                checks!(!cap_for.can_record(&w), w.first_host_ts_fence().is_some());
                eqs!(ok!(cap_slots.first()).retire_hardirq(*ok!(cap_stamps.first()), 1) => 1);
                checks!(cap_for.can_record(&w));
            }
            cap_for.record(&w);
            ok!(cap_slots.push(slot, GFP_KERNEL)); ok!(cap_stamps.push(s, GFP_KERNEL));
        }
        for (slot, s) in cap_slots.iter().zip(cap_stamps.iter()).skip(1) {
            eqs!(slot.retire_hardirq(*s, 1) => 1);
        }
        let mk_cmd = |ty, fl| {
            let mut c = ring::DecodedCmd::zeroed();
            c.pkt_type = ty as u16; c.compute.compute_flags = fl; c
        };
        let r_cmd = mk_cmd(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER, 0);
        let c_nqa = mk_cmd(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE,
            uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS);
        let c_qa = mk_cmd(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE, 0);
        checks!(!deferred_no_query_access(false, core::slice::from_ref(&r_cmd)),
            deferred_no_query_access(true, &[r_cmd.clone(), c_nqa.clone()]),
            !deferred_no_query_access(true, &[r_cmd, c_nqa, c_qa]));
        eqs!(slot_q.retire_hardirq(s_q2, 1) => 1);
    }

    #[test] fn test_compute_placement() {
        use queue::{compute_spread as sp, CompThrough as C, ComputeLog, ComputeMark};
        checks!(sp(ring::COST_HEAVY, false), !sp(ring::COST_LIGHT, true));
        for c in [0, ring::COST_AUTO] { checks!(!sp(c, false), sp(c, true)); }
        let mut log = ok!(ComputeLog::new());
        let mk = |seq, ch| ComputeMark { seq, ch, kick: 10 + seq, stamp: seq };
        for (seq, ch) in [(1, 1), (2, 0), (3, 1), (4, 2)] { log.note(mk(seq, ch)); }
        for (back, ch, exp) in [
            (3, 1, C::At(mk(1, 1))), (3, 2, C::Nothing), (2, 1, C::At(mk(3, 1))),
            (1, 2, C::Newest), (5, 1, C::Nothing), (0, 1, C::Nothing),
        ] { eqs!(log.compute_prior(5, back, ch) => exp); }
        log.note(mk(130, 0));
        eqs!(log.compute_prior(131, 130, 1) => C::Newest);
    }

    #[test] fn test_m5_sibling_visibility() {
        let (slot, mut ch) = (stamp_slot!(32), queue::ComputeVisibility::default());
        let ((_, a), (_, b)) = (ok!(slot.push(true)), ok!(slot.push(true)));
        let (_, c) = ok!(slot.push(true));
        ch.publish(a, false); ch.publish(b, false); ch.publish(c, true);
        slot.retire_hardirq(a, 0); checks!(ch.pending(&slot).is_some());
        slot.retire_hardirq(b, 0); checks!(ch.pending(&slot).is_none());
        eqs!(slot.in_flight() => 1); slot.retire_hardirq(c, 0);
    }

    #[test] fn test_compute_channel() {
        use queue::compute_channel as pick;
        eqs!(pick(false, &[(5, 1), (0, 0)], true) => Some(0),
            pick(true, &[(0, 3), (2, 1)], true) => Some(0),
            pick(true, &[(1, 3)], true) => Some(0), pick(true, &[(2, 3)], true) => None,
            pick(true, &[(1, 3), (1, 2)], true) => None,
            pick(true, &[(2, 3), (0, 1)], true) => Some(1),
            pick(true, &[(1, 3), (1, 2), (1, 4)], false) => Some(1),
            pick(true, &[(2, 3)], false) => Some(0));
    }

    #[test] fn test_wc_fw_obj_no_clean() {
        let mut buf = [0u8; 256];
        let p = buf.as_mut_ptr();
        let (wb, wc) = (fw::FwObj::kunit_view(p, 256, false), fw::FwObj::kunit_view(p, 256, true));
        checks!(wb.kunit_cleans(0, 256), wb.kunit_cleans(64, 64), !wb.kunit_cleans(200, 64),
            !wb.kunit_cleans(0, 0), !wc.kunit_cleans(0, 256), !wc.kunit_cleans(64, 64));
        wb.clean_all(); wb.clean_range_nodsb(0, 64); wc.clean_all(); wc.clean_range(0, 64);
    }

    #[test] fn test_classic_fw_asc_cached_pte_policy() {
        let attr = |pte: u64| (pte >> 2) & 7;
        let act = fw::CLASSIC_ACTIVITY_PAGE;
        eqs!(
            act => 0x2c000 / kernel::page::PAGE_SIZE,
            fw::classic_priv_cluster_pte(act) => uat::PTE_FW_CACHED_RW,
            fw::classic_priv_cluster_pte(0) => uat::PTE_FW_SHARED_RW,
            fw::classic_priv_cluster_pte(act - 1) => uat::PTE_FW_SHARED_RW,
            fw::classic_priv_cluster_pte(act + 1) => uat::PTE_FW_SHARED_RW,
            fw::classic_boot_reg_pte(0) => uat::PTE_FW_CACHED_RW,
            fw::classic_boot_reg_pte(1) => uat::PTE_FW_SHARED_RW,
            fw::classic_boot_reg_pte(3) => uat::PTE_FW_SHARED_RW,
            attr(uat::PTE_FW_CACHED_RW) => 0,
            attr(uat::PTE_FW_SHARED_RW) => 2,
            shim::classic_vertex_clustering() => -1
        );
        checks!(
            fw::CL_QSTATE_OFF + 0x80 <= fw::CL_PIPE_SCRATCH_BYTES,
            fw::CL_QINFO_OFF + 0x24c0 <= fw::CL_PIPE_CACHED_BYTES,
            fw::CL_R_TA_NOTIFIER_OFF + 0x1000 <= fw::CL_R_GRAPH_BYTES,
            fw::CL_R_FS_QINFO_OFF + 0x24c0 <= fw::CL_R_CACHED_BYTES
        );
    }

    #[test] fn test_m5_render_desc_budget() {
        let mut pool = fw::FwPoolInner::default();
        let reserved = fw::SKSM_COMP_GRAPH_SLOTS * queue::SKSM_COMP_CFG_BYTES;
        let avail = fw::FW_CACHED_DESC_MAX_BYTES - reserved;
        checks!(!pool.reserve_render_desc(avail + 1), pool.reserve_render_desc(avail),
            !pool.reserve_render_desc(1));
        for _ in 0..fw::SKSM_COMP_GRAPH_SLOTS {
            checks!(pool.reserve_cached(CachedFamily::Descriptor, queue::SKSM_COMP_CFG_BYTES));
        }
        eqs!(pool.cached.desc_bytes => fw::FW_CACHED_DESC_MAX_BYTES);
    }

    #[test] fn test_m5_comp_cfg_records_fw_cached() {
        use queue::{sksm_comp_cfg_at as at, CompCfgAt};
        let attr = |pte: u64| (pte >> 2) & 7;
        let (cfg, recs, ticks) =
            (fw::FW_OBJ_WC_FW_CACHED_PTE, fw::fw_obj_wc_pte(false), fw::fw_obj_wc_pte(true));
        eqs!(cfg => uat::PTE_FW_CACHED_RW, recs => uat::PTE_FW_SHARED_RW,
            ticks => uat::PTE_GPU_FW_SHARED_RW, attr(cfg) => 0, attr(recs) => 2,
            attr(ticks) => 2, cfg ^ recs => 2 << 2);
        for s in 0..64 {
            eqs!(at(true, s) => CompCfgAt::Cached(s * 0x1000),
                at(false, s) => CompCfgAt::Records(s * 0x2000));
        }
        let mut pool = fw::FwPoolInner::default();
        for _ in 0..fw::SKSM_COMP_GRAPH_SLOTS {
            checks!(pool.reserve_cached(CachedFamily::Descriptor, queue::SKSM_COMP_CFG_BYTES));
        }
        eqs!(pool.cached.desc_bytes => fw::SKSM_COMP_GRAPH_SLOTS * queue::SKSM_COMP_CFG_BYTES);
        checks!(pool.cached.desc_bytes <= fw::FW_CACHED_DESC_MAX_BYTES);
    }

    #[test] fn test_m5_comp_cfg_records_layout() {
        use queue::{
            sksm_comp_cfg_at as at, CompCfgAt, SKSM_COMP_ANN_OFF, SKSM_COMP_CFG_BYTES,
            SKSM_COMP_CFG_STRIDE, SKSM_COMP_PRED_OFF, SKSM_QUEUE_CONFIG_BYTES,
        };
        eqs!(SKSM_QUEUE_CONFIG_BYTES => 0xc0, SKSM_COMP_CFG_STRIDE => 0x1000,
            SKSM_COMP_CFG_BYTES => 64 * 0x1000, SKSM_COMP_CFG_BYTES % chip::PAGE_SIZE => 0,
            SKSM_COMP_PRED_OFF => 0x400, SKSM_COMP_ANN_OFF => 0x800);
        let mut end = 0usize;
        for slot in 0..64 {
            let off = ok!(match at(true, slot) { CompCfgAt::Cached(o) => Some(o), _ => None });
            eqs!(off % 0x100 => 0); checks!(off >= end);
            end = off + SKSM_QUEUE_CONFIG_BYTES;
            checks!(end <= (slot + 1) * SKSM_COMP_CFG_STRIDE, end <= SKSM_COMP_CFG_BYTES);
            let rec = ok!(match at(false, slot) { CompCfgAt::Records(r) => Some(r), _ => None });
            let regions = [(rec, SKSM_QUEUE_CONFIG_BYTES), (rec + SKSM_COMP_PRED_OFF, 0x40),
                (rec + SKSM_COMP_ANN_OFF, 0x40), (rec + 0x1000, 0x10)];
            for (i, &(a, alen)) in regions.iter().enumerate() {
                checks!(a + alen <= (slot + 1) * 0x2000);
                for &(b, blen) in &regions[i + 1..] { checks!(a + alen <= b || b + blen <= a); }
            }
        }
        let last = ok!(match at(true, 63) { CompCfgAt::Cached(l) => Some(l), _ => None });
        eqs!(last + SKSM_COMP_CFG_STRIDE => SKSM_COMP_CFG_BYTES);
    }

    #[test] fn test_retained_bytes_counts_cfg_records() {
        let objs = [0x20000usize, 0x100000, 0xc000, 0x4000, 0x80000];
        let base: u64 = objs.iter().map(|&s| s as u64).sum();
        eqs!(
            queue::retained_bytes(objs.iter().copied(),
                [None, Some(queue::SKSM_COMP_CFG_BYTES)].into_iter()) => base + 0x40000,
            queue::retained_bytes(objs.iter().copied(),
                [Some(0x20000), None].into_iter()) => base + 0x20000,
            queue::retained_bytes(objs.iter().copied(), core::iter::empty()) => base,
        );
    }

    #[test] fn test_backlog_worker_rt_unbound() {
        let (cpus, policy, prio, online) = ok!(shim::backlog_selftest());
        eqs!(cpus => online, policy => 1, prio => 1); // SCHED_FIFO == 1
        checks!(cpus >= 1);
    }

    #[test]
    fn test_max_capacity_cpu_selection() {
        let m4pro: [core::ffi::c_ulong; 14] = [
            1024, 384, 384, 384, 384, 1024, 1024, 1024, 1024, 1024, 1024, 1024, 1024, 1024,
        ];
        let (restricted, mask) = shim::max_cap_selftest(&m4pro);
        assert!(restricted);
        assert_eq!(mask, (1u64 << 0) | (0x1ffu64 << 5));

        let t6050: [core::ffi::c_ulong; 6] = [0x31a, 0x31a, 0x400, 0x400, 0x31a, 0x400];
        let (restricted, mask) = shim::max_cap_selftest(&t6050);
        assert!(restricted);
        assert_eq!(mask, (1u64 << 2) | (1u64 << 3) | (1u64 << 5));

        let uniform: [core::ffi::c_ulong; 4] = [1024, 1024, 1024, 1024];
        let (restricted, mask) = shim::max_cap_selftest(&uniform);
        assert!(!restricted);
        assert_eq!(mask, 0xf);

        let single: [core::ffi::c_ulong; 1] = [1024];
        assert_eq!(shim::max_cap_selftest(&single), (false, 1));
        assert_eq!(shim::max_cap_selftest(&[]), (false, 0));
    }

    #[test] fn test_top_cpu_util_min() {
        use fw::{backlog_cpu_util_min as bg, top_cpu_util_min as top_u, WAIT_UTIL_MIN_BASE as B,
            WAIT_UTIL_MIN_CAP as CAP};
        for (nt, t, exp) in [
            (0, 1024, B), (0, 0, B), (1024, 1024, B), (456, 1024, 512), (510, 1024, 512),
            (794, 1024, CAP), (512, 1024, 768), (600, 1024, 812), (920, 1024, 921),
            (1023, 1024, 1024), (300, 500, 301),
        ] { eqs!(top_u(nt, t) => exp); }
        let m5 = top_u(794, 1024);
        checks!(m5 > 794 && m5 < 1024);
        eqs!(bg(0, 1024) => 0, bg(1024, 1024) => 0, bg(456, 1024) => 512, bg(794, 1024) => CAP);
        let (nt, t) = shim::cpu_capacity_bounds();
        let live = top_u(nt, t);
        checks!(t <= 1024, nt <= t, (B..=1024).contains(&live));
        if nt > 0 && nt < t { checks!(live > nt); }
    }

    #[test] fn test_backlog_signal_during_arm_retry() {
        use queue::{backlog_arm_action as act, BacklogArmAction as A};
        eqs!(act(true, true, false, 1) => A::Done, act(true, true, false, 0) => A::Done,
            act(true, false, false, 1) => A::RetryNow, act(true, false, false, 0) => A::Kick,
            act(false, false, true, 1) => A::Kick, act(false, false, false, 1) => A::Done);
    }

    #[test] fn test_private_residency_gate() {
        let gate = vm::Residency::new();
        let lease = ok!(gate.enter(|| Err(EINVAL)));
        checks!(gate.close_idle().is_none());
        drop(lease);
        eqs!(gate.close_idle() => Some(true), gate.close_idle() => Some(false));
        checks!(gate.closed());
        eqs!(gate.enter(|| Err(ENOMEM)).err() => Some(ENOMEM));
        checks!(gate.closed());
        eqs!(gate.close_idle() => Some(false));
        let retry = ok!(gate.enter(|| {
            checks!(gate.close_idle().is_none());
            gate.reopen();
            Ok(())
        }));
        checks!(!gate.closed(), gate.close_idle().is_none());
        drop(retry);
        eqs!(gate.close_idle() => Some(true));

        /* A scan that moved nothing gives the gate back. */
        gate.finish_idle(true, false);
        checks!(!gate.closed());

        /* PTEs displaced but no page freed: the next submit must still restore. */
        eqs!(gate.close_idle() => Some(true));
        gate.finish_idle(true, true);
        checks!(gate.closed());
        let restored = core::cell::Cell::new(false);
        drop(ok!(gate.enter(|| {
            restored.set(true);
            gate.reopen();
            Ok(())
        })));
        checks!(restored.get(), !gate.closed());

        /* A later scan never opens a gate that an earlier one left shut. */
        eqs!(gate.close_idle() => Some(true), gate.close_idle() => Some(false));
        gate.finish_idle(false, false);
        checks!(gate.closed());
    }

    #[test]
    fn test_private_idle_aliases() {
        const PG: u64 = 0x4000;
        let (base, data, scratch) = (0x1_0000_0000u64, 0x4000_0000u64, 0x8000_0000u64);
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let mut maps = vm::Mappings::new();
        ok!(maps.reserve(3, GFP_KERNEL));
        ok!(pt.prepare(base, 3 * PG));
        for (n, prot) in [(0, VM_RW | VM_CA), (1, VM_RO), (2, VM_RW)] {
            let va = base + n * PG;
            pt.write_user(va, PG, prot, |_| data);
            maps.insert(va, vm::VmMapping {
                size: PG, bo_offset: n * PG, prot, single_page: false, evicted: false, _bo: None,
            });
        }
        let flushes = core::cell::Cell::new(0);
        let flush = || flushes.set(flushes.get() + 1);
        maps.displace(&mut pt, scratch, |m| m.bo_offset < 2 * PG, flush);
        let sink = uat::encode_user_pte(scratch, VM_RW);
        eqs!(flushes.get() => 3, pt.lookup(base) => sink, pt.lookup(base + PG) => sink,
            pt.lookup(base + 2 * PG) => uat::encode_user_pte(data, VM_RW),
            ok!(maps.find(base)).1.prot => VM_RW | VM_CA,
            ok!(maps.find(base + PG)).1.prot => VM_RO);
        checks!(ok!(maps.find(base)).1.evicted, !ok!(maps.find(base + 2 * PG)).1.evicted);
        // A failed backing release can be retried without touching scratch.
        maps.displace(&mut pt, scratch + PG, |m| m.bo_offset < 2 * PG, flush);
        eqs!(flushes.get() => 3);
        maps.displace(&mut pt, scratch + PG, |m| m.bo_offset == 2 * PG, flush);
        eqs!(flushes.get() => 5, pt.lookup(base) => sink,
            pt.lookup(base + 2 * PG) => uat::encode_user_pte(scratch + PG, VM_RW));
        pt.unmap_range(base, 3 * PG);
        free_pt(&mut pt);
    }

    #[test] fn test_private_memory_headroom() {
        let gib = 1u64 << 30;
        let ledger = gem::Ledger::new(67 * gib, 50 * gib).with_private_heap(100 * gib);
        checks!(ledger.fits(gib, || 0), !ledger.fits(51 * gib, || 52 * gib),
            ledger.fits(51 * gib, || 55 * gib));
    }

    #[test] fn test_private_memory_budget() {
        use kernel::sync::Arc;
        let ledger = ok!(Arc::new(gem::Ledger::new(67, 50).with_private_heap(104), GFP_KERNEL));
        let a = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));
        let b = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));
        let pinned = ok!(gem::MemReservation::user_pinned(&ledger, 50, &a));
        let private = ok!(gem::MemReservation::private(&ledger, 38, &a, 1));
        eqs!(ledger.capacity => 91, ledger.client_capacity() => 88,
            a.bytes() => (88, 50), a.unreclaimable() => 50,
            gem::MemReservation::private(&ledger, 1, &a, 1).err() => Some(ENOMEM));
        private.update_held(30);
        // Fixed growth is still bounded by 67 - 67/8 even with private room.
        checks!(!ledger.pressed(), ledger.growth_fits(9), !ledger.growth_fits(10));
        private.update_held(38);
        checks!(!ledger.pressed(), ledger.growth_fits(3), !ledger.growth_fits(4));
        eqs!(ledger.device_used() => 88, a.bytes() => (88, 88));
        private.update_held(0);
        // Evicting A preserves its commitment and B's headroom.
        let other = ok!(gem::MemReservation::user_pinned(&ledger, 3, &b));
        eqs!(gem::MemReservation::private(&ledger, 1, &b, 2).err() => Some(ENOMEM),
            gem::MemReservation::user(&ledger, 1, &b).err() => Some(ENOMEM),
            b.bytes() => (3, 3), b.unreclaimable() => 3);
        drop(other);
        private.update_held(4);
        eqs!(ledger.device_used() => 54, a.bytes() => (88, 54));
        drop((private, pinned));
        eqs!(a.bytes() => (0, 0), ledger.device_used() => 0);
        let all_private = ok!(gem::MemReservation::private(&ledger, 88, &b, 2));
        eqs!(gem::MemReservation::user(&ledger, 1, &b).err() => Some(ENOMEM),
            b.unreclaimable() => 0, b.bytes() => (88, 0));
        drop(ok!(gem::MemReservation::private(&ledger, 3, &a, 1)));
        all_private.update_held(88);
        let kernel = gem::MemReservation::kernel(&ledger, 2);
        checks!(!ledger.pressed(), ledger.growth_fits(1), !ledger.growth_fits(2));
        eqs!(ledger.held_bytes() => 88);
        drop((kernel, all_private));
        eqs!(ledger.held_bytes() => 0);
    }

    #[cfg(not(MODULE))]
    #[test] fn test_shmem_oom_rss_attribution() {
        use kernel::mm::{Mm, RssCounter};
        use kernel::sync::{aref::ARef, Arc};
        let pg = chip::PAGE_SIZE as u64;
        // SAFETY: `mm_alloc()` returns a fresh mm with one user count, or NULL.
        let raw = unsafe { kernel::bindings::mm_alloc() };
        checks!(!raw.is_null());
        // SAFETY: `raw` is live until `mmput(raw)` below.
        let mm = ARef::<Mm>::from(unsafe { Mm::from_raw(raw) });
        let ledger = ok!(Arc::new(
            gem::Ledger::new(67 * pg, 50 * pg).with_private_heap(104 * pg),
            GFP_KERNEL,
        ));
        let file = ok!(Arc::new(gem::FileMem::with_mm(Some(mm.clone())), GFP_KERNEL));
        eqs!(mm.rss_counter(RssCounter::Shmem) => 0);

        let priv_res = ok!(gem::MemReservation::private(&ledger, 4 * pg, &file, 1));
        priv_res.update_held(4 * pg);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 4, ledger.held_bytes() => 4 * pg);
        priv_res.update_held(0);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 0, ledger.held_bytes() => 0);
        priv_res.update_held(3 * pg);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 3);
        drop(priv_res);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 0, ledger.held_bytes() => 0);

        let user_res = ok!(gem::MemReservation::user(&ledger, 2 * pg, &file));
        user_res.update_held(2 * pg);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 2);
        drop(user_res);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 0);

        // `user_pinned` (userptr / VM metadata) must not double-count `MM_SHMEMPAGES`.
        let pinned = ok!(gem::MemReservation::user_pinned(&ledger, 3 * pg, &file));
        eqs!(mm.rss_counter(RssCounter::Shmem) => 0);
        drop(pinned);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 0);

        drop(file);
        drop(mm);
        // SAFETY: Drops the initial user count from `mm_alloc()`.
        unsafe { kernel::bindings::mmput(raw) };
    }

    #[test]
    fn test_gem_madvise_purgeable_accounting() {
        use kernel::sync::Arc;
        eqs!(
            core::mem::size_of::<uapi::drm_aurora_gem_madvise>() => 16,
            uapi::drm_aurora_gem_madv_DRM_AURORA_GEM_MADV_WILLNEED => 0,
            uapi::drm_aurora_gem_madv_DRM_AURORA_GEM_MADV_DONTNEED => 1
        );
        let ledger = ok!(Arc::new(gem::Ledger::new(67, 50).with_private_heap(104), GFP_KERNEL));
        let file = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));
        let r = ok!(gem::MemReservation::private(&ledger, 32, &file, 7));

        /* Advising DONTNEED before pages populate reports 0 purgeable, then tracks residency. */
        r.set_madv_locked(1);
        eqs!(file.purgeable() => 0);
        r.update_held(32);
        eqs!(file.purgeable() => 32);

        /* WILLNEED clears purgeable while retaining residency; DONTNEED restores it. */
        r.set_madv_locked(0);
        eqs!(file.purgeable() => 0, file.bytes() => (32, 32));
        r.set_madv_locked(1);
        eqs!(file.purgeable() => 32);

        /* Purging clears purgeable and ignores later DONTNEED/WILLNEED flips. */
        r.set_madv_locked(-1);
        r.update_held(0);
        eqs!(file.purgeable() => 0, file.bytes() => (32, 0));
        r.set_madv_locked(1);
        r.update_held(16);
        eqs!(file.purgeable() => 0);
        drop(r);
        eqs!(file.purgeable() => 0, file.bytes() => (0, 0));

        /* Residency::note_evicted() closes the gate even with an active lease. */
        let gate = vm::Residency::new();
        let lease = ok!(gate.enter(|| Err(EINVAL)));
        checks!(!gate.closed());
        gate.note_evicted();
        checks!(gate.closed());
        drop(lease);
        let restored = core::cell::Cell::new(false);
        let lease2 = ok!(gate.enter(|| {
            restored.set(true);
            gate.reopen();
            Ok(())
        }));
        checks!(restored.get(), !gate.closed());
        drop(lease2);
    }

    #[test] fn test_private_heap_protocols() {
        for spec in chip::CHIPS.iter() {
            checks!(spec.private_heap());
        }
    }

    #[test]
    fn test_hal400_private_heap() {
        use kernel::sync::Arc;

        let spec = ok!(chip::lookup_by_id(0x8152));
        eqs!(spec.cmd_abi => chip::CmdAbi::SksmHal400);
        let topo = chip::Topology::discover(spec, core::ptr::null_mut(), 0, false);
        let ledger = ok!(Arc::new(topo.memory_ledger(spec), GFP_KERNEL));
        let ram = topo.total_system_ram;
        let capacity = ram - ram / 8;
        let client = capacity - ram / 32;
        // Nonzero capacity registers the shrinker, VM candidates and gpu_memory.
        eqs!(ledger.capacity => capacity, ledger.client_capacity() => client);
        let mut buf = kbuf!(512);
        ok!(ledger.snapshot(&mut kernel::str::Formatter::new(&mut buf)));
        let snapshot = ok!(core::str::from_utf8(&buf));
        let field = |key: &str| {
            snapshot.lines().find_map(|line| line.strip_prefix(key))?.parse::<u64>().ok()
        };
        eqs!(
            field("limit ") => Some(capacity),
            field("client_limit ") => Some(client),
            field("held_limit ") => Some(ram / 2),
            field("unreclaimable_limit ") => Some(gem::pct_of(ram, 67)),
        );

        // Private commitments may exceed the fixed pin limit. Only resident
        // pages contribute to the shrinker and IdleVms::reclaim scan target.
        let file = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));
        let page = chip::PAGE_SIZE as u64;
        let private = ok!(gem::MemReservation::private(&ledger, client, &file, 1));
        eqs!(gem::MemReservation::private(&ledger, page, &file, 1).err() => Some(ENOMEM),
            ledger.scan_target(client) => 0);
        private.update_held(ram / 2);
        eqs!(ledger.held_bytes() => ram / 2, ledger.scan_target(0) => 0,
            ledger.scan_target(page) => page);
        private.set_madv_locked(1);
        eqs!(file.purgeable() => ram / 2);
        private.update_held(0);
        eqs!(file.bytes() => (client, 0), ledger.held_bytes() => 0, file.purgeable() => 0);
    }

    #[test] fn test_mem_ledger_unreclaimable() {
        use kernel::sync::Arc;
        let page = 1u64 << 14;
        eqs!(gem::pct_of(16 << 30, gem::CLIENT_UNRECLAIMABLE_PCT) => 8 << 30,
            gem::pct_of(199, gem::CLIENT_UNRECLAIMABLE_PCT) => 99,
            gem::pct_of(100 * page, gem::UNRECLAIMABLE_PCT) => 67 * page);
        let ledger = ok!(Arc::new(gem::Ledger::new(67 * page, 50 * page), GFP_KERNEL));
        let (a, b) = (ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL)),
            ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL)));
        let a1 = ok!(gem::MemReservation::user(&ledger, 50 * page, &a));
        assert_eq!(ledger.refused_count(), 0);
        let client_ref = gem::MemReservation::user_checked(&ledger, page, &a).err();
        assert_eq!(
            client_ref,
            Some(gem::Refusal {
                bytes: page,
                used: 50 * page,
                limit: 50 * page,
                kernel: None,
            })
        );
        assert!(!client_ref.unwrap().is_device());
        assert!(!client_ref.unwrap().overflow());
        assert_eq!(
            gem::MemReservation::user(&ledger, page, &a).err(),
            Some(ENOMEM)
        );
        assert_eq!(ledger.refused_count(), 1);
        assert_eq!(
            (a.unreclaimable(), ledger.totals()),
            (50 * page, (50 * page, 0))
        );
        assert_eq!(a.bytes(), (50 * page, 0));
        let b1 = ok!(gem::MemReservation::user(&ledger, 17 * page, &b));
        let dev_ref = gem::MemReservation::user_checked(&ledger, page, &b).err();
        assert_eq!(
            dev_ref,
            Some(gem::Refusal {
                bytes: page,
                used: 67 * page,
                limit: 67 * page,
                kernel: Some(0),
            })
        );
        assert!(dev_ref.unwrap().is_device());
        assert_eq!(b.unreclaimable(), 17 * page);
        assert_eq!(
            gem::MemReservation::user(&ledger, page, &b).err(),
            Some(ENOMEM)
        );
        assert_eq!(ledger.refused_count(), 2);
        assert_eq!(b.unreclaimable(), 17 * page);
        drop(b1);
        let k = gem::MemReservation::kernel(&ledger, 80 * page);
        eqs!(ledger.totals() => (50 * page, 80 * page), ledger.device_used() => 130 * page);
        let b2 = ok!(gem::MemReservation::user(&ledger, 17 * page, &b));
        eqs!(ledger.totals() => (67 * page, 80 * page), b.unreclaimable() => 17 * page);
        let k2 = gem::MemReservation::kernel(&ledger, page);
        let dev_k_ref = gem::MemReservation::user_checked(&ledger, page, &b).err();
        assert_eq!(
            dev_k_ref,
            Some(gem::Refusal {
                bytes: page,
                used: 67 * page,
                limit: 67 * page,
                kernel: Some(81 * page),
            })
        );
        assert_eq!(
            gem::MemReservation::user(&ledger, page, &b).err(),
            Some(ENOMEM)
        );
        assert_eq!(ledger.refused_count(), 3);
        let ovf = gem::MemReservation::user_checked(&ledger, u64::MAX, &a).err();
        assert!(ovf.is_some());
        assert!(ovf.unwrap().overflow());
        assert_eq!(a.unreclaimable(), 50 * page);
        drop((b, b2, gem::MemReservation::none(), k, k2)); eqs!(ledger.totals() => (50 * page, 0));
        drop(a1); eqs!(ledger.totals() => (0, 0), (a.unreclaimable(), a.bytes()) => (0, (0, 0)));
    }

    #[test]
    fn test_internal_bo_reservation_enforces_client_limit() {
        use kernel::sync::Arc;
        let pg = chip::PAGE_SIZE as u64;
        let ring = chip::MAX_RING_BYTES as u64;
        let per_queue = ring + pg;
        let ledger = ok!(Arc::new(
            gem::Ledger::new(4 * per_queue, 2 * per_queue),
            GFP_KERNEL,
        ));
        let file = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));
        let (r1_sz, r1) = ok!(gem::internal_bo_reservation(chip::MAX_RING_BYTES as usize, &ledger, &file));
        let (p1_sz, p1) = ok!(gem::internal_bo_reservation(chip::PAGE_SIZE, &ledger, &file));
        let (_r2_sz, r2) = ok!(gem::internal_bo_reservation(chip::MAX_RING_BYTES as usize, &ledger, &file));
        let (_p2_sz, p2) = ok!(gem::internal_bo_reservation(chip::PAGE_SIZE, &ledger, &file));
        eqs!(
            (r1_sz as u64, p1_sz as u64) => (ring, pg),
            (file.unreclaimable(), ledger.totals()) => (2 * per_queue, (2 * per_queue, 0))
        );
        /* A third max-size queue ring exceeds the process client_limit. */
        eqs!(
            gem::internal_bo_reservation(chip::MAX_RING_BYTES as usize, &ledger, &file).err()
                => Some(ENOMEM),
            gem::internal_bo_reservation(0, &ledger, &file).err() => Some(EINVAL),
            file.unreclaimable() => 2 * per_queue
        );
        drop((r1, p1));
        eqs!((file.unreclaimable(), ledger.totals()) => (per_queue, (per_queue, 0)));
        let (_r3_sz, r3) = ok!(gem::internal_bo_reservation(chip::MAX_RING_BYTES as usize, &ledger, &file));
        drop((r2, p2, r3));
        eqs!((file.unreclaimable(), ledger.totals()) => (0, (0, 0)));
    }

    #[test] fn test_classic_priority_order() {
        use fw::{classic_outranked as out, classic_waiter_live as live,
            CLASSIC_WAITER_GRACE_NS as G};
        checks!(out(1, 2, [(2, 1)]), !out(1, 2, [(1, 1)]), !out(1, 2, [(2, 2)]),
            !out(1, 2, [(2, 3)]), !out(1, 1, [(2, 1), (3, 2)]), out(1, 3, [(2, 3), (3, 2)]),
            !out(1, 2, core::iter::empty::<(u32, u8)>()), live(Some(false), 0, 10 * G),
            live(None, 100, 100 + G - 1), !live(None, 100, 100 + G),
            live(Some(true), 100, 100), !live(Some(true), 100, 100 + G));
    }

    #[test]
    fn test_classic_directed_wakeup_no_herd() {
        use fw::{ClassicEngineTrack, ClassicTurn, ClassicWaitKind, CLASSIC_WAITER_GRACE_NS};
        use kernel::dma_fence::{Fence, RawDmaFence};

        let mut tr = ok!(ClassicEngineTrack::new());
        let slot1 = stamp_slot!(1);
        let (f1, _) = ok!(slot1.push(true));
        ok!(tr.note_compute_for_test(1, f1.clone(), false));

        // 8 queues (VMs 2..=9) wait behind VM 1's active compute fence.
        let mut gates: [Option<Fence>; 8] = [const { None }; 8];
        let mut now = 1_000_000u64;
        for (i, slot) in gates.iter_mut().enumerate() {
            let q = (i + 2) as u32;
            let g = ok!(tr.register_waiter(
                ClassicTurn { queue: q, prio: 1 },
                q,
                ClassicWaitKind::Compute { rt: false },
                Some(f1.clone()),
                now,
            ));
            checks!(!shim::fence_is_signaled(g.raw()), g.raw() != f1.raw());
            *slot = Some(g);
            now += 1_000;
        }
        eqs!(tr.waiter_count_for_test() => 8);
        // Active fence still unsignaled -> 0 wakeups.
        checks!(tr.take_next_wake(now).is_none());

        // Retire f1: strictly ONE waiter (earliest FIFO, queue 2) wakes!
        eqs!(slot1.retire_hardirq(1, 1) => 1);
        let w2 = ok!(tr.take_next_wake(now));
        eqs!(w2.raw() => ok!(gates[0].as_ref()).raw());
        w2.signal();
        checks!(shim::fence_is_signaled(ok!(gates[0].as_ref()).raw()));
        for g in gates[1..].iter().flatten() {
            checks!(!shim::fence_is_signaled(g.raw()));
        }
        // Second wake while queue 2 is inside its woken grace window wakes NOBODY.
        checks!(tr.take_next_wake(now + 10_000).is_none());

        // If queue 2 cancels/forgets without submitting, baton passes immediately to queue 3!
        let (own, next) = tr.forget_waiter(2, now + 20_000);
        checks!(own.is_none());
        let w3 = ok!(next);
        eqs!(w3.raw() => ok!(gates[1].as_ref()).raw());
        w3.signal();
        for g in gates[2..].iter().flatten() {
            checks!(!shim::fence_is_signaled(g.raw()));
        }

        // A high-priority waiter (prio 0, queue 20) jumps ahead of prio-1 waiters (4..=9)
        // once queue 3 expires past CLASSIC_WAITER_GRACE_NS.
        let g_hi = ok!(tr.register_waiter(
            ClassicTurn { queue: 20, prio: 0 },
            20,
            ClassicWaitKind::Compute { rt: false },
            None,
            now + 30_000,
        ));
        let later = now + 20_000 + CLASSIC_WAITER_GRACE_NS;
        let w_hi = ok!(tr.take_next_wake(later));
        eqs!(w_hi.raw() => g_hi.raw());
        w_hi.signal();

        // Non-mesh render concurrency: VM 30 active non-mesh render lets VM 31 non-mesh
        // render wake while compute waiters stay asleep.
        let mut drained: [Option<Fence>; 16] = [const { None }; 16];
        let _ = tr.drain_all_gates(&mut drained);
        let slot_r = stamp_slot!(2);
        let (fr, _) = ok!(slot_r.push(false));
        ok!(tr.note_render_for_test(30, fr.clone(), false, false));
        let g_comp = ok!(tr.register_waiter(
            ClassicTurn { queue: 32, prio: 1 },
            32,
            ClassicWaitKind::Compute { rt: false },
            None,
            later + 2_000,
        ));
        let g_rend = ok!(tr.register_waiter(
            ClassicTurn { queue: 31, prio: 1 },
            31,
            ClassicWaitKind::Render { mesh: false, initbm: false },
            None,
            later + 3_000,
        ));
        let w_r = ok!(tr.take_next_wake(later + 4_000));
        eqs!(w_r.raw() => g_rend.raw());
        w_r.signal();
        checks!(
            !shim::fence_is_signaled(g_comp.raw()),
            shim::fence_is_signaled(g_rend.raw())
        );
        eqs!(slot_r.retire_hardirq(1, 1) => 1);
    }

    #[test]
    fn test_classic_waiter_broadcast_fallback() {
        use fw::{ClassicEngineTrack, ClassicTurn, ClassicWaitKind};
        use kernel::dma_fence::{Fence, RawDmaFence};

        let mut tr = ok!(ClassicEngineTrack::new());
        let slot1 = stamp_slot!(3);
        let (f1, _) = ok!(slot1.push(true));
        ok!(tr.note_compute_for_test(1, f1.clone(), false));

        // 8 waiters + an initbm drain holder, all blocked behind unsignaled f1.
        let mut gates: [Option<Fence>; 8] = [const { None }; 8];
        tr.hold_drain(ClassicTurn { queue: 10, prio: 1 }, Some(f1.clone()), 1_000);
        for (i, slot) in gates.iter_mut().enumerate() {
            let q = (i + 10) as u32;
            let g = ok!(tr.register_waiter(
                ClassicTurn { queue: q, prio: 1 },
                q,
                ClassicWaitKind::Compute { rt: false },
                None,
                1_000 + i as u64,
            ));
            checks!(!shim::fence_is_signaled(g.raw()));
            *slot = Some(g);
        }
        eqs!(tr.waiter_count_for_test() => 8);

        // Simulate reset / error / S2R / shutdown broadcast while f1 is still unsignaled.
        let mut total = 0usize;
        loop {
            let mut batch: [Option<Fence>; 4] = [const { None }; 4];
            let n = tr.drain_all_gates(&mut batch);
            for f in batch[..n].iter().flatten() {
                f.signal();
            }
            total += n;
            if n < batch.len() { break; }
        }
        eqs!(total => 8, tr.waiter_count_for_test() => 0);
        checks!(!tr.drain_holder(99, 2_000));
        for g in gates.iter().flatten() {
            checks!(shim::fence_is_signaled(g.raw()));
        }
        eqs!(slot1.retire_hardirq(1, 1) => 1);
    }

    #[test]
    fn test_classic_grace_expiry_when_idle() {
        use fw::{ClassicEngineTrack, ClassicTurn, ClassicWaitKind, CLASSIC_WAITER_GRACE_NS};
        use kernel::dma_fence::{Fence, RawDmaFence};

        let mut tr = ok!(ClassicEngineTrack::new());
        let slot1 = stamp_slot!(4);
        let (f1, _) = ok!(slot1.push(true));
        ok!(tr.note_compute_for_test(1, f1.clone(), false));

        let now = 10_000_000u64;
        let g2 = ok!(tr.register_waiter(
            ClassicTurn { queue: 2, prio: 1 },
            2,
            ClassicWaitKind::Compute { rt: false },
            Some(f1.clone()),
            now,
        ));
        let g3 = ok!(tr.register_waiter(
            ClassicTurn { queue: 3, prio: 1 },
            3,
            ClassicWaitKind::Compute { rt: false },
            Some(f1.clone()),
            now + 1_000,
        ));
        // While fence f1 is in flight, sleeping waiters exist but no grace timer is needed.
        checks!(tr.has_pending_waiters(), tr.next_grace_delay_ns(now + 2_000).is_none());

        // Hardware drains to in_flight == 0: Q2 wakes, Q3 sleeps behind Q2's grace window.
        eqs!(slot1.retire_hardirq(1, 1) => 1);
        let mut wakes: [Option<Fence>; 8] = [const { None }; 8];
        let t1 = now + 5_000;
        let (n, delay) = tr.take_next_wakes(t1, &mut wakes);
        eqs!(n => 1, delay => Some(CLASSIC_WAITER_GRACE_NS));
        let w2 = ok!(wakes[0].take());
        eqs!(w2.raw() => g2.raw());
        w2.signal();
        checks!(
            shim::fence_is_signaled(g2.raw()),
            !shim::fence_is_signaled(g3.raw()),
            tr.has_pending_waiters()
        );

        // Mid-grace: Q2 still live, Q3 stays asleep and timer predicate reports remaining grace.
        let half = t1 + CLASSIC_WAITER_GRACE_NS / 2;
        let (n, delay) = tr.take_next_wakes(half, &mut wakes);
        eqs!(n => 0, delay => Some(CLASSIC_WAITER_GRACE_NS - CLASSIC_WAITER_GRACE_NS / 2));
        checks!(!shim::fence_is_signaled(g3.raw()), tr.has_pending_waiters());

        // Once now >= Q2.since + CLASSIC_WAITER_GRACE_NS while in_flight == 0, Q3 wakes and
        // no sleeping waiters remain so the timer stops cleanly.
        let exp = t1 + CLASSIC_WAITER_GRACE_NS;
        let (n, delay) = tr.take_next_wakes(exp, &mut wakes);
        eqs!(n => 1, delay => None);
        let w3 = ok!(wakes[0].take());
        eqs!(w3.raw() => g3.raw());
        w3.signal();
        checks!(
            shim::fence_is_signaled(g3.raw()),
            !tr.has_pending_waiters(),
            tr.next_grace_delay_ns(exp).is_none()
        );
        let (own, n, delay) = tr.forget_waiter_batch(3, exp + 1_000, &mut wakes);
        checks!(own.is_none());
        eqs!(n => 0, delay => None, tr.waiter_count_for_test() => 0);

        // Same idle grace-expiry path for a woken initbm drain_for holder.
        let slot2 = stamp_slot!(5);
        let (f2, _) = ok!(slot2.push(false));
        ok!(tr.note_render_for_test(1, f2.clone(), false, false));
        let t2 = exp + 10_000;
        let initbm_turn = ClassicTurn { queue: 10, prio: 1 };
        tr.hold_drain(initbm_turn, Some(f2.clone()), t2);
        let g_initbm = ok!(tr.register_waiter(
            initbm_turn,
            10,
            ClassicWaitKind::Render { mesh: false, initbm: true },
            Some(f2.clone()),
            t2,
        ));
        let g4 = ok!(tr.register_waiter(
            ClassicTurn { queue: 11, prio: 1 },
            11,
            ClassicWaitKind::Compute { rt: false },
            None,
            t2 + 500,
        ));
        eqs!(slot2.retire_hardirq(1, 1) => 1);
        let t3 = t2 + 1_000;
        let (n, delay) = tr.take_next_wakes(t3, &mut wakes);
        eqs!(n => 1, delay => Some(CLASSIC_WAITER_GRACE_NS));
        let wi = ok!(wakes[0].take());
        eqs!(wi.raw() => g_initbm.raw());
        wi.signal();
        checks!(!shim::fence_is_signaled(g4.raw()), tr.has_pending_waiters());

        let (n, delay) = tr.take_next_wakes(t3 + CLASSIC_WAITER_GRACE_NS, &mut wakes);
        eqs!(n => 1, delay => None);
        let w4 = ok!(wakes[0].take());
        eqs!(w4.raw() => g4.raw());
        w4.signal();
        checks!(
            shim::fence_is_signaled(g4.raw()),
            !tr.has_pending_waiters(),
            !tr.drain_holder(99, t3 + CLASSIC_WAITER_GRACE_NS)
        );
    }

    #[test]
    fn test_classic_reblock_baton_pass() {
        use fw::{ClassicEngineTrack, ClassicTurn, ClassicWaitKind, CLASSIC_WAITER_GRACE_NS};
        use kernel::dma_fence::{Fence, RawDmaFence};

        let mut tr = ok!(ClassicEngineTrack::new());
        let mut wakes: [Option<Fence>; 8] = [const { None }; 8];

        // 1. ClassicSlot re-block: woken Q2 forgets and wakes Q3 immediately without grace wait.
        let slot1 = stamp_slot!(6);
        let (f1, _) = ok!(slot1.push(true));
        ok!(tr.note_compute_for_test(1, f1.clone(), false));
        let now = 20_000_000u64;
        let g2 = ok!(tr.register_waiter(
            ClassicTurn { queue: 2, prio: 1 },
            2,
            ClassicWaitKind::Render { mesh: false, initbm: false },
            Some(f1.clone()),
            now,
        ));
        let g3 = ok!(tr.register_waiter(
            ClassicTurn { queue: 3, prio: 1 },
            3,
            ClassicWaitKind::Compute { rt: false },
            Some(f1.clone()),
            now + 1_000,
        ));
        eqs!(slot1.retire_hardirq(1, 1) => 1);
        let (n, delay) = tr.take_next_wakes(now + 2_000, &mut wakes);
        eqs!(n => 1, delay => Some(CLASSIC_WAITER_GRACE_NS));
        let w2 = ok!(wakes[0].take());
        eqs!(w2.raw() => g2.raw());
        w2.signal();
        checks!(!shim::fence_is_signaled(g3.raw()));

        let (own, n, delay) = tr.forget_waiter_batch(2, now + 3_000, &mut wakes);
        checks!(own.is_none());
        eqs!(n => 1, delay => None);
        let w3 = ok!(wakes[0].take());
        eqs!(w3.raw() => g3.raw());
        w3.signal();
        checks!(shim::fence_is_signaled(g3.raw()), !tr.has_pending_waiters());
        let _ = tr.forget_waiter_batch(3, now + 4_000, &mut wakes);

        // 2. vm_pipe_blocker re-block: woken Q20 (VM 2, pipe_b) hits same-VM pipe limit and
        //    immediately passes the baton to sleeping Q21 (VM 2, pipe_a).
        let slot_a = stamp_slot!(7);
        let (f_other, _) = ok!(slot_a.push(true));
        ok!(tr.note_compute_for_test(1, f_other.clone(), false));
        let g20 = ok!(tr.register_waiter(
            ClassicTurn { queue: 20, prio: 1 },
            2,
            ClassicWaitKind::Compute { rt: false },
            Some(f_other.clone()),
            now + 10_000,
        ));
        let g21 = ok!(tr.register_waiter(
            ClassicTurn { queue: 21, prio: 1 },
            2,
            ClassicWaitKind::Compute { rt: false },
            Some(f_other.clone()),
            now + 11_000,
        ));
        eqs!(slot_a.retire_hardirq(1, 1) => 1);
        let (n, _) = tr.take_next_wakes(now + 12_000, &mut wakes);
        eqs!(n => 1);
        let w20 = ok!(wakes[0].take());
        eqs!(w20.raw() => g20.raw());
        w20.signal();
        checks!(!shim::fence_is_signaled(g21.raw()));

        let slot_pipe = stamp_slot!(8);
        let (f_pipe_a, _) = ok!(slot_pipe.push(true));
        let pipe_a = shim::fence_context_seqno(f_pipe_a.raw()).0;
        let pipe_b = pipe_a.wrapping_add(1);
        ok!(tr.note_compute_for_test(2, f_pipe_a.clone(), false));
        let local = ok!(tr.compute_local_blocker(2, pipe_b, false, 1, now));
        eqs!(ok!(local).raw() => f_pipe_a.raw());
        let (own, n, delay) = tr.forget_waiter_batch(20, now + 13_000, &mut wakes);
        checks!(own.is_none());
        eqs!(n => 1, delay => None);
        let w21 = ok!(wakes[0].take());
        eqs!(w21.raw() => g21.raw());
        w21.signal();
        checks!(shim::fence_is_signaled(g21.raw()), !tr.has_pending_waiters());
        eqs!(slot_pipe.retire_hardirq(1, 1) => 1);
        let _ = tr.forget_waiter_batch(21, now + 14_000, &mut wakes);

        // 3. rt_compute_blocker re-block: woken Q40 (VM 4, RT) hits same-VM non-RT compute
        //    and immediately passes the baton to sleeping Q41 (VM 4, non-RT).
        let slot_b = stamp_slot!(9);
        let (f_other2, _) = ok!(slot_b.push(true));
        ok!(tr.note_compute_for_test(1, f_other2.clone(), false));
        let g40 = ok!(tr.register_waiter(
            ClassicTurn { queue: 40, prio: 1 },
            4,
            ClassicWaitKind::Compute { rt: true },
            Some(f_other2.clone()),
            now + 20_000,
        ));
        let g41 = ok!(tr.register_waiter(
            ClassicTurn { queue: 41, prio: 1 },
            4,
            ClassicWaitKind::Compute { rt: false },
            Some(f_other2.clone()),
            now + 21_000,
        ));
        eqs!(slot_b.retire_hardirq(1, 1) => 1);
        let (n, _) = tr.take_next_wakes(now + 22_000, &mut wakes);
        eqs!(n => 1);
        let w40 = ok!(wakes[0].take());
        eqs!(w40.raw() => g40.raw());
        w40.signal();
        checks!(!shim::fence_is_signaled(g41.raw()));

        let slot_rt = stamp_slot!(10);
        let (f_non_rt, _) = ok!(slot_rt.push(true));
        ok!(tr.note_compute_for_test(4, f_non_rt.clone(), false));
        let local_rt = ok!(tr.compute_local_blocker(4, pipe_b, true, 1, now));
        eqs!(ok!(local_rt).raw() => f_non_rt.raw());
        let (own, n, delay) = tr.forget_waiter_batch(40, now + 23_000, &mut wakes);
        checks!(own.is_none());
        eqs!(n => 1, delay => None);
        let w41 = ok!(wakes[0].take());
        eqs!(w41.raw() => g41.raw());
        w41.signal();
        checks!(shim::fence_is_signaled(g41.raw()), !tr.has_pending_waiters());
        eqs!(slot_rt.retire_hardirq(1, 1) => 1);
    }

    #[test]
    fn test_classic_concurrent_non_mesh_render_batch_wake() {
        use fw::{ClassicEngineTrack, ClassicTurn, ClassicWaitKind, CLASSIC_WAITER_GRACE_NS};
        use kernel::dma_fence::{Fence, RawDmaFence};

        let mut tr = ok!(ClassicEngineTrack::new());
        let slot1 = stamp_slot!(11);
        let (f1, _) = ok!(slot1.push(true));
        ok!(tr.note_compute_for_test(1, f1.clone(), false));

        let now = 30_000_000u64;
        let g2 = ok!(tr.register_waiter(
            ClassicTurn { queue: 2, prio: 1 },
            2,
            ClassicWaitKind::Render { mesh: false, initbm: false },
            Some(f1.clone()),
            now,
        ));
        let g3 = ok!(tr.register_waiter(
            ClassicTurn { queue: 3, prio: 1 },
            3,
            ClassicWaitKind::Compute { rt: false },
            Some(f1.clone()),
            now + 1_000,
        ));
        let g4 = ok!(tr.register_waiter(
            ClassicTurn { queue: 4, prio: 1 },
            4,
            ClassicWaitKind::Render { mesh: false, initbm: false },
            Some(f1.clone()),
            now + 2_000,
        ));
        let g5 = ok!(tr.register_waiter(
            ClassicTurn { queue: 5, prio: 1 },
            5,
            ClassicWaitKind::Render { mesh: true, initbm: false },
            Some(f1.clone()),
            now + 3_000,
        ));
        let g6 = ok!(tr.register_waiter(
            ClassicTurn { queue: 6, prio: 1 },
            6,
            ClassicWaitKind::Render { mesh: false, initbm: false },
            Some(f1.clone()),
            now + 4_000,
        ));

        // Retiring f1 wakes all 3 compatible non-mesh renders in one shot while keeping
        // conflicting compute (Q3) and mesh render (Q5) asleep.
        eqs!(slot1.retire_hardirq(1, 1) => 1);
        let mut wakes: [Option<Fence>; 8] = [const { None }; 8];
        let t1 = now + 10_000;
        let (n, delay) = tr.take_next_wakes(t1, &mut wakes);
        eqs!(n => 3, delay => Some(CLASSIC_WAITER_GRACE_NS));
        eqs!(
            ok!(wakes[0].as_ref()).raw() => g2.raw(),
            ok!(wakes[1].as_ref()).raw() => g4.raw(),
            ok!(wakes[2].as_ref()).raw() => g6.raw()
        );
        for f in wakes[..n].iter_mut().filter_map(Option::take) {
            f.signal();
        }
        checks!(
            shim::fence_is_signaled(g2.raw()),
            shim::fence_is_signaled(g4.raw()),
            shim::fence_is_signaled(g6.raw()),
            !shim::fence_is_signaled(g3.raw()),
            !shim::fence_is_signaled(g5.raw()),
            tr.has_pending_waiters()
        );

        // Once the render grace expires, strictly ONE exclusive waiter (Q3) wakes; Q5 sleeps.
        let t2 = t1 + CLASSIC_WAITER_GRACE_NS;
        let (n, delay) = tr.take_next_wakes(t2, &mut wakes);
        eqs!(n => 1, delay => Some(CLASSIC_WAITER_GRACE_NS));
        let w3 = ok!(wakes[0].take());
        eqs!(w3.raw() => g3.raw());
        w3.signal();
        checks!(
            shim::fence_is_signaled(g3.raw()),
            !shim::fence_is_signaled(g5.raw()),
            tr.has_pending_waiters()
        );

        // Passing baton from Q3 wakes Q5 and clears all pending waiters.
        let (own, n, delay) = tr.forget_waiter_batch(3, t2 + 1_000, &mut wakes);
        checks!(own.is_none());
        eqs!(n => 1, delay => None);
        let w5 = ok!(wakes[0].take());
        eqs!(w5.raw() => g5.raw());
        w5.signal();
        checks!(shim::fence_is_signaled(g5.raw()), !tr.has_pending_waiters());
    }

    #[test] fn test_m5_install_never_waits_in_kick() {
        use queue::{consume_wait as wait, ConsumeWait as W};
        const B: u64 = 1_000_000;
        for (done, kick, elapsed, exp) in [
            (true, true, 0, W::Proceed), (true, false, 0, W::Proceed),
            (true, false, B, W::Proceed), (false, true, 0, W::KeepForWorker),
            (false, true, B, W::KeepForWorker), (false, true, u64::MAX, W::KeepForWorker),
            (false, false, 0, W::RetryLater), (false, false, B - 1, W::RetryLater),
            (false, false, B, W::TimedOut), (false, false, u64::MAX, W::TimedOut),
        ] { eqs!(wait(done, kick, elapsed, B) => exp); }
    }

    #[test] fn test_m5_install_retry_on_event_pass() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use kernel::dma_fence::RawDmaFence;
        use kernel::time::{delay::fsleep, Delta};
        use queue::{install_slice_ns as slice, ADMISSION_SLICE_NS as S};
        eqs!(slice(0, 10 * S) => S, slice(10 * S - 3, 10 * S) => 3, slice(0, S / 2) => S / 2);
        /// # Safety
        /// `ctx` points to the test's `AtomicU32`, which outlives the backlog.
        unsafe extern "C" fn ran(ctx: *mut core::ffi::c_void) {
            // SAFETY: `ctx` is the test's counter, which outlives the backlog.
            unsafe { &*ctx.cast::<AtomicU32>() }.fetch_add(1, Ordering::AcqRel);
        }
        /// # Safety
        /// `ctx` points to the test's `shim::Progress`, which outlives the work item.
        unsafe extern "C" fn pass(ctx: *mut core::ffi::c_void) {
            // SAFETY: `ctx` is the test's progress object, which outlives the work item.
            unsafe { &*ctx.cast::<shim::Progress>() }.notify();
        }
        let (runs, p) = (AtomicU32::new(0), ok!(shim::Progress::new()));
        let b = ok!(shim::Backlog::new(ran, (&raw const runs).cast_mut().cast()));
        const LONG: u64 = 1_000_000_000_000;
        let wait_runs = |want: u32| {
            for _ in 0..1000 {
                if runs.load(Ordering::Acquire) >= want { break; }
                fsleep(Delta::from_millis(1));
            }
            eqs!(runs.load(Ordering::Acquire) => want);
        };
        let seen = p.observe(); p.notify(); checks!(matches!(p.wait(seen, LONG), Ok(None)));
        let seen = p.observe();
        let f = ok!(ok!(p.wait(seen, LONG)));
        checks!(b.arm(0, &f)); fsleep(Delta::from_millis(5));
        eqs!(runs.load(Ordering::Acquire) => 0);
        let g = p.wait(seen, LONG);
        checks!(!shim::fence_is_signaled(f.raw()), matches!(&g, Ok(Some(g)) if g.raw() == f.raw()));
        p.notify(); checks!(shim::fence_is_signaled(f.raw())); wait_runs(1);
        let pw = shim::work_alloc(pass, (&raw const p).cast_mut().cast());
        checks!(!pw.is_null()); if pw.is_null() { return; }
        let k = p.wait(p.observe(), LONG);
        checks!(matches!(k, Ok(Some(_))));
        if let Ok(Some(k)) = k {
            checks!(b.arm(0, &k), shim::work_queue(pw), shim::fence_wait(k.raw(), 1000).is_ok());
            wait_runs(2);
        }
        shim::work_disable(pw); shim::work_destroy(pw);
        let h = ok!(ok!(p.wait(p.observe(), 1_000_000)));
        checks!(shim::fence_wait(h.raw(), 1000).is_ok());
    }

    /// A completion event, handled as the mailbox's interrupt handler does it.
    #[test] fn test_sksm_event_in_mailbox_irq() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use kernel::dma_fence::RawDmaFence;
        struct Event {
            slot: kernel::sync::Arc<fence::StampSlot>, stamp: u64, progress: shim::Progress,
            retired: AtomicU32,
        }
        /// # Safety
        /// `ctx` points to the test's `Event`, which outlives the call.
        unsafe extern "C" fn handle(ctx: *mut core::ffi::c_void) {
            // SAFETY: `ctx` is the test's event, which outlives the call.
            let e = unsafe { &*ctx.cast::<Event>() };
            shim::allow_spinlocks(|| {
                e.retired.store(e.slot.retire_hardirq(e.stamp, 1), Ordering::Release);
                e.progress.notify();
            });
        }
        // There the mailbox's interrupt thread calls the driver.
        if cfg!(CONFIG_PREEMPT_RT) { return; }
        let (slot, progress) = (stamp_slot!(1), ok!(shim::Progress::new()));
        let (done, stamp) = ok!(slot.push(true));
        let out = ok!(shim::OutFence::new()).arm(&[done.raw()], None);
        let pass = ok!(ok!(progress.wait(progress.observe(), 1_000_000_000_000)));
        let e = Event { slot, stamp, progress, retired: AtomicU32::new(0) };
        // SAFETY: `handle` takes an `Event` and does not sleep.
        let ran = unsafe { shim::mbox_irq_selftest(handle, (&raw const e).cast_mut().cast()) };
        eqs!(ran => Ok(()), e.retired.load(Ordering::Acquire) => 1);
        for f in [&done, &out, &pass] { checks!(shim::fence_is_signaled(f.raw())); }
    }

    #[test] fn test_classic_lease_on_worker() {
        use fw::{classic_pair_pick as pick, classic_pair_ready as ready, pair_lease, PairLease::*};
        use vm::classic_ready_inline as inline;
        const U: u64 = 7;
        eqs!(ready(&[Owned(0)], U) => Some(0), ready(&[Owned(U)], U) => Some(0),
            ready(&[New], U) => None, ready(&[Owned(3)], U) => None,
            ready(&[Taken, New, Owned(3)], U) => None,
            ready(&[New, Owned(3), Owned(0)], U) => Some(2),
            pair_lease(None) => New, pair_lease(Some(0)) => Owned(0),
            pair_lease(Some(3)) => Owned(3), pick(&[New, Owned(3)], U) => Some((0, false)),
            pick(&[Owned(3), New], U) => Some((0, true)), pick(&[Taken, Taken], U) => None);
        checks!(inline(true, true, false), !inline(true, false, false),
            !inline(false, false, false));
    }

    #[test] fn test_classic_cached_pair_trim() {
        use fw::{cached_pair_step as step, CachedPairStep::*, CLASSIC_RENDER_TRIM_IDLE as TRIM};
        use kernel::time::Delta;
        use vm::CLASSIC_REINIT_IDLE as REINIT;
        let ms = Delta::from_millis;
        let clean = |idle: i64| Some((0u64, ms(idle)));
        let dirty = |idle: Delta| Some((7u64, idle));
        eqs!(TRIM => ms(5000), step(&[], true) => Wait(None),
            step(&[None, None], true) => Wait(None),
            step(&[clean(60_000)], true) => Trim(0),
            step(&[None, clean(60_000)], true) => Trim(1),
            step(&[clean(0), clean(4000)], true) => Wait(Some(ms(1000))),
            step(&[clean(0), clean(5000)], true) => Trim(1),
            step(&[clean(9000), None, clean(6000), clean(7000)], true) => Trim(2),
            step(&[clean(0), clean(6000)], false) => Wait(Some(TRIM)),
            step(&[clean(0), clean(1000)], false) => Wait(Some(ms(4000))),
            step(&[dirty(ms(0))], true) => Wait(Some(REINIT)),
            step(&[dirty(REINIT)], false) => Scrub(0),
            step(&[dirty(TRIM), clean(9000)], true) => Scrub(0),
            step(&[clean(0), clean(9000), dirty(REINIT)], true) => Scrub(2),
            step(&[dirty(REINIT - ms(1)), clean(0), clean(4999)], true) => Wait(Some(ms(1))));
    }

    #[test] fn test_classic_warm_pair_release() {
        use fw::{cached_pair_step as step, CachedPairStep::*, PairLease};
        use kernel::time::Delta;
        let ms = Delta::from_millis;
        let clean = |idle| Some((0u64, ms(idle)));
        eqs!(fw::WARM_POOL_IDLE => ms(30_000),
            step(&[clean(29_999), clean(200)], true) => Wait(Some(ms(1))),
            fw::classic_pair_pick(&[PairLease::Taken, PairLease::Owned(0)], 42) => Some((1, false)),
            step(&[None, None], true) => Wait(None),
            step(&[None, Some((42, vm::CLASSIC_REINIT_IDLE))], true) => Scrub(1),
            step(&[None, clean(50)], true) => Wait(Some(ms(29_950))),
            step(&[None, clean(29_999)], true) => Wait(Some(ms(1))),
            step(&[None, clean(30_000)], false) => Wait(Some(fw::CLASSIC_RENDER_TRIM_IDLE)),
            step(&[None, clean(30_000)], true) => Trim(1),
            step(&[None, None], true) => Wait(None));
    }

    #[test] fn test_classic_reclaim_shared_render_pair() {
        let prep = ok!(KBox::pin_init(kernel::new_mutex!(()), GFP_KERNEL));
        let slot = ok!(KBox::pin_init(kernel::new_mutex!(None::<(bool, bool)>), GFP_KERNEL));
        let drained = || vm::classic_render_drained(&prep, &slot, |&(ta, fs)| ta && fs);
        checks!(drained());
        for state in [(true, false), (false, true), (true, true)] {
            *slot.lock() = Some(state);
            eqs!(drained() => state.0 && state.1);
        }
        let pair = slot.lock();
        checks!(!drained());
        drop(pair);
        // Last queue dropped its count and took the pipe, but has not yet
        // published whether it needed to quarantine the VM.
        let guard = prep.lock();
        *slot.lock() = None;
        checks!(!drained());
        drop(guard);
        checks!(drained());
    }

    #[test] fn test_classic_open_pair_step() {
        use kernel::time::Delta;
        use vm::OpenPairStep::{self, *};
        let ms = Delta::from_millis;
        let step = |pool, since| OpenPairStep::new(pool, ms(since), fw::WARM_POOL_IDLE);
        eqs!(step(false, 60_000) => Skip, step(true, 0) => Wait(ms(30_000)),
            step(true, 29_999) => Wait(ms(1)), step(true, 30_000) => Trim,
            Skip.earliest(Skip) => Skip, Skip.earliest(Wait(ms(7))) => Wait(ms(7)),
            Wait(ms(7)).earliest(Skip) => Wait(ms(7)),
            Wait(ms(7)).earliest(Wait(ms(3))) => Wait(ms(3)));
    }

    #[test] fn test_classic_hold_idle_pair() {
        use vm::{hold_idle_pair as hold, Residency};
        let gate = Residency::new();
        let prep = ok!(KBox::pin_init(kernel::new_mutex!(()), GFP_KERNEL));
        // A submit that has prepared the pair and not yet published on it holds a lease.
        let submit = ok!(gate.enter(|| Err(EINVAL)));
        checks!(hold(&gate, &prep, || true).is_none(), !gate.closed());
        drop(submit);
        // A pair with work, or one being prepared or returned, stays.
        checks!(hold(&gate, &prep, || false).is_none(), !gate.closed());
        let preparing = prep.lock();
        checks!(hold(&gate, &prep, || true).is_none(), !gate.closed());
        drop(preparing);
        // Submits wait at the gate during the check, and for the preparation lock after it.
        let held = hold(&gate, &prep, || gate.closed());
        checks!(held.is_some(), !gate.closed(), prep.try_lock().is_none());
        drop(held);
        checks!(prep.try_lock().is_some());
        // Buffers evicted earlier are still to be restored by the next submit.
        eqs!(gate.close_idle() => Some(true));
        checks!(hold(&gate, &prep, || true).is_some(), gate.closed());
    }

    #[test] fn test_classic_kick_during_preparation() {
        use core::sync::atomic::{AtomicBool, Ordering};
        use vm::{kick_lease, prepare_unlocked};
        let m = ok!(KBox::pin_init(kernel::new_mutex!(None::<u32>), GFP_KERNEL));
        let prep = AtomicBool::new(false);
        eqs!(kick_lease(&m, &prep, |s| s.is_some()) => Some(false));
        let (mut free, mut kick) = (false, Some(true));
        let r = prepare_unlocked(&m, &prep, |s| s.is_none(), |taken| {
            free = m.try_lock().is_some();
            kick = kick_lease(&m, &prep, |s| s.is_some());
            (Some(taken.map_or(1, |t| t + 1)), Ok(()))
        }, |s| if s.is_some() { Ok(()) } else { Err(ENODEV) });
        checks!(free, !prep.load(Ordering::Acquire));
        eqs!(kick => None, r => Ok(()), kick_lease(&m, &prep, |s| *s) => Some(Some(1)));
        let (mut done, mut marked) = (false, true);
        let r = prepare_unlocked(&m, &prep, |s| s.is_none(),
            |t| { done = true; (t, Ok(())) },
            |_| { marked = prep.load(Ordering::Acquire); Ok(()) });
        checks!(!done, !marked);
        eqs!(r => Ok(()));
        *m.lock() = None;
        let r = prepare_unlocked(
            &m, &prep, |s| s.is_none(), |_| (Some(5), Err(ENOMEM)), |_| Ok(()),
        );
        checks!(!prep.load(Ordering::Acquire));
        eqs!(r => Err(ENOMEM), *m.lock() => Some(5));
    }

    #[test] fn test_classic_recovery_scrub_on_worker() {
        use vm::{classic_ready_inline as inline, classic_recovery_scrub as pending};
        checks!(!pending(3, 3, 3), inline(true, true, pending(3, 3, 3)), pending(3, 3, 4),
            !inline(true, true, pending(3, 3, 4)), !inline(true, false, pending(3, 3, 4)),
            !pending(3, 4, 4), inline(true, true, pending(3, 4, 4)),
            !pending(4, 3, 4), pending(3, 4, 5));
    }

    #[test] fn test_sksm_slot_reuse_on_worker() {
        use queue::{consume_wait as w, sksm_item_consumed as c, ConsumeWait as W,
            SLOT_REUSE_LIMIT_NS as B};
        checks!(c(10, 6, 5), !c(10, 6, 8));
        eqs!(w(c(10, 6, 5), true, 0, B) => W::Proceed, w(c(10, 6, 5), false, B, B) => W::Proceed,
            w(c(10, 6, 8), true, 0, B) => W::KeepForWorker,
            w(c(10, 6, 8), true, 2 * B, B) => W::KeepForWorker,
            w(c(10, 6, 8), false, B - 1, B) => W::RetryLater,
            w(c(10, 6, 8), false, B, B) => W::TimedOut, B => 500_000_000);
    }

    #[test] fn test_kept_gate_error_is_not_the_commands() {
        use kernel::dma_fence::RawDmaFence;
        use queue::next_wait;
        let slot = stamp_slot!(6);
        let (pending, _) = ok!(slot.push(true));
        let failed_gate = ok!(shim::OutFence::new()).arm(&[core::ptr::null_mut()], Some(EIO));
        let failed_input = ok!(shim::OutFence::new()).arm(&[core::ptr::null_mut()], Some(EIO));
        checks!(shim::fence_is_signaled(failed_gate.raw()));
        let (mut gate, mut waits, mut failed) = (Some(pending.clone()), KVec::new(), false);
        eqs!(next_wait(&mut gate, &mut waits, &mut failed).map(|f| f.raw()) => Some(pending.raw()));
        checks!(!failed);
        gate = Some(failed_gate);
        checks!(next_wait(&mut gate, &mut waits, &mut failed).is_none(), gate.is_none(), !failed,
            waits.push(failed_input, GFP_KERNEL).is_ok(),
            next_wait(&mut gate, &mut waits, &mut failed).is_none(), waits.is_empty(), failed);
        slot.abort_all(ECANCELED);
    }

    #[test] fn test_kept_kicks_unbounded() {
        let mut f: crate::queue::Fifo<u32> = crate::queue::Fifo::new();
        let push = |f: &mut crate::queue::Fifo<u32>, v| {
            ok!(f.reserve()); checks!(f.push_back(v).is_ok());
        };
        checks!(f.is_empty(), f.pop_front().is_none());
        for i in 0..1000u32 { push(&mut f, i); }
        for i in 0..500u32 { eqs!(f.pop_front() => Some(i)); }
        f.put_back(499); eqs!(f.first().copied() => Some(499));
        if let Some(v) = f.first_mut() { *v = 498; }
        eqs!(f.pop_front() => Some(498));
        for i in 1000..1600u32 { push(&mut f, i); }
        for i in 500..1600u32 { eqs!(f.pop_front() => Some(i)); }
        checks!(f.is_empty()); ok!(f.reserve()); checks!(f.push_front(7).is_ok()); push(&mut f, 8);
        eqs!(f.pop_front() => Some(7), f.pop_front() => Some(8)); checks!(f.is_empty());
    }

    #[test] fn test_requeue_after_drain_keeps_kick() {
        use crate::queue::Fifo;
        let mut f: Fifo<u32> = Fifo::new();
        let push = |f: &mut Fifo<u32>, v| { ok!(f.reserve()); checks!(f.push_back(v).is_ok()); };
        let pop = |f: &mut Fifo<u32>, v| { ok!(f.reserve()); eqs!(f.pop_front() => Some(v)); };
        let mut next = 0u32;
        for _ in 0..8 { push(&mut f, next); next += 1; }
        for i in 0..200u32 { pop(&mut f, i); push(&mut f, next); next += 1; }
        for i in 200..207u32 { pop(&mut f, i); }
        pop(&mut f, 207); checks!(f.is_empty());
        f.put_back(207); checks!(!f.is_empty()); eqs!(f.first().copied() => Some(207));
        push(&mut f, 208); pop(&mut f, 207); pop(&mut f, 208); checks!(f.is_empty());
        f.trim(); checks!(f.is_empty(), f.pop_front().is_none());
        push(&mut f, 209); pop(&mut f, 209); f.put_back(209);
        eqs!(f.first().copied() => Some(209), f.pop_front() => Some(209));
        checks!(f.is_empty());
        push(&mut f, 210); f.trim(); eqs!(f.pop_front() => Some(210));
    }

    fn c4_fence_err(f: &kernel::dma_fence::Fence) -> i32 {
        use kernel::dma_fence::RawDmaFence;
        // SAFETY: `f` holds a live reference to the `dma_fence`.
        unsafe { (*f.raw()).error }
    }
    fn c4_slot_push(
        slot: &fence::StampSlot, comp: bool, times: fence::FwTimes,
    ) -> Option<(kernel::dma_fence::Fence, u64)> {
        Value::value(slot.push_full(&mut Value::value(slot.prepare(comp))?, None, times))
    }
    fn c4_fw_src(qid: u32, ts: u64, vm: u32) -> fence::FwSource {
        fence::FwSource { qid, ts, render: false, vm, gen: 0, has_host_ts: false }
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
    #[test]
    fn test_kept_producer_is_waited_for_in_firmware() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{next_wait, publication_waits as pub_w, settle_inputs as settle, FwWaits};
        use shim::fence_is_signaled as is_sig;
        const VM: u32 = 3;
        let slot = stamp_slot!(6);
        let ((child, _), kept) = (ok!(slot.push(true)), ok!(shim::OutFence::new()).defer());
        fence::export_source(&child, c4_fw_src(6, 0x41, VM));
        shim::out_keep(&kept, VM, 0x1000, 1);
        let (mut fw, mut waits) = (FwWaits::new(), KVec::new());
        checks!(shim::out_published(&kept, VM + 1).is_none(), !fw.adopt(&kept, VM, false),
            ok!(pub_w(&kept, VM, false, &mut waits)));
        let published = ok!(waits.as_slice().first()).clone();
        let (mut inputs, mut failed, mut before) = (KVec::new(), false, KVec::new());
        ok!(inputs.push(kept.clone(), GFP_KERNEL));
        ok!(settle(&mut inputs, &mut before, &mut failed, true, false, &mut fw, VM, 0));
        checks!(!is_sig(published.raw()), !fw.untaken());
        eqs!((before.len(), inputs.len()) => (1, 1));
        shim::out_resolve(&kept, &[child.raw()], None);
        checks!(is_sig(published.raw()), shim::out_published(&kept, VM).is_none());
        let (mut after, mut fw2, mut host) = (KVec::new(), FwWaits::new(), KVec::new());
        ok!(settle(&mut inputs, &mut after, &mut failed, true, false, &mut fw, VM, 0));
        checks!(after.is_empty(), fw.untaken(), !failed);
        ok!(settle(&mut inputs, &mut host, &mut failed, false, false, &mut fw2, VM, 0));
        eqs!((host.len(), inputs.len()) => (1, 0));
        let (dropped, mut waits) = (ok!(shim::OutFence::new()).defer(), KVec::new());
        shim::out_keep(&dropped, VM, 0x1000, 2);
        checks!(ok!(pub_w(&dropped, VM, false, &mut waits)));
        shim::out_resolve(&dropped, &[], Some(ECANCELED));
        let mut gate = None;
        checks!(next_wait(&mut gate, &mut waits, &mut failed).is_none(), failed);
        slot.abort_all(ECANCELED);
    }
    #[test]
    fn test_sksm_wn_claim_on_worker() {
        use queue::{consume_wait as w, wn_wait_on as on, ConsumeWait as W, WnWaitOn as O};
        const B: u64 = 2_000_000_000;
        eqs!(on(Some(false)) => O::Holder, on(Some(true)) => O::NextPass, on(None) => O::NextPass,
            w(false, true, 0, B) => W::KeepForWorker, w(false, true, B, B) => W::KeepForWorker,
            w(false, false, B - 1, B) => W::RetryLater, w(false, false, B, B) => W::TimedOut);
    }
    #[test]
    fn test_sksm_ring_room_on_worker() {
        use queue::{
            consume_wait as w, install_slice_ns as sl, ConsumeWait as W, RING_ROOM_LIMIT_NS as B,
        };
        eqs!(B => 40 * 250_000, w(false, true, 0, B) => W::KeepForWorker,
            w(false, false, B - 1, B) => W::RetryLater, w(false, false, B, B) => W::TimedOut,
            sl(0, B) => B, sl(B - 1_000, B) => 1_000);
    }
    #[test]
    fn test_m5_pool_growth_on_worker() {
        use queue::{pool_wait as pw, PoolWait as P};
        eqs!(pw(true, Some(1u32)) => P::KeepForWorker, pw(true, None::<u32>) => P::KeepForWorker,
            pw(false, Some(1u32)) => P::Retire(1), pw(false, None::<u32>) => P::Grow);
    }
    #[test]
    fn test_m5_killed_in_fence_on_worker() {
        use queue::{fw_settle as s, FwSettle as F};
        eqs!(s(true, 3, 3) => F::Drop, s(true, 2, 3) => F::Drop,
            s(false, 3, 3) => F::Firmware, s(false, 2, 3) => F::Host);
    }
    #[test]
    fn test_ts_barrier_on_worker() {
        use kernel::dma_fence::RawDmaFence;
        use queue::first_unsignalled as first;
        let slot = stamp_slot!(6);
        let (pending, _) = ok!(slot.push(true));
        let done = ok!(shim::OutFence::new()).arm(&[core::ptr::null_mut()], None);
        let fences = [None, Some(done.clone()), Some(pending.clone())];
        eqs!(first(&fences).map(|f| f.raw()) => Some(pending.raw()));
        checks!(shim::fence_is_signaled(done.raw()), first(&[None, Some(done)]).is_none(),
            first(&[]).is_none());
        slot.abort_all(ECANCELED); checks!(first(&fences).is_none());
    }
    #[test]
    fn test_m5_mesh_storage_on_worker() {
        use queue::prepare_on_worker as k;
        checks!(k(false, true), !k(false, false), !k(true, true), !k(true, false));
    }
    #[test]
    fn test_classic_kick_never_maps() {
        use vm::classic_ready_inline as i;
        checks!(i(true, true, false), !i(true, false, false),
            !i(false, false, false), !i(false, true, false));
    }
    #[test]
    fn test_classic_uma_seed_in_place() {
        use vm::classic_uma_seed_qword as q;
        const GVA: u64 = 0x70_0400_0000;
        eqs!(q(false, 0, GVA) => GVA, q(false, 1, GVA) => GVA + 0x1000,
            q(false, 8191, GVA) => GVA + 8191 * 0x1000, q(false, 8192, GVA) => 0,
            q(false, 0x20000 / 8 - 1, GVA) => 0, q(true, 0, GVA) => (1u64 << 61) | GVA,
            q(true, 1, GVA) => 0, q(true, 8, GVA) => (1u64 << 61) | (GVA + 0x20_0000),
            q(true, 15 * 8, GVA) => (1u64 << 61) | (GVA + 15 * 0x20_0000),
            q(true, 16 * 8, GVA) => 0);
    }
    #[test]
    fn test_sksm_target_growth_on_worker() {
        use queue::prepare_on_worker as k;
        checks!(!k(true, true), !k(true, false), k(false, true), !k(false, false));
    }
    #[test]
    fn test_classic_compute_pool_on_worker() {
        use queue::prepare_on_worker as k;
        checks!(k(false, true), !k(false, false), !k(true, true));
    }
    #[test]
    fn test_fw_alloc_zeroed() {
        let p = core::ptr::null_mut();
        let cases = [(chip::PAGE_SIZE, false), (0xc000, false), (0xc000, true), (0x1c000, true)];
        for (sz, wc) in cases {
            for _ in 0..2 {
                let (cpu, pg, h) = ok!(if wc {
                    shim::fw_alloc_wc(p, sz)
                } else {
                    shim::fw_alloc(p, sz)
                });
                // SAFETY: `fw_alloc` maps `sz` bytes at `cpu` until `fw_free(h)`.
                let bytes = unsafe { core::slice::from_raw_parts_mut(cpu, sz) };
                let nz = bytes.iter().filter(|&&b| b != 0).count();
                bytes.fill(0xa5); shim::fw_free(h);
                eqs!(pg.len() => sz.div_ceil(chip::PAGE_SIZE), nz => 0);
            }
        }
    }
    #[test]
    fn test_sksm_pool_scrub_after_restore() {
        let mut p = queue::BulkScrub::default();
        p.mapped(); checks!(!p.usable()); p.fresh(); checks!(p.usable());
        p.mapped(); checks!(!p.usable(), !queue::BulkScrub::default().usable());
    }
    #[test]
    fn test_sksm_render_bulk_scrub_after_restore() {
        let mut b = queue::BulkScrub::default();
        b.mapped(); checks!(!b.usable()); b.fresh(); checks!(b.usable());
        b.mapped(); checks!(!b.usable());
    }
    #[test]
    fn test_sksm_dirty_pools_never_handed_out() {
        let mut b = queue::BulkScrub::default();
        b.mapped(); checks!(!b.usable(), b.pending());
        let g1 = ok!(b.begin()); checks!(!b.usable(), !b.pending(), b.begin().is_none());
        b.finish(g1, true); checks!(b.usable()); b.mapped(); checks!(!b.usable());
        let g2 = ok!(b.begin()); b.dropped(); b.fresh(); checks!(b.usable());
        b.mapped(); b.finish(g2, true); checks!(!b.usable(), b.pending());
        let g3 = ok!(b.begin()); b.finish(g3, false);
        checks!(!b.usable(), !b.pending(), !queue::BulkScrub::default().usable());
    }
    #[test]
    fn test_sksm_render_dirty_bulks_never_handed_out() {
        eqs!(fw::render_checkout_slot(0, 0b10, 0b11) => Some(1),
            fw::render_checkout_slot(0b10, 0b10, 0b11) => Some(0),
            fw::render_checkout_slot(0b11, 0, 0) => Some(2));
        let mut b = queue::BulkScrub::default();
        b.mapped(); let g = ok!(b.begin()); checks!(!b.usable());
        b.finish(g, true); checks!(b.usable()); b.mapped(); checks!(!b.usable());
    }
    #[test]
    fn test_g17p_render_power_on_worker() {
        use queue::{g17p_render_power_waits as w, prepare_on_worker as k};
        checks!(w(None, 2, false), w(Some(1), 2, false), k(!w(None, 2, false), true),
            !k(!w(None, 2, false), false), !w(Some(2), 2, false), !k(!w(Some(2), 2, false), true),
            w(Some(2), 2, true), k(!w(Some(2), 2, true), true));
    }
    #[test]
    fn test_g17p_tvb_growth_on_worker() {
        use queue::{prepare_on_worker as k, tvb_step as st, TvbStep as T};
        eqs!(st(64, 64, true, false, true) => T::Hold, st(80, 64, false, false, true) => T::Hold,
            st(48, 64, true, true, false) => T::Grow { idle: true },
            st(48, 64, false, true, true) => T::Hold, st(48, 64, false, false, false) => T::Defer,
            st(48, 64, false, false, true) => T::Grow { idle: false });
        for s in [T::Hold, T::Defer, T::Grow { idle: true }] {
            let g = matches!(s, T::Grow { .. }); eqs!(k(!g, true) => g); checks!(!k(!g, false));
        }
    }
    #[test]
    fn test_g17p_tvb_auto_growth() {
        use queue::{g17p_tvb_auto_target as t, tvb_auto_step as s, TvbStep as T};
        let base = cmd::G17P_PB_NORMAL_BLOCKS;
        let full = cmd::G17P_PB_MAX_BLOCKS;
        eqs!(cmd::g17p_normal_blocks(0) => base,
            cmd::g17p_normal_blocks(8 << 30) => base,
            cmd::g17p_normal_blocks(16 << 30) => 2048,
            cmd::g17p_normal_blocks(24 << 30) => 3072,
            cmd::g17p_normal_blocks(48 << 30) => full,
            cmd::PbLayout::new_for(false, 48 << 30, false).normal_blocks => full,
            t(0, 48, base) => None, t(96, 48, base) => None, t(97, 48, base) => Some(73),
            t(192, 48, base) => Some(144), t(576, 144, base) => Some(432),
            t(2000, 432, base) => Some(base), t(4000, base, base) => None,
            t(4000, base, full) => Some(3000), t(8000, 3000, full) => Some(full),
            t(8000, full, full) => None,
            s(48, 144, true, false, true) => T::Grow { idle: true },
            s(48, 144, false, false, true) => T::Grow { idle: false },
            s(48, 144, true, true, true) => T::Hold, s(48, 144, true, false, false) => T::Defer,
            s(144, 144, true, false, true) => T::Hold);
        /* Automatic growth leaves a quarter of the grown-target arena free (160 KiB stride). */
        let (arena, stride) = (0x3e00_0000u64, 0x28000u64);
        let r = queue::g17p_tvb_host_room;
        eqs!(r(1000, 48, arena, arena, stride) => 1000,
            r(48, 48, arena, 0, stride) => 48, r(40, 48, arena, 0, stride) => 40,
            r(1000, 48, arena, arena / 4, stride) => 48,
            r(1000, 48, arena, arena / 4 + 10 * stride, stride) => 58,
            r(1000, 48, arena, arena / 4 + 10 * stride - 1, stride) => 57,
            r(6000, 48, arena, arena, stride)
                => 48 + (arena - arena / 4) as usize / stride as usize);
    }
    #[test]
    fn test_mesh_admission_on_worker() {
        use fw::{mesh_behind as mb, MeshAdmission::Behind};
        let (job, other) = (ok!(admission::Job::new()), ok!(admission::Job::new()));
        let ticket = admission::Ticket::new(job.clone());
        checks!(job.fence().is_none(), matches!(mb(job.fence(), true), Some(Behind(None))),
            mb(job.fence(), false).is_none());
        ticket.commit(&shim::fence_stub()); drop(admission::Ticket::new(other.clone()));
        checks!(matches!(mb(job.fence(), true), Some(Behind(Some(_)))),
            matches!(mb(job.fence(), false), Some(Behind(Some(_)))),
            job.wait_committed(0).is_ok(), job.ended(), other.ended(),
            other.wait_committed(0).is_ok());
    }
    #[test]
    fn test_mesh_admission_flushes_before_wait() {
        use admission::{Admission, Job, Ticket};
        use fw::{admit_or_wait as admit, MeshAdmission::{Admitted, Behind}};
        let (slot, key) = (stamp_slot!(3), doorbell(true, 1));
        let (fence, stamp) = ok!(slot.push(false));
        let (theirs, mine) = (ok!(Job::new()), ok!(Job::new()));
        let (mut ticket, mut st) = (Some(Ticket::new(theirs.clone())), Admission::new());
        let mb = FakeMailbox::new();
        let mut db = queue::DoorbellBatch::new(&mb);
        db.publish(key, true);
        /* Nothing in the way, and a KICK that never waits: the ring stays deferred. */
        let r = admit(0, false, || db.flush(), || Ok(st.exclusive(1, &theirs, Job::ended)));
        checks!(matches!(r, Ok(Admitted)));
        let r = admit(0, true, || db.flush(), || Ok(st.exclusive(2, &mine, Job::ended)));
        checks!(matches!(r, Ok(Behind(None))));
        eqs!(mb.rh() => (0, 1));
        /* The other VM commits only once the gate is free: a wait before the flush times out. */
        let mut waits = 0;
        let r = admit(0, false, || {
            waits += 1;
            db.flush();
            if mb.holds.get() == 0 { if let Some(t) = ticket.take() { t.commit(&fence); } }
        }, || Ok(st.exclusive(2, &mine, Job::ended)));
        checks!(matches!(r, Ok(Behind(Some(_)))), !db.is_pending());
        eqs!(waits => 1, mb.rh() => (1, 0), mb.rang(0) => Some((key, 1)));
        /* A committed command has a fence to wait for: no flush either. */
        db.publish(key, true);
        let r = admit(0, false, || db.flush(), || Ok(st.exclusive(2, &mine, Job::ended)));
        checks!(matches!(r, Ok(Behind(Some(_)))), db.is_pending());
        eqs!(slot.retire_hardirq(stamp, 1) => 1);
        let r = admit(0, false, || db.flush(), || Ok(st.exclusive(2, &mine, Job::ended)));
        checks!(matches!(r, Ok(Admitted)), db.is_pending());
        eqs!(mb.rh() => (1, 1));
    }
    #[test]
    fn test_classic_pass_slot_on_worker() {
        use vm::classic_slot_gate as gate;
        checks!(matches!(gate(Some(shim::fence_stub()), true), Some(Some(_))),
            matches!(gate(Some(shim::fence_stub()), false), Some(Some(_))),
            matches!(gate(None, true), Some(None)), gate(None, false).is_none());
    }
    #[test]
    fn test_kick_gate_never_waits_in_a_kick() {
        use fw::{kick_gate_step as s, KickGateStep as K};
        eqs!(s(false, true) => K::Enter, s(false, false) => K::Enter,
            s(true, true) => K::Keep, s(true, false) => K::Wait);
    }
    #[test]
    fn test_classic_ring_room_on_worker() {
        use fw::SubmitRing::Classic;
        use queue::{
            classic_room_rings as r, consume_wait as w, ConsumeWait as W, RING_ROOM_LIMIT_NS as B,
        };
        checks!(r(true) == (Classic(2), None), r(false) == (Classic(1), Some(Classic(0))));
        eqs!(w(false, true, 0, B) => W::KeepForWorker,
            w(false, false, B - 1, B) => W::RetryLater, w(false, false, B, B) => W::TimedOut);
    }
    #[test]
    fn test_mem_chunk_fallback() {
        use shim::{chunk_order as ord, fill_chunks as fill};
        eqs!(ord(1, 6) => 0, ord(64, 6) => 6, ord(63, 6) => 5, ord(100, 0) => 0);
        let run = |pages: usize, max_ok: u32| {
            let (mut seen, mut n) = ([0u32; 16], 0usize);
            let res = fill(pages, 6, |o| {
                if let Some(s) = seen.get_mut(n) { *s = o; }
                n += 1; if o > max_ok { Err(ENOMEM) } else { Ok(()) }
            });
            (res, seen, n)
        };
        let (((c1, s1, _), (c2, s2, n2)), mut tries) = ((run(100, u32::MAX), run(20, 2)), 0u32);
        let failed = fill(64, 6, |_| { tries += 1; Err(EINVAL) });
        eqs!(c1 => Ok(3), &s1[..3] => &[6, 5, 2][..], c2 => Ok(5), n2 => 7,
            &s2[..7] => &[4, 3, 2, 2, 2, 2, 2][..], fill(3, 6, |_| Err(ENOMEM)) => Err(ENOMEM),
            failed => Err(EINVAL), tries => 1);
    }
    #[test]
    fn test_mem_chunk_no_direct_reclaim() {
        for acc in [false, true] {
            for o in 0..=shim::MEM_CHUNK_MAX_ORDER {
                eqs!(shim::mem_chunk_gfp(o, acc) => [o == 0, true, true, acc, o != 0]);
            }
        }
    }
    #[test]
    fn test_mem_alloc_chunks_zeroed() {
        let opts = shim::MemOpts { map: shim::MemMap::WriteBack, max_order: 6, account: true };
        let (live, sz) = (shim::mem_live(), 70 * chip::PAGE_SIZE);
        for _ in 0..2 {
            let (cpu, pg, h) = ok!(shim::mem_alloc(core::ptr::null_mut(), sz, opts));
            eqs!(shim::mem_live() => live + 1);
            // SAFETY: `mem_alloc` maps `sz` bytes at `cpu` until `fw_free(h)`.
            let bytes = unsafe { core::slice::from_raw_parts_mut(cpu, sz) };
            let nz = bytes.iter().filter(|&&b| b != 0).count();
            bytes.fill(0x5a); shim::fw_free(h);
            eqs!(pg.len() => 70, nz => 0, shim::mem_live() => live);
        }
    }
    #[test]
    fn test_pinned_pages_free_order() {
        use core::cell::Cell;
        struct Bulk<'a>(&'a Cell<u32>, &'a Cell<u32>);
        impl Drop for Bulk<'_> {
            fn drop(&mut self) { self.1.set(self.0.get()); self.0.set(self.0.get() + 1); }
        }
        let (step, unmapped, freed) = (Cell::new(1u32), Cell::new(0u32), Cell::new(0u32));
        queue::release_after_unmap(
            || { unmapped.set(step.get()); step.set(step.get() + 1); }, Bulk(&step, &freed));
        let live = shim::mem_live();
        let mem = ok!(kernel::sync::Arc::new(
            ok!(shim::PinnedPages::new(core::ptr::null_mut(), 4 * chip::PAGE_SIZE)), GFP_KERNEL));
        eqs!((unmapped.get(), freed.get()) => (1, 2), shim::mem_live() => live + 1);
        let job = mem.clone();
        queue::release_after_unmap(|| (), mem); eqs!(shim::mem_live() => live + 1);
        drop(job); eqs!(shim::mem_live() => live);
    }
    #[test]
    fn test_pinned_pages_zeroed() {
        let pg = chip::PAGE_SIZE;
        for _ in 0..2 {
            let mem = ok!(shim::PinnedPages::new_mapped(core::ptr::null_mut(), 5 * pg));
            let cpu = ok!(mem.cpu());
            // SAFETY: `new_mapped` maps all `5 * pg` bytes at `cpu` while `mem` lives.
            let at = |i: usize| unsafe { core::ptr::read_volatile(cpu.add(i)) };
            eqs!((0..5 * pg).filter(|&i| at(i) != 0).count() => 0);
            checks!(mem.write(pg - 2, &[0xa5; 4]).is_ok());
            eqs!([at(pg - 2), at(pg - 1), at(pg), at(pg + 1)] => [0xa5; 4]);
            checks!(mem.zero(pg - 1, 2).is_ok());
            eqs!([at(pg - 2), at(pg - 1), at(pg), at(pg + 1)] => [0xa5, 0, 0, 0xa5],
                mem.size() => 5 * pg, ok!(mem.range(pg, 2 * pg)).len() => 2);
            checks!(mem.write(5 * pg - 1, &[1, 2]).is_err(), mem.range(1, pg).is_err(),
                mem.range(4 * pg, 2 * pg).is_err(), mem.write(0, &[0x5a; 64]).is_ok());
        }
    }
    #[test]
    fn test_classic_uma_seed_pinned() {
        use vm::{classic_uma_seed_qword as q, COMPUTE_LIST_BYTES as LB};
        const GVA: u64 = 0x70_0400_0000;
        const SB: usize = 0x2_0000;
        let state = ok!(shim::PinnedPages::new_mapped(core::ptr::null_mut(), SB));
        let list = ok!(shim::PinnedPages::new_mapped(core::ptr::null_mut(), LB));
        checks!(vm::Vm::seed_uma_pool(&state, &list, GVA, rt::classic::BASE_SEEDS).is_ok());
        let (sp, lp) = (ok!(state.cpu()), ok!(list.cpu()));
        // SAFETY: both objects are mapped whole at `sp` and `lp` while they live.
        let qw = |p: *mut u8, i: usize| unsafe {
            core::ptr::read_volatile(p.add(i * 8).cast::<u64>())
        };
        for i in [0, 1, 8191, 8192, SB / 8 - 1] { eqs!(qw(sp, i) => q(false, i, GVA)); }
        for i in [0, 1, 8, 15 * 8, 16 * 8, LB / 8 - 1] { eqs!(qw(lp, i) => q(true, i, GVA)); }
    }
    #[test]
    fn test_wn_words_per_context() {
        let mut table = vm::WnTable::new();
        let contexts = [queue::WnWords::new(), queue::WnWords::new()];
        let (mut newest, mut held) = ([[0u32; 64]; 2], [usize::MAX; 4]);
        for i in 0..(64 * 6 + 5) {
            let c = usize::from(i % 3 == 2);
            let (idx, word) = ok!(ok!(contexts.get(c)).claim_with(|owner, next| table.claim_for(owner, next)));
            let last = ok!(newest.get_mut(c).and_then(|n| n.get_mut(idx)));
            eqs!(idx => (word & 63) as usize);
            checks!(idx < vm::SKSM_WN_COUNT, word >= 0x40, !held.contains(&idx), word > *last);
            *last = word;
            let [oldest, a, b, d] = held; table.release(oldest); held = [a, b, d, idx];
        }
        checks!(ok!(newest.first()).iter().any(|&w| w >= 0x100));
    }
    #[test]
    fn test_build_outside_queue_lock() {
        use queue::{build_unlocked as bu, Built};
        let m = ok!(KBox::pin_init(kernel::new_mutex!(None::<u32>), GFP_KERNEL));
        let (mut free, mut built) = (false, false);
        let r1 = bu(&m, |s| s.is_none().then_some(7u32),
            |w| { free = m.try_lock().is_some(); Ok(w * 2) },
            |s, t| if s.is_none() { *s = Some(t); None } else { Some(t) });
        checks!(free); eqs!(r1 => Ok(Built::Installed), *m.lock() => Some(14));
        let r2 = bu(&m, |s| s.is_none().then_some(1u32),
            |w| { built = true; Ok(w) }, |_, t| Some(t));
        checks!(!built); eqs!(r2 => Ok(Built::Nothing));
        *m.lock() = None;
        let r3 = bu(&m, |s| s.is_none().then_some(3u32),
            |w| { *m.lock() = Some(1); Ok(w) }, |s, t| if s.is_none() { None } else { Some(t) });
        eqs!(r3 => Ok(Built::Returned(3)), *m.lock() => Some(1));
        *m.lock() = None;
        eqs!(bu(&m, |_| Some(0u32), |_| Err::<u32, _>(ENOMEM), |_, t| Some(t)) => Err(ENOMEM),
            *m.lock() => None);
    }
    #[test]
    fn test_classic_pair_zeroed_before_lease() {
        use fw::{classic_pair_pick as p, PairLease::*};
        let (a, b) = (11u64, 22u64);
        eqs!(p(&[Owned(a)], b) => Some((0, true)), p(&[Taken], b) => None,
            p(&[Owned(0)], b) => Some((0, false)),
            p(&[Owned(a), New, Owned(0)], b) => Some((2, false)),
            p(&[Owned(a), Owned(b)], b) => Some((1, false)), p(&[Owned(a)], a) => Some((0, false)),
            p(&[Taken, New, Owned(a)], b) => Some((1, false)),
            p(&[Taken, Owned(a), New], b) => Some((1, true)));
        let mixes: [&[fw::PairLease]; 4] = [&[Owned(a), Taken], &[Taken, Owned(a), Owned(33)],
            &[Owned(a), New], &[Owned(33), Owned(a), Taken, New]];
        for m in mixes {
            if let Some((i, zero)) = p(m, b) {
                let s = *ok!(m.get(i));
                checks!(!matches!(s, Owned(o) if o != 0 && o != b) || zero, s != Taken);
            }
        }
    }
    #[test]
    fn test_classic_pair_map_cost() {
        let (p, pages) = (core::ptr::null_mut(), vm::CLASSIC_RENDER_POOL_BYTES / 16384);
        let (mut pt, mut list) = (ok!(uat::PgTable::new(p)), KVVec::<u64>::new());
        ok!(list.reserve(pages, GFP_KERNEL));
        for i in 0..pages { ok!(list.push(0x8_0000_0000 + (i as u64) * 16384, GFP_KERNEL)); }
        let (va, t0) = (0x70_1000_0000u64, shim::timer_ns());
        let r = pt.map_fw_pages(va, &list, uat::PTE_GPU_SHARED_RW);
        let ns = shim::timer_ns().saturating_sub(t0); checks!(r.is_ok());
        pr_info!("aurora: KUnit: mapping a Classic render pair ({} pages, {} MiB) took {} us\n",
            pages, vm::CLASSIC_RENDER_POOL_BYTES >> 20, ns / 1000);
        let last = va + ((pages - 1) as u64) * 16384;
        eqs!(pt.lookup(va) & uat::PTE_ADDR_MASK => 0x8_0000_0000,
            pt.lookup(last) & uat::PTE_ADDR_MASK => 0x8_0000_0000 + ((pages - 1) as u64) * 16384,
            pt.unmap_range(va, (pages as u64) * 16384) => pages as u64);
        uat::PgTable::free_pt_pages(p, pt.take_freed_pt());
    }
    #[test]
    fn test_memcg_charging() {
        let (cg, before) = (shim::MemCgroup::current(), shim::memcg_active());
        let (inside, nested) = cg.charging(|| {
            let n = shim::MemCgroup::current(); (shim::memcg_active(), n.as_ptr())
        });
        eqs!(inside => cg.as_ptr(), nested => cg.as_ptr(), shim::memcg_active() => before);
        let r = gem::FileMem::new().charging(|| cg.charging(shim::memcg_active) == cg.as_ptr());
        checks!(r); eqs!(shim::memcg_active() => before);
    }
    #[test]
    fn test_claims_at_kick() {
        use queue::classic_render_claim_at_kick as pair;
        checks!(pair(false, false), !pair(false, true), !pair(true, false), !pair(true, true));
        let quota = ok!(file::FileQuota::new(ok!(chip::lookup_by_id(0x8132))));
        let mut held: KVec<file::QuotaClaim> = KVec::new();
        while let Ok(c) = quota.claim(file::QuotaKind::ClassicRenderPair) {
            ok!(held.push(c, GFP_KERNEL));
        }
        eqs!(quota.claim(file::QuotaKind::ClassicRenderPair).err() => Some(ENOSPC));
    }
    #[test]
    fn test_m5_compute_fanout() {
        use queue::pick_compute_channel as p;
        let mut c = ring::DecodedCmd::zeroed();
        let (two, three) = ([(2, 1), (1, 2)], [(2, 1), (1, 2), (0, 0)]);
        eqs!(c.compute.compute_flags => 0, p(&c, false, true, &two[..1], true, true) => None,
            p(&c, false, true, &two, false, true) => Some(1),
            p(&c, false, true, &two, true, true) => None,
            p(&c, false, true, &three, false, false) => Some(2),
            p(&c, false, true, &two, true, false) => Some(1),
            p(&c, true, true, &two, true, true) => Some(0),
            p(&c, false, false, &two, true, true) => Some(0));
        c.compute.prior_compute = 1;
        eqs!(p(&c, false, true, &two, true, true) => Some(0));
    }
    #[test]
    fn test_hal200_render_topology() {
        let mut wide = *ok!(chip::lookup_by_id(0x6041));
        wide.flags |= chip::CHIP_F_RENDER_ATTACHMENTS;
        for (clusters, cores, pairs) in [(4, 32, 2), (4, 40, 1), (2, 20, 1), (4, 0, 1)] {
            eqs!(wide.queue_render_pairs(clusters, cores) => pairs);
            let lim = ring::RenderLimits::for_queue(&wide, pairs);
            eqs!(lim.render_prior => true, lim.attachments => pairs == 2);
        }
        wide.flags &= !chip::CHIP_F_RENDER_CROSS_WAITS;
        eqs!(wide.queue_render_pairs(4, 32) => 1);
        for id in [0x8122, 0x8132, 0x6040, 0x8140] {
            eqs!(ok!(chip::lookup_by_id(id)).queue_render_pairs(4, 32) => 1);
        }
    }

    #[test]
    fn test_hal200_pair_regions() {
        use queue::{RendObj, SksmRenderLayout};
        let fields = [RendObj::TaKickRing, RendObj::FsKickRing, RendObj::Tvb, RendObj::PbScratch,
            RendObj::PbPageList, RendObj::State, RendObj::TargetRec, RendObj::Descriptors,
            RendObj::Tpc, RendObj::Pool];
        for wide_pool in [false, true] {
            let pb = cmd::PbLayout::new_for(false, 0, true).with_wide_render_pool(wide_pool);
            let layout = |i| SksmRenderLayout::new_for_compact_hal(pb, false, true, false, i);
            for i in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
                let (ta, _) = fw::sksm_render_pair_qids(i);
                eqs!(tvb::pair(2 + fw::sksm_render_pair_of(ta)) => Some(i as usize));
                let a = layout(i);
                if wide_pool {
                    eqs!(
                        a.range(RendObj::TaKickRing).0 => target::G17P_WIDE_RENDER_CTRL_BASE
                            + u64::from(i) * target::G17P_WIDE_RENDER_CTRL_STRIDE,
                        a.range(RendObj::Pool) => (0, 0)
                    );
                }
                for j in 0..i {
                    let b = layout(j);
                    for x in fields {
                        let (start, len) = a.range(x);
                        if len == 0 { continue; }
                        for y in fields {
                            let (other, size) = b.range(y);
                            if size == 0 { continue; }
                            checks!(start + len <= other || other + size <= start);
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn test_render_pairs_per_board() {
        use queue::render_depth as rd;
        let pro = ok!(chip::select_t6050(0x0b03_1100, 0x0011_020a));
        let max = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
        eqs!(pro.render_pairs() => 1, max.render_pairs() => 2,
            ok!(chip::lookup_by_id(0x8122)).render_pairs() => 1,
            ok!(chip::lookup_by_id(0x6030)).render_pairs() => 1,
            rd(true, pro.render_pairs()) => 64, rd(true, 1) => queue::sksm_render_slots(true),
            rd(true, max.render_pairs()) => 32, rd(false, 1) => 32);
        checks!(ring::RenderLimits::of(pro).attachments, ring::RenderLimits::of(max).attachments,
            !ring::RenderLimits::of(pro).render_prior, ring::RenderLimits::of(max).render_prior);
        /* Every other command set takes exact counts, M5's and later only on two pairs. */
        for spec in &chip::CHIPS {
            let m5 = matches!(spec.cmd_abi, chip::CmdAbi::SksmHal300 | chip::CmdAbi::SksmHal400);
            let lim = ring::RenderLimits::for_queue(spec, spec.render_pairs());
            eqs!(lim.render_prior => !m5 || spec.render_pairs() > 1);
        }
    }
    #[test]
    fn test_compute_ti_spill_launch_profile() {
        for (id, spill) in [(0x8122, true), (0x6030, true), (0x8132, false), (0x8140, false)] {
            let p = abi::select_profile(ok!(chip::lookup_by_id(id)), None);
            eqs!(p.compute_ti_spill_launch => spill);
        }
        checks!(!abi::PROFILE_HAL300_27_0.compute_ti_spill_launch,
            !abi::PROFILE_HAL300_27_2.compute_ti_spill_launch,
            !abi::PROFILE_HAL300_27_3.compute_ti_spill_launch);
    }
    #[test]
    fn test_fixed_profiles_refuse_older_firmware() {
        for spec in &chip::CHIPS {
            if !(spec.is_classic() || spec.is_sksm_v26b123()) {
                continue;
            }
            let prof = abi::select_profile(spec, None);
            checks!([prof.major, prof.minor, prof.patch] == [27, 2, 0]);
            for old in [[26, 6, 2], [26, 5, 2], [0, 0, 0], [27, 1, 9], [27, 0, 0]] {
                checks!(abi::firmware_predates_profile(spec, prof, old));
            }
            for new in [[27, 2, 0], [27, 2, 1], [27, 3, 0], [28, 0, 0]] {
                checks!(!abi::firmware_predates_profile(spec, prof, new));
            }
        }
    }

    #[test]
    fn test_firmware_ownership() {
        for base in chip::CHIPS.iter() {
            for ver in [[26, 6, 2], [27, 0, 0], [27, 1, 9], [27, 2, 0], [27, 3, 0]] {
                let Some((spec, prof)) = abi::select_firmware(base, Some(ver), true) else {
                    checks!(matches!(base.chip_id, 0x8140 | 0x8142), ver == [27, 3, 0]);
                    continue;
                };
                let eligible = driver::should_bind_generation(spec.gpu_gen, true, -1, -1)
                    && !abi::firmware_predates_profile(spec, prof, ver)
                    && !(spec.chip_id == 0x8142 && crate::fw_compat::legacy_m5(false, Some(ver)));
                let expected = match spec.gpu_gen {
                    13 | 14 => false,
                    15 | 16 => ver >= [27, 2, 0],
                    _ if spec.chip_id == 0x8142 => ver >= [27, 0, 0],
                    _ => true,
                };
                eqs!(eligible => expected);
            }
        }
        let old = [26, 6, 2];
        let dual = chip::select_sksm_for_fw(ok!(chip::lookup_by_id(0x8140)), old);
        let prof = abi::select_profile(dual, Some(old));
        checks!([prof.major, prof.minor, prof.patch] == old,
            !abi::firmware_predates_profile(dual, prof, old));
    }

    #[test]
    fn test_classic_display_and_handoff() {
        for (id, display) in [
            (0x8132, Some(c"apple,t8132-display-subsystem")),
            (0x8122, Some(c"apple,t8122-display-subsystem")),
            (0x6030, Some(c"apple,t6030-display-subsystem")),
            (0x6031, Some(c"apple,t6031-display-subsystem")),
            (0x6034, Some(c"apple,t6031-display-subsystem")),
            (0x6032, None),
        ] {
            let layout = ok!(chip::lookup_by_id(id)).classic_layout();
            let h = ok!(layout.handoff.as_ref());
            assert_eq!(layout.display_compatible, display);
            assert_eq!(h.version, 2);
            assert_eq!(h.compat.is_none(), id == 0x8132);
        }
    }

    #[test]
    fn test_fw_version_placeholder_fallback() {
        let zero = [0u8; 12];
        let v27_2 = [0, 0, 0, 27, 0, 0, 0, 2, 0, 0, 0, 0];
        let v26_6_2 = [0, 0, 0, 26, 0, 0, 0, 6, 0, 0, 0, 2];

        /* Unfilled <0 0 0> GPU placeholders fall through to /chosen, then None. */
        eqs!(
            crate::fw_compat::resolve_os_fw_version(Some(&zero), Some(b"27.2\0"), None)
                => Some([27, 2, 0]),
            crate::fw_compat::resolve_os_fw_version(Some(&zero), None, Some(b"27.2\0"))
                => Some([27, 2, 0]),
            crate::fw_compat::resolve_os_fw_version(Some(&zero), Some(b"26.6.2\0"), None)
                => Some([26, 6, 2]),
            crate::fw_compat::resolve_os_fw_version(Some(&zero), None, Some(b"26.6.2\0"))
                => Some([26, 6, 2]),
            crate::fw_compat::resolve_os_fw_version(Some(&zero), None, None)
                => None,
            crate::fw_compat::resolve_os_fw_version(
                Some(&zero), Some(b"0.0.0\0"), Some(b"27.2\0")
            ) => Some([27, 2, 0]),
            crate::fw_compat::resolve_os_fw_version(
                Some(&zero), Some(b"0.0.0\0"), Some(b"0.0\0")
            ) => None,
            /* Non-zero GPU property keeps precedence over /chosen. */
            crate::fw_compat::resolve_os_fw_version(Some(&v27_2), Some(b"26.6.2\0"), None)
                => Some([27, 2, 0]),
            crate::fw_compat::resolve_os_fw_version(Some(&v26_6_2), Some(b"27.2\0"), None)
                => Some([26, 6, 2]),
        );

        /* Verify Classic M3/M4 ownership for placeholder DT cases. */
        for id in [0x8122, 0x6030, 0x6032, 0x8132] {
            let spec = ok!(chip::lookup_by_id(id));
            let prof = abi::select_profile(spec, None);

            let ver_27_2 = crate::fw_compat::resolve_os_fw_version(
                Some(&zero), Some(b"27.2\0"), None,
            );
            eqs!(ver_27_2 => Some([27, 2, 0]));
            checks!(!ver_27_2.is_some_and(|v| abi::firmware_predates_profile(spec, prof, v)));

            let ver_26_6 = crate::fw_compat::resolve_os_fw_version(
                Some(&zero), None, Some(b"26.6.2\0"),
            );
            eqs!(ver_26_6 => Some([26, 6, 2]));
            checks!(ver_26_6.is_some_and(|v| abi::firmware_predates_profile(spec, prof, v)));

            let ver_none = crate::fw_compat::resolve_os_fw_version(Some(&zero), None, None);
            eqs!(ver_none => None);
            checks!(!ver_none.is_some_and(|v| abi::firmware_predates_profile(spec, prof, v)));
        }
    }

    #[test]
    fn test_classic_fragment_attachments() {
        for (id, classic) in [(0x8122, true), (0x8132, true), (0x6030, true), (0x8140, false)] {
            eqs!(ring::RenderLimits::of(ok!(chip::lookup_by_id(id))).attachments => classic);
        }
        let ranges = [(0x10_d700_0040u64, 0x10_d700_0040 + 0x7e_9000),
            (0x10_d500_0000, 0x10_d500_0000 + 0x80), (0x10_d600_0000, 0x10_d600_0000 + 0x1f_a400)];
        for (g15, fin) in [(false, 0x288usize), (true, 0x280)] {
            let mut q = [0u8; 0x380];
            cmd::encode_classic_fs_attachments(&mut q, g15, &ranges);
            check_words!(rd64, &q; 0xa8 => 0x10_d700_0000, 0xb8 => 0x10_d500_0000);
            check_words!(rd32, &q; 0xb0 => 0x7e_9080 / 128, 0xb4 => 0x0001_0018, 0xc0 => 1,
                0xd0 => 0x1f_a400 / 128, 0x1a8 => 3);
            eqs!(q.get(fin + 0xa4).copied() => Some(1));
            q = [0u8; 0x380]; cmd::encode_classic_fs_attachments(&mut q, g15, &[]);
            eqs!(rd32(&q, 0x1a8) => 0, q.get(fin + 0xa4).copied() => Some(0));
        }
    }
    #[test]
    fn test_render_pair() {
        let d = queue::render_depth(true, 2);
        type Pair = (usize, u64, bool);
        let cases: [(&[Pair], usize); 12] = [
            (&[(0, 0, false), (0, 0, false)], 0), (&[(1, 5, false), (0, 0, false)], 0),
            (&[(d - 1, 5, false), (0, 0, false)], 0), (&[(d, 5, false), (0, 0, false)], 1),
            (&[(3, 5, false), (7, 6, false)], 1), (&[(1, 5, true), (0, 0, false)], 0),
            (&[(2, 5, true), (0, 0, false)], 1), (&[(2, 5, true), (1, 6, false)], 1),
            (&[(3, 5, true), (2, 6, false)], 1), (&[(0, 5, false), (0, 6, false)], 1),
            (&[(d, 6, false), (d, 5, false)], 0), (&[(d, 5, true)], 0),
        ];
        for (pairs, want) in cases { eqs!(queue::render_pair(pairs, d, None, false) => want); }
    }
    #[test]
    fn test_render_pair_independent_burst() {
        use queue::{cross_pair_prior, independent_render_burst as irb, render_pair};
        let d = queue::render_depth(true, 2);
        let mk = |rseq: u64, prior: u64, att: u64| {
            let mut c = ring::DecodedCmd::zeroed();
            c.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
            (c.rseq, c.render.ta_prior_render, c.render.frag_prior_render) = (rseq, prior, prior);
            (c.attachments.ranges[0], c.attachments.count) = ((att, att + 0x1000), 1); c
        };
        let (mut burst, mut chain) = (KVec::new(), KVec::new());
        for i in 0..6u64 {
            ok!(burst.push(mk(11 + i, 1 + i, 0x10_0000 + i * 0x10000), GFP_KERNEL));
            ok!(chain.push(mk(11 + i, 1, 0x10_0000 + i * 0x10000), GFP_KERNEL));
        }
        let (mut pairs, mut seq, mut picked) = ([(0usize, 0u64, false); 2], 0u64, [0usize; 6]);
        for ci in 0..6usize {
            checks!(irb(&burst, ci), burst[ci].render.ta_prior_render != 0);
            let p = render_pair(&pairs, d, None, true);
            picked[ci] = p; seq += 1; pairs[p].0 += 1; pairs[p].1 = seq;
            if ci > 0 { eqs!(cross_pair_prior(&burst[ci], true) => Some(10)); }
        }
        eqs!(picked => [0, 1, 0, 1, 0, 1], (pairs[0].0, pairs[1].0) => (3, 3));
        let (mut dep, mut dseq) = ([(0usize, 0u64, false); 2], 0u64);
        for ci in 0..6usize {
            checks!(!irb(&chain, ci));
            let p = render_pair(&dep, d, None, false);
            eqs!(p => 0); dseq += 1; dep[p].0 += 1; dep[p].1 = dseq;
        }
        let (mut ov, mut med) = (KVec::new(), KVec::new());
        for c in [mk(11, 1, 0x10_0000), mk(12, 2, 0x10_0800)] { ok!(ov.push(c, GFP_KERNEL)); }
        eqs!((dep[0].0, dep[1].0) => (6, 0),
            render_pair(&[(1, 1, false), (0, 0, false)], d, Some(0), true) => 0);
        let mut comp = ring::DecodedCmd::zeroed();
        comp.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        (comp.rseq, comp.cseq, comp.compute.prior_render) = (11, 1, 1);
        let mut r1 = mk(12, 2, 0x20_0000); (r1.cseq, r1.render.ta_prior_compute) = (1, 1);
        for c in [mk(11, 1, 0x10_0000), comp, r1] { ok!(med.push(c, GFP_KERNEL)); }
        checks!(!irb(&ov, 0), !irb(&ov, 1), !irb(&med, 0), !irb(&med, 2));
    }
    #[test]
    fn test_render_live_pair_indexing() {
        use queue::{clear_live_render_pair as clr, find_live_render_overlap as find};
        use queue::LiveRender as LR;
        let mut cmd = ring::DecodedCmd::zeroed();
        (cmd.attachments.ranges[0], cmd.attachments.count) = ((0x10_0000, 0x10_1000), 1);
        let a = ok!(queue::Footprint::of(&cmd));
        let mk = |stamp, seq, ord, fs_kick| Some(LR { stamp, seq, ord, fs_kick, footprint: a });
        let (mut l1, mut l2) = (KVVec::new(), KVVec::new());
        ok!(l1.resize(64, None, GFP_KERNEL)); ok!(l2.resize(64, None, GFP_KERNEL));
        l1[45] = mk(45, 10, 45, (7, 0x4500));
        eqs!(find(&l1, 1, [0, u64::MAX], &a, Some(0), 0) => Some((0, (7, 0x4500), 45)),
            find(&l1, 1, [0, u64::MAX], &a, None, 0) => Some((0, (7, 0x4500), 45)));
        clr(&mut l1, 1, 1); checks!(l1[45].is_some());
        clr(&mut l1, 0, 1); checks!(l1[45].is_none());
        (l2[5], l2[32 + 9]) = (mk(5, 1, 5, (3, 0x500)), mk(9, 2, 12, (4, 0x900)));
        eqs!(find(&l2, 2, [0, 0], &a, Some(0), 0) => Some((0, (3, 0x500), 5)),
            find(&l2, 2, [0, 0], &a, Some(1), 0) => Some((1, (4, 0x900), 12)));
        clr(&mut l2, 0, 2); checks!(l2[5].is_none(), l2[32 + 9].is_some());
        clr(&mut l2, 1, 2); checks!(l2[32 + 9].is_none());
    }
    #[test]
    fn test_render_join() {
        use queue::{render_join as rj, render_pair as rp, Footprint};
        let fp = |start: u64, whole: bool| {
            let mut c = ring::DecodedCmd::zeroed();
            (c.attachments.ranges[0], c.attachments.count) = ((start, start + 0x1000), 1);
            if whole {
                c.render.render_flags =
                    uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS;
            }
            Footprint::of(&c)
        };
        checks!(Footprint::of(&ring::DecodedCmd::zeroed()).is_none());
        let (mine, near) = (ok!(fp(0, false)), ok!(fp(0x800, false)));
        let (nearer, far) = (ok!(fp(0x400, false)), ok!(fp(0x10000, false)));
        let (whole, d) = (ok!(fp(0, true)), queue::render_depth(true, 2));
        eqs!(rj(&mine, [(1, 3, &near)]) => Some(1), rj(&mine, [(1, 3, &far)]) => None,
            rj(&mine, [(0, 5, &near), (1, 9, &nearer)]) => Some(1),
            rj(&mine, [(0, 9, &near), (1, 5, &nearer)]) => Some(0),
            rj(&whole, [(0, 3, &ok!(fp(0xfff, true)))]) => Some(0),
            rj(&whole, [(0, 3, &ok!(fp(0x1000, true)))]) => None,
            rj(&whole, [(0, 3, &near)]) => Some(0),
            rp(&[(3, 5, false), (1, 6, false)], d, Some(0), false) => 0,
            rp(&[(d, 5, false), (1, 6, false)], d, Some(0), false) => 1,
            rp(&[(d, 5, false), (d, 6, false)], d, Some(0), false) => 0);
    }
    #[test]
    fn test_render_heavy_run() {
        use fence::render_heavy_run as rhr;
        let heavy = 20_000 * fence::COMMAND_TIMESTAMP_HZ / 1_000_000_000;
        eqs!(rhr(0, 1000, 1000 + heavy - 1) => 0, rhr(0, 0, heavy * 4) => 0,
            rhr(0, 1000, 1000 + heavy) => 1, rhr(1, 2000, 2000 + heavy) => 2,
            rhr(2, 3000, 3000 + heavy - 1) => 0);
        let (slot, mut st) = (stamp_slot!(41), [0u64; 2]);
        let mut recs = [[1000, 1100, 1200, 1000 + heavy]; 2];
        for (r, s) in recs.iter_mut().zip(st.iter_mut()) {
            *s = ok!(c4_slot_push(&slot, false, fence::FwTimes::M5Render(r.as_ptr()))).1;
        }
        checks!(!slot.sustained()); eqs!(slot.retire_hardirq(st[0], 1) => 1);
        checks!(!slot.sustained()); eqs!(slot.retire_hardirq(st[1], 1) => 1);
        checks!(slot.sustained());
    }
    #[test]
    fn test_render_cluster_affinity() {
        for (b, want) in [(&chip::M5_J714, [0, 1, 0, 1, 0]), (&chip::M5_J716C, [0, 1, 2, 3, 0])] {
            let got: [u32; 5] =
                core::array::from_fn(|i| queue::render_cluster_affinity(i, b.clusters));
            eqs!(got => want);
        }
        eqs!(queue::render_cluster_affinity(1, 0) => 0);
    }
    #[test]
    fn test_compute_heavy_run() {
        use fence::heavy_run as hr;
        let heavy = 100_000 * fence::COMMAND_TIMESTAMP_HZ / 1_000_000_000;
        eqs!(hr(0, 10, 10 + heavy - 1) => 0, hr(0, 10, 10 + heavy) => 1, hr(3, 10, 10 + heavy) => 4,
            hr(4, 10, 10 + heavy) => 4, hr(4, 10, 11) => 3, hr(3, 20, 10) => 0);
        let (slot, mut st) = (stamp_slot!(40), [0u64; 2]);
        for (i, s) in st.iter_mut().enumerate() {
            *s = ok!(c4_slot_push(&slot, true, fence::FwTimes::M5Compute([0; 2]))).1;
            slot.set_kick(*s, 0x200 + i as u64);
            slot.note_compute_record(0x200 + i as u64, 1000, 1000 + heavy);
        }
        checks!(!slot.sustained()); eqs!(slot.retire_hardirq(st[0], 1) => 1);
        checks!(!slot.sustained()); eqs!(slot.retire_hardirq(st[1], 1) => 1);
        checks!(slot.sustained());
    }
    #[test]
    fn test_active_slot_mask() {
        let mask = fw::ActiveSlotMask::new();
        checks!(mask.is_empty(), mask.snapshot().is_empty());
        eqs!(mask.snapshot().iter().count() => 0);

        for slot in [0u32, 63, 64, 127] {
            mask.set(slot);
        }
        // Out-of-range indices must be ignored safely.
        mask.set(chip::MAX_QIDS);
        mask.set(u32::MAX);
        checks!(!mask.is_empty());

        let mut got = [0usize; 4];
        let mut n = 0usize;
        for idx in mask.snapshot().iter() {
            got[n] = idx;
            n += 1;
        }
        eqs!(n => 4, got => [0, 63, 64, 127]);

        // Skip-mask across both 64-bit words.
        let skip = (1u128 << 0) | (1u128 << 64);
        let mut rem = [0usize; 4];
        let mut rn = 0usize;
        for idx in mask.snapshot_without_u128(skip).iter() {
            rem[rn] = idx;
            rn += 1;
        }
        eqs!(rn => 2, rem[..2] => [63, 127]);

        // Clear/wrap/re-set across word boundary and verify empty state.
        for slot in [0u32, 63, 64, 127] {
            mask.clear(slot);
        }
        checks!(mask.is_empty(), mask.snapshot().is_empty());
        mask.set(127);
        mask.set(0);
        mask.clear(127);
        let mut wrapped = [0usize; 2];
        let mut wn = 0usize;
        for idx in mask.snapshot().iter() {
            wrapped[wn] = idx;
            wn += 1;
        }
        eqs!(wn => 1, wrapped[0] => 0);
        mask.clear(0);
        checks!(mask.is_empty());

        // clear_if_idle must leave an already-busy slot set without clearing it,
        // clear an idle slot, and re-arm if a flight appears between the clear and recheck.
        mask.set(v27_2_rt::FS_EVENT_SLOT);
        let calls = core::sync::atomic::AtomicUsize::new(0);
        checks!(
            !mask.clear_if_idle(v27_2_rt::FS_EVENT_SLOT, || {
                calls.fetch_add(1, core::sync::atomic::Ordering::Relaxed);
                1
            }),
            mask.is_set(v27_2_rt::FS_EVENT_SLOT)
        );
        eqs!(calls.load(core::sync::atomic::Ordering::Relaxed) => 1);

        let raced = core::sync::atomic::AtomicUsize::new(0);
        checks!(
            !mask.clear_if_idle(v27_2_rt::FS_EVENT_SLOT, || {
                raced.fetch_add(1, core::sync::atomic::Ordering::Relaxed)
            }),
            mask.is_set(v27_2_rt::FS_EVENT_SLOT)
        );
        eqs!(raced.load(core::sync::atomic::Ordering::Relaxed) => 2);

        checks!(
            mask.clear_if_idle(v27_2_rt::FS_EVENT_SLOT, || 0),
            !mask.is_set(v27_2_rt::FS_EVENT_SLOT)
        );
    }
    #[test]
    fn test_syncobj_wait_hint_ms() {
        eqs!(
            fw::syncobj_wait_hint_ms(false, false) => fw::SYNCOBJ_WAIT_HINT_SHORT_MS,
            fw::syncobj_wait_hint_ms(true, false) => fw::SYNCOBJ_WAIT_HINT_LONG_MS,
            fw::syncobj_wait_hint_ms(false, true) => fw::SYNCOBJ_WAIT_HINT_LONG_MS,
            fw::syncobj_wait_hint_ms(true, true) => fw::SYNCOBJ_WAIT_HINT_LONG_MS
        );
    }
    #[test]
    fn test_classic_render_slot_va_layout() {
        let ranges = &vm::CLASSIC_RENDER_CLIENT_RANGES;
        checks!(vm::CLASSIC_RENDER_SLOTS >= 48);
        checks!(vm::CLASSIC_RENDER_SLOTS * (vm::CLASSIC_MAX_TA_RING_ENTRIES as usize) < 0x100);
        checks!(vm::CLASSIC_RENDER_SLOTS * (vm::CLASSIC_MAX_FS_RING_ENTRIES as usize) < 0x100);
        eqs!(vm::CLASSIC_MAX_FS_RING_ENTRIES => 4);
        checks!(
            vm::Vm::classic_ring_slot_ready(230, 10, 5, 5),
            vm::Vm::classic_ring_slot_ready(230, 10, 10, 5),
            !vm::Vm::classic_ring_slot_ready(230, 10, 15, 5),
            !vm::Vm::classic_ring_slot_ready(251, 0, 0, 5),
            vm::Vm::classic_ring_slot_ready(200, 240, 230, 5),
            !vm::Vm::classic_ring_slot_ready(200, 240, 250, 5),
            !vm::Vm::classic_ring_slot_ready(200, 240, 10, 5),
            vm::Vm::classic_ring_slot_ready(251, 0, 0, 4),
            !vm::Vm::classic_ring_slot_ready(252, 0, 0, 4)
        );
        eqs!(ranges.len() => 6 + vm::CLASSIC_RENDER_SLOTS);
        for s in 0..vm::CLASSIC_RENDER_SLOTS {
            let (base, size) = *ok!(ranges.get(6 + s));
            checks!(
                base >= 0x70_2000_0000,
                size >= 0x28_0000 + vm::CLASSIC_TILEMAP_BYTES as u64,
                base + size <= 0x70_6000_0000
            );
            if s + 1 < vm::CLASSIC_RENDER_SLOTS {
                checks!(base + size <= ok!(ranges.get(7 + s)).0);
            }
        }
        let work_end = fw::CL_R_WORK_BASE_GVA
            + (fw::CLASSIC_RENDER_MAX_PAIRS as u64) * (fw::CL_R_WORK_TOTAL_BYTES as u64);
        checks!(work_end <= 0x70_0400_0000);
    }
    #[test]
    fn test_classic_compute_slot_va_layout() {
        eqs!(
            fw::CL_WORK_SLOTS => 64,
            fw::CL_WORK_TOTAL_BYTES => 64 * fw::CL_WORK_SLOT_STRIDE,
            fw::CLASSIC_MAX_COMP_RING_ENTRIES => 3
        );
        checks!(
            fw::CL_WORK_SLOTS <= fence::STAMP_RING_SIZE,
            fw::CL_WORK_SLOTS * (fw::CLASSIC_MAX_COMP_RING_ENTRIES as usize) < 0x100,
            fw::CL_WORK_SLOT_STRIDE >= 0x30c0,
            fw::CL_QSTATE_OFF + 0x80 <= fw::CL_PIPE_SCRATCH_BYTES,
            initdata::CLASSIC_LOWER_UMA_VA + 0x8000 <= initdata::CLASSIC_LOWER_PARAM_VA,
            initdata::CLASSIC_LOWER_PARAM_VA + 0x8000 <= fw::CL_WORK_BASE_GVA
        );
        let comp_stride = fw::CL_WORK_TOTAL_BYTES as u64;
        for qid in 0..fw::CLASSIC_COMP_MAX_PIPES {
            let base = fw::CL_WORK_BASE_GVA + (qid as u64) * comp_stride;
            checks!(
                base % (chip::PAGE_SIZE as u64) == 0,
                base + comp_stride <= fw::CL_R_WORK_BASE_GVA
            );
            if qid + 1 < fw::CLASSIC_COMP_MAX_PIPES {
                let next = fw::CL_WORK_BASE_GVA + ((qid + 1) as u64) * comp_stride;
                checks!(base + comp_stride <= next);
            }
        }
        let comp_end = fw::CL_WORK_BASE_GVA + (fw::CLASSIC_COMP_MAX_PIPES as u64) * comp_stride;
        let rend_end = fw::CL_R_WORK_BASE_GVA
            + (fw::CLASSIC_RENDER_MAX_PAIRS as u64) * (fw::CL_R_WORK_TOTAL_BYTES as u64);
        checks!(comp_end <= fw::CL_R_WORK_BASE_GVA, rend_end <= 0x70_0400_0000);
        checks!(
            fw::classic_comp_ring_ready(128, 0, 0, true),
            !fw::classic_comp_ring_ready(128, 0, 2, true),
            fw::classic_comp_ring_ready(128, 2, 2, true),
            !fw::classic_comp_ring_ready(128, 2, 4, true),
            fw::classic_comp_ring_ready(10, 140, 138, true),
            fw::classic_comp_ring_ready(10, 140, 140, true),
            !fw::classic_comp_ring_ready(10, 140, 142, true),
            !fw::classic_comp_ring_ready(10, 140, 0, true),
            fw::classic_comp_ring_ready(252, 0, 0, true),
            !fw::classic_comp_ring_ready(253, 0, 0, true),
            !fw::classic_comp_ring_ready(254, 0, 0, true),
            !fw::classic_comp_ring_ready(255, 0, 0, true),
            fw::classic_comp_ring_ready(128, 0, 126, false),
            !fw::classic_comp_ring_ready(253, 0, 0, false)
        );
    }
    #[test]
    fn test_fw_wait_timeline_leaves() {
        use kernel::dma_fence::{FenceChain, RawDmaFence};
        use shim::fence_leaves as leaves;
        let (compute, render) = (stamp_slot!(33), stamp_slot!(6));
        let (tl, mut last) = (ok!(kernel::drm::syncobj::SyncObj::new_kunit()), [None, None]);
        for pt in 1..=24u64 {
            let i = usize::from(pt % 2 == 0);
            let (f, s) = ok!((*ok!([&compute, &render].get_mut(i))).push(i == 0));
            tl.add_point(ok!(FenceChain::new()), &f, pt); *ok!(last.get_mut(i)) = Some((f, s));
        }
        let point = ok!(ok!(ok!(tl.fence_get()).chain_find_seqno(24)));
        let raw = |l: &Option<kernel::dma_fence::Fence>| l.as_ref().map(|l| l.raw());
        let want = last.each_ref().map(|l| l.as_ref().map(|(f, _)| f.raw()));
        let (mut lv, mut one) = ([const { None }; 8], [const { None }; 1]);
        eqs!(leaves(&point, &mut lv) => Some(2));
        checks!(want.contains(&raw(&lv[0])) && want.contains(&raw(&lv[1])),
            raw(&lv[0]) != raw(&lv[1]));
        let ((_, s0), (_, s1)) = (ok!(last[0].as_ref()), ok!(last[1].as_ref()));
        eqs!(compute.retire_hardirq(*s0, 1) => 12, leaves(&point, &mut one) => Some(1),
            raw(&one[0]) => want[1], render.retire_hardirq(*s1, 1) => 12,
            leaves(&point, &mut one) => Some(0));
    }
    #[test]
    fn test_kept_kicks_of_one_backlog_are_one_leaf() {
        use kernel::dma_fence::{Fence, FenceChain, RawDmaFence};
        use kernel::drm::syncobj::SyncObj;
        use queue::{publication_waits as pub_w, settle_inputs as settle, FwWaits};
        use shim::{fence_is_signaled as is_sig, fence_leaves as leaves, out_resolve as res};
        const VM: u32 = 3;
        const A: u64 = 0x1000;
        const B: u64 = 0x2000;
        let raw = |l: &Option<Fence>| l.as_ref().map(|l| l.raw());
        let mk_tl = |n: u64, keep: &dyn Fn(u64) -> Option<(u64, u64)>| {
            let (tl, mut v) = (Value::value(SyncObj::new_kunit())?, KVec::new());
            for pt in 1..=n {
                let o = Value::value(shim::OutFence::new())?.defer();
                if let Some((bl, seq)) = keep(pt) { shim::out_keep(&o, VM, bl, seq); }
                tl.add_point(Value::value(FenceChain::new())?, &o, pt);
                Value::value(v.push(o, GFP_KERNEL))?;
            }
            let h = Value::value(tl.fence_get())?;
            Some((v, Value::value(Value::value(h.chain_find_seqno(n))?)?))
        };
        let (slot, (kept, point)) = (stamp_slot!(6), ok!(mk_tl(12, &|pt| Some((A, pt)))));
        let (mut fw, mut waits, mut lv) = (FwWaits::new(), KVec::new(), [const { None }; 8]);
        eqs!(leaves(&point, &mut lv) => Some(1), raw(&lv[0]) => Some(ok!(kept.get(11)).raw()));
        checks!(!fw.adopt(&point, VM, false), !fw.untaken(),
            ok!(pub_w(&point, VM, false, &mut waits)));
        eqs!(waits.len() => 1); let last = ok!(waits.first()).clone();
        let (mut ch, (c, s)) = (KVec::<(Fence, u64)>::new(), ok!(slot.push(true)));
        fence::export_source(&c, c4_fw_src(6, 0x100 + 12, VM));
        res(ok!(kept.get(11)), &[c.raw()], None); ok!(ch.push((c, s), GFP_KERNEL));
        let (mut lv, mut waits) = ([const { None }; 8], KVec::new());
        let want = [Some(ok!(ch.first()).0.raw()), Some(ok!(kept.get(10)).raw())];
        checks!(is_sig(last.raw())); eqs!(leaves(&point, &mut lv) => Some(2));
        checks!(want.contains(&raw(&lv[0])) && want.contains(&raw(&lv[1])),
            !fw.adopt(&point, VM, false), ok!(pub_w(&point, VM, false, &mut waits)));
        eqs!(waits.len() => 1);
        let mut inputs = KVec::new(); ok!(inputs.push(point.clone(), GFP_KERNEL));
        for i in 0..11usize {
            let (mut before, mut failed, mut fw2) = (KVec::new(), false, FwWaits::new());
            ok!(settle(&mut inputs, &mut before, &mut failed, true, false, &mut fw2, VM, 0));
            eqs!((before.len(), inputs.len()) => (1, 1)); checks!(!fw2.untaken(), !failed);
            let (c, s) = ok!(slot.push(true));
            fence::export_source(&c, c4_fw_src(6, 0x100 + i as u64, VM));
            res(ok!(kept.get(i)), &[c.raw()], None); ok!(ch.push((c, s), GFP_KERNEL));
            eqs!(is_sig(ok!(before.first()).raw()) => i == 10);
        }
        let (mut lv, mut after, mut failed) = ([const { None }; 8], KVec::new(), false);
        eqs!(leaves(&point, &mut lv) => Some(1), raw(&lv[0]) => Some(ok!(ch.last()).0.raw()));
        ok!(settle(&mut inputs, &mut after, &mut failed, true, false, &mut fw, VM, 0));
        checks!(after.is_empty(), !failed, fw.untaken());
        let (two, point) = ok!(mk_tl(12, &|p| Some(if p % 2 == 0 { (B, p) } else { (A, 13 - p) })));
        let (mut lv, mut pubs) = ([const { None }; 8], KVec::new());
        let want = [Some(ok!(two.get(11)).raw()), Some(ok!(two.first()).raw())];
        eqs!(leaves(&point, &mut lv) => Some(2));
        checks!(want.contains(&raw(&lv[0])) && want.contains(&raw(&lv[1])),
            raw(&lv[0]) != raw(&lv[1]), ok!(pub_w(&point, VM, false, &mut pubs)));
        eqs!(pubs.len() => 2); checks!(!ok!(pub_w(&point, VM + 1, false, &mut pubs)));
        eqs!(pubs.len() => 2);
        let (loose, point) = ok!(mk_tl(9, &|_| None));
        let (mut lv, mut waits) = ([const { None }; 8], KVec::new());
        eqs!(leaves(&point, &mut lv) => None);
        checks!(lv.iter().all(Option::is_none), !ok!(pub_w(&point, VM, false, &mut waits)),
            waits.is_empty());
        for o in Iterator::chain(two.iter(), loose.iter()) { res(o, &[], Some(ECANCELED)); }
        let (mut gate, mut failed) = (None, false);
        checks!(is_sig(point.raw()),
            queue::next_wait(&mut gate, &mut pubs, &mut failed).is_none(), failed);
        drop(ch); slot.abort_all(ECANCELED);
    }
    #[test]
    fn test_classic_vm_compute_pipes() {
        use fw::vm_pipe_blocker as blk;
        use kernel::dma_fence::RawDmaFence;
        let ((a, b), none) = ((stamp_slot!(8), stamp_slot!(9)), [0u32; 0]);
        let ((fa, _), (fb, _)) = (ok!(a.push(true)), ok!(b.push(true)));
        let ctx = |f: &kernel::dma_fence::Fence| shim::fence_context_seqno(f.raw()).0;
        let mut act = KVec::new();
        ok!(act.push((1u32, fa.clone()), GFP_KERNEL));
        ok!(act.push((2u32, fb.clone()), GFP_KERNEL));
        eqs!(blk(&act, &none, 1, ctx(&fb), 1).flatten().map(|f| f.raw()) => Some(fa.raw()));
        checks!(blk(&act, &none, 1, ctx(&fa), 1).is_none(),
            blk(&act, &none, 1, ctx(&fb), 2).is_none(),
            blk(&act, &none, 3, ctx(&fb), 1).is_none(),
            matches!(blk(&act, &[3], 3, ctx(&fb), 1), Some(None)),
            blk(&act, &[3], 3, ctx(&fb), 2).is_none());
        for s in crate::chip::CHIPS.iter().filter(|s| s.is_classic()) {
            let expected = if s.is_classic_g15() && s.is_multicluster_host_block() { 1 } else { 2 };
            eqs!(s.vm_compute_pipes => expected);
        }
    }

    /// The queues of a VM share a compute pipe exactly where the firmware runs one per VM.
    #[test]
    fn test_classic_shares_vm_compute_pipe() {
        for s in chip::CHIPS.iter() {
            let one = s.is_classic() && s.is_classic_g15() && s.is_multicluster_host_block();
            eqs!(s.shares_vm_compute_pipe() => one);
        }
        for (id, shared) in [
            (0x6030, true), (0x6031, true), (0x6032, true), (0x6034, true),
            (0x8122, false), (0x8132, false), (0x6040, false), (0x8140, false), (0x6050, false),
        ] {
            eqs!(ok!(chip::lookup_by_id(id)).shares_vm_compute_pipe() => shared);
        }
    }

    /// One pipe from a VM's first queue to its last, with the quota claim of the queue whose QID
    /// names it, in every order the queues can go.
    #[test]
    fn test_classic_compute_share() {
        let opens = core::cell::Cell::new(0u32);
        let open = |pipe: u32| { opens.set(opens.get() + 1); Ok(pipe) };
        let (mut vm, mut other) = (vm::ComputeShare::new(), vm::ComputeShare::<u32, u32>::new());
        /* A failed open leaves nothing behind for the next queue. */
        checks!(vm.attach(|| Err::<u32, Error>(ENOMEM)).is_err());
        eqs!(ok!(vm.attach(|| open(5))) => 5, ok!(vm.attach(|| open(6))) => 5,
             ok!(vm.attach(|| open(7))) => 5, opens.get() => 1);
        /* Another VM opens its own. */
        eqs!(ok!(other.attach(|| open(8))) => 8, opens.get() => 2);

        /* The queue that opened it goes first: QID and claim stay with the pipe. */
        let (mut a, mut b, mut c) = (Some(50u32), Some(60u32), Some(70u32));
        eqs!(vm.detach(true, &mut a) => None, a => None);
        eqs!(ok!(vm.attach(|| open(9))) => 5, opens.get() => 2);
        eqs!(vm.detach(false, &mut b) => None, b => Some(60));
        eqs!(vm.detach(false, &mut b) => None, b => Some(60));
        /* The last one closes the pipe, gets its claim, and keeps its own. */
        eqs!(vm.detach(false, &mut c) => Some(Some(50)), c => Some(70));
        eqs!(ok!(other.attach(|| open(9))) => 8, opens.get() => 2);

        /* The next queue opens a new pipe; the one that opened it goes last. */
        let (mut d, mut e) = (Some(80u32), Some(90u32));
        eqs!(ok!(vm.attach(|| open(10))) => 10, ok!(vm.attach(|| open(11))) => 10,
             opens.get() => 3);
        eqs!(vm.detach(false, &mut e) => None, e => Some(90));
        eqs!(vm.detach(true, &mut d) => Some(Some(80)), d => None);
    }

    /// Two queues of a VM on one pipe never wait on the host for each other, and complete in
    /// ring order; on two pipes the firmware limit still holds one of them back.
    #[test]
    fn test_classic_shared_compute_ring() {
        use kernel::dma_fence::{Fence, RawDmaFence};
        let ctx = |f: &Fence| shim::fence_context_seqno(f.raw()).0;
        let sig = |f: &Fence| shim::fence_is_signaled(f.raw());
        let (now, vm, other_vm) = (1_000u64, 1u32, 2u32);
        let (ring, second) = (stamp_slot!(1), stamp_slot!(2));
        let pipe = ctx(&ok!(ring.ended_fence(EIO)));
        let second_pipe = ctx(&ok!(second.ended_fence(EIO)));
        checks!(pipe != second_pipe);
        let mut tr = ok!(fw::ClassicEngineTrack::new());

        /* Queues A and B in turn: nothing blocks the next one, though A's work is in flight. */
        let ((a1, sa1), (b1, sb1)) = (ok!(ring.push(true)), ok!(ring.push(true)));
        ok!(tr.note_compute_for_test(vm, a1.clone(), false));
        checks!(tr.compute_local_blocker(vm, pipe, false, 1, now).is_none());
        ok!(tr.note_compute_for_test(vm, b1.clone(), false));
        checks!(tr.compute_local_blocker(vm, pipe, false, 1, now).is_none());
        let (a2, sa2) = ok!(ring.push(true));
        ok!(tr.note_compute_for_test(vm, a2.clone(), false));

        /* A pipe of its own would wait for them, except where the VM may run two. */
        checks!(tr.compute_local_blocker(vm, second_pipe, false, 1, now).flatten().is_some(),
                tr.compute_local_blocker(vm, second_pipe, false, 2, now).is_none());
        /* Another VM is not held back. */
        checks!(tr.compute_local_blocker(other_vm, second_pipe, false, 1, now).is_none());

        /* The stamps rise over both queues, and the fences signal in that order. */
        checks!(sa1 < sb1, sb1 < sa2, ctx(&a1) == ctx(&b1), ctx(&b1) == ctx(&a2));
        let seq = |f: &Fence| shim::fence_context_seqno(f.raw()).1;
        checks!(seq(&a1) < seq(&b1), seq(&b1) < seq(&a2));
        eqs!(ring.retire_hardirq(sa1, 1) => 1);
        checks!(sig(&a1), !sig(&b1), !sig(&a2));
        eqs!(ring.retire_hardirq(sa2, 1) => 2);
        checks!(sig(&b1), sig(&a2));

        /* Ray tracing and other compute of a VM still do not overlap, whichever queue sends it. */
        let (plain, _) = ok!(ring.push(true));
        ok!(tr.note_compute_for_test(vm, plain.clone(), false));
        let wait = ok!(ok!(tr.compute_local_blocker(vm, pipe, true, 1, now)));
        eqs!(wait.raw() => plain.raw());
        ring.abort_all(ECANCELED);
        let (traced, _) = ok!(ring.push(true));
        ok!(tr.note_compute_for_test(vm, traced.clone(), true));
        let wait = ok!(ok!(tr.compute_local_blocker(vm, pipe, false, 1, now)));
        eqs!(wait.raw() => traced.raw());
        ring.abort_all(ECANCELED);
    }

    /// A queue on a shared pipe reports only its own compute as pending: a fence of the other
    /// queue in its output would make its waiters wait for unrelated work.
    #[test]
    fn test_classic_own_compute() {
        use kernel::dma_fence::RawDmaFence;
        let ring = stamp_slot!(1);
        let (mut a, mut b) = (queue::OwnCompute::default(), queue::OwnCompute::default());
        checks!(a.pending(&ring).is_none(), a.timestamps_writer(&ring).is_none());
        let (a1, sa1) = ok!(ring.push(true));
        a.publish(sa1, true);
        /* B has published nothing yet. */
        checks!(b.pending(&ring).is_none(), b.timestamps_writer(&ring).is_none());
        let (a2, sa2) = ok!(ring.push(true));
        a.publish(sa2, false);
        let (b1, sb1) = ok!(ring.push(true));
        b.publish(sb1, false);
        eqs!(a.pending(&ring).map(|f| f.raw()) => Some(a2.raw()),
             b.pending(&ring).map(|f| f.raw()) => Some(b1.raw()),
             a.timestamps_writer(&ring).map(|f| f.raw()) => Some(a1.raw()),
             a.target() => (sa2 as u32) * 0x100, b.target() => (sb1 as u32) * 0x100);
        checks!(b.timestamps_writer(&ring).is_none());

        eqs!(ring.retire_hardirq(sa1, 1) => 1);
        checks!(a.timestamps_writer(&ring).is_none(), a.pending(&ring).is_some());
        /* A is done, while the ring is not. */
        eqs!(ring.retire_hardirq(sa2, 1) => 1, ring.in_flight() => 1);
        checks!(a.pending(&ring).is_none(), b.pending(&ring).is_some());

        /* A reset ends the work of both; the ring then serves them again. */
        let (a3, sa3) = ok!(ring.push(true));
        a.publish(sa3, false);
        ring.abort_all(EIO);
        checks!(a.pending(&ring).is_none(), b.pending(&ring).is_none());
        eqs!(shim::fence_error(a3.raw()) => EIO.to_errno(),
             shim::fence_error(b1.raw()) => EIO.to_errno());
        let (b2, sb2) = ok!(ring.push(true));
        b.publish(sb2, false);
        eqs!(b.pending(&ring).map(|f| f.raw()) => Some(b2.raw()),
             ring.retire_hardirq(sb2, 1) => 1, shim::fence_error(b2.raw()) => 0);
    }

    /// Waits for one ring merge to the latest, which must not lose the timestamps that the host
    /// has yet to write for a command of another queue before it.
    #[test]
    fn test_classic_shared_ring_host_ts() {
        use kernel::dma_fence::{Fence, FenceChain, RawDmaFence};
        const VM: u32 = 9;
        let ring = stamp_slot!(1);
        let submit = |own: &mut queue::OwnCompute, ts: bool| {
            let mut prep = Value::value(ring.prepare(true))?;
            let writes = if ts {
                Some(Value::value(fence::TsDropNode::new(KVec::new()))?)
            } else { None };
            let (f, stamp) = Value::value(ring.push_full(&mut prep, writes, fence::FwTimes::None))?;
            own.publish(stamp, ts);
            fence::export_source(&f, own.source(&ring, 15, VM, 4));
            Some((f, stamp))
        };
        /* Whether a new command takes a wait for `f` in firmware, and with timestamps pending. */
        let takes = |f: &Fence, no_query_access: bool| {
            let mut w = queue::FwWaits::new();
            (w.adopt(f, VM, no_query_access), w.has_host_ts())
        };

        let (mut a, mut b) = (queue::OwnCompute::default(), queue::OwnCompute::default());
        let ((a1, sa1), (b1, _)) = (ok!(submit(&mut a, true)), ok!(submit(&mut b, false)));
        checks!(b.timestamps_writer(&ring).is_none(), ring.host_timestamps_pending());
        let src = ok!(sksm_fw_src(&b1));
        eqs!((src.qid, src.ts, src.vm, src.gen) => (15, u64::from(b.target()), VM, 4));

        /* C waits for B1, which came after A1 on the ring; for both in one fence; and for a
         * timeline of both. If it reads queries, it must wait for the host each time. */
        let both = ok!(shim::OutFence::new()).arm(&[a1.raw(), b1.raw()], None);
        let tl = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        tl.add_point(ok!(FenceChain::new()), &a1, 1);
        tl.add_point(ok!(FenceChain::new()), &b1, 2);
        let line = ok!(tl.fence_get());
        for f in [&b1, &both, &line] {
            eqs!(takes(f, false) => (false, false), takes(f, true) => (true, true));
        }

        /* With them written, the ring's commands are waited for in firmware again. */
        eqs!(ring.retire_hardirq(sa1, 1) => 1);
        let (b2, _) = ok!(submit(&mut b, false));
        eqs!(takes(&b2, false) => (true, false));
        ring.abort_all(ECANCELED);
    }

    /// A failed command cancels one that waits for it from another queue on the same ring, and
    /// no other command there or on another VM's ring.
    #[test]
    fn test_classic_shared_ring_failure() {
        use kernel::dma_fence::RawDmaFence;
        let (ring, other) = (stamp_slot!(1), stamp_slot!(2));
        let ((a, sa), (o, so)) = (ok!(ring.push(true)), ok!(other.push(true)));
        let ((b, sb), (c, sc)) = (ok!(ring.push(true)), ok!(ring.push(true)));
        ring.set_producer(sb, &a);
        checks!(ring.fail_entry(sa, EIO));
        eqs!(ring.retire_hardirq(sc, 1) => 2, other.retire_hardirq(so, 1) => 1);
        eqs!(shim::fence_error(a.raw()) => EIO.to_errno(),
             shim::fence_error(b.raw()) => ECANCELED.to_errno(),
             shim::fence_error(c.raw()) => 0, shim::fence_error(o.raw()) => 0);
    }

    /// The queues on a pipe keep separate duration histories and deadlines.
    #[test]
    fn test_classic_compute_owner() {
        use kernel::time::{delay::fsleep, Delta};
        let ring = stamp_slot!(1);
        let (a, b) = (ok!(fence::ComputeOwner::new(500)), ok!(fence::ComputeOwner::new(9_000)));
        eqs!(ring.head_timeout_ms() => None);
        let ((_, sa), (_, sb)) = (ok!(ring.push_compute(&a)), ok!(ring.push_compute(&b)));
        eqs!(ring.head_timeout_ms() => Some(500), a.ewma_us() => 0);
        fsleep(Delta::from_millis(2));
        eqs!(ring.retire_hardirq(sa, 1) => 1);
        checks!(a.ewma_us() != 0);
        /* The deadline is now that of B, whose history A's command did not touch. */
        eqs!(b.ewma_us() => 0, ring.head_timeout_ms() => Some(9_000));
        let before = a.ewma_us();
        fsleep(Delta::from_millis(2));
        eqs!(ring.retire_hardirq(sb, 1) => 1, ring.head_timeout_ms() => None,
             a.ewma_us() => before);
        checks!(b.ewma_us() != 0);
        /* A slot that is not shared names no owner, and keeps its registered deadline. */
        let _ = ok!(ring.push(true));
        eqs!(ring.head_timeout_ms() => None);
        ring.abort_all(ECANCELED);
    }

    /// On a shared pipe the fence context does not tell whose work a queue waits for.
    #[test]
    fn test_classic_published_by() {
        let ring = stamp_slot!(1);
        let owner = ok!(fence::ComputeOwner::new(2_000));
        let mut tr = ok!(fw::ClassicEngineTrack::new());
        let ((fa, _), (fb, _)) = (ok!(ring.push(true)), ok!(ring.push(true)));
        for (queue, f) in [(1u32, &fa), (2, &fb)] {
            ok!(tr.note_comp_timing_for_test(fw::ClassicCompTiming {
                vm_id: 1,
                queue,
                fence: f.clone(),
                slot: ring.clone(),
                owner: owner.clone(),
                published_ns: fence::now_ns(),
            }));
        }
        checks!(tr.published_by(1, &fa), !tr.published_by(1, &fb),
                tr.published_by(2, &fb), !tr.published_by(2, &fa), !tr.published_by(3, &fa));
        ring.abort_all(ECANCELED);
    }

    /// Two queues batch records for one pipe. The later submission's head covers the earlier
    /// one, whose own record must not move the head back once it is flushed.
    #[test]
    fn test_classic_shared_compute_tx() {
        let rec = |head: u16, seq: u64, new_queue: bool| queue::ClassicComputeSubmit {
            qinfo_va: 0x3000, head, event_id: 15, new_queue, entries: 1, pipe_id: 0, seq,
        };
        let mb = FakeMailbox::new();
        let (mut a, mut b) = (queue::DoorbellBatch::new(&mb), queue::DoorbellBatch::new(&mb));
        a.publish_classic_compute(rec(1, 1, true), 2, false, false);
        /* A holds its next two back; B publishes after them, and rings at once. */
        a.publish_classic_compute(rec(2, 2, false), 2, true, true);
        a.publish_classic_compute(rec(3, 3, false), 2, true, true);
        eqs!(mb.tx_len.get() => 1);
        b.publish_classic_compute(rec(4, 4, false), 2, false, false);
        eqs!(mb.tx_len.get() => 2, mb.tx_rec(1) => Some((2, 0x3000, 4, 15, false)));
        a.flush();
        eqs!(mb.tx_len.get() => 2, mb.holds.get() => 0);
        /* A's next submission goes out as before. */
        a.publish_classic_compute(rec(5, 5, false), 2, false, false);
        eqs!(mb.tx_len.get() => 3, mb.tx_rec(2) => Some((2, 0x3000, 5, 15, false)));

        let mut marks = fw::ClassicComputeTxMarks::new();
        checks!(marks.admit(0, 1, true), marks.admit(0, 3, false), !marks.admit(0, 2, false),
                !marks.admit(0, 3, false), marks.admit(0, 4, false),
                /* Each pipe has its own order, and a new queue starts one again. */
                marks.admit(1, 1, false), marks.admit(0, 2, true), marks.admit(0, 3, false));
    }
    #[test]
    fn test_leaf_error_during_signal_check() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use kernel::dma_fence::{Fence, FenceContexts, FenceObject, FenceOps, RawDmaFence};

        struct LateError(AtomicU32);

        #[vtable]
        impl FenceOps for LateError {
            fn get_driver_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
                c"aurora-test"
            }

            fn get_timeline_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
                c"late-error"
            }

            fn signaled(self: &FenceObject<Self>) -> bool {
                if self.0.fetch_sub(1, Ordering::Relaxed) != 1 {
                    return false;
                }
                self.set_error(EIO);
                true
            }
        }

        let ctx = ok!(FenceContexts::new(1, c"aurora-test", kernel::static_lock_class!()));
        for poll in [1, 2] {
            let obj = ok!(ctx.new_fence(0, LateError(AtomicU32::new(poll))));
            let f = Fence::from_fence(&obj);
            eqs!(shim::fence_leaves(&f, &mut [None]) => None,
                 shim::fence_error(f.raw()) => EIO.to_errno());
        }
    }
    #[test]
    fn test_failed_output_with_live_children() {
        use kernel::dma_fence::RawDmaFence;
        let slot = stamp_slot!(6);
        let (child, stamp) = ok!(slot.push(true));
        let out = ok!(shim::OutFence::new()).defer();
        shim::out_resolve(&out, &[child.raw()], Some(EIO));
        checks!(!shim::fence_is_signaled(out.raw()));
        eqs!(shim::fence_leaves(&out, &mut [None]) => None,
             slot.retire_hardirq(stamp, 1) => 1,
             shim::fence_leaves(&out, &mut [None]) => None,
             shim::fence_error(out.raw()) => EIO.to_errno());
    }
    #[test]
    fn test_large_host_wait_keeps_middle_error() {
        use kernel::dma_fence::RawDmaFence;
        let (a, b) = (stamp_slot!(6), stamp_slot!(7));
        let (mut inputs, mut waits, mut fw) = (KVec::new(), KVec::new(), queue::FwWaits::new());
        let mut last = [0; 2];
        for ((slot, count), stamp) in [(&a, 33), (&b, 32)].into_iter().zip(&mut last) {
            for _ in 0..count {
                let (f, value) = ok!(slot.push(true));
                *stamp = value;
                ok!(inputs.push(f, GFP_KERNEL));
            }
        }
        let mut failed = false;
        ok!(queue::settle_inputs_max(
            &mut inputs, &mut waits, &mut failed, 0, None, false, &mut fw, 7, 1,
        ));
        checks!(inputs.is_empty(), !failed);
        eqs!(waits.len() => 65);
        let mut gate = None;
        let waiting = ok!(queue::next_wait(&mut gate, &mut waits, &mut failed));
        eqs!(waiting.raw() => ok!(waits.last()).raw());
        checks!(a.fail_entry(last[0], EIO));
        eqs!(b.retire_hardirq(last[1], 1) => 32);
        checks!(queue::next_wait(&mut gate, &mut waits, &mut failed).is_some(), !failed);
        eqs!(waits.len() => 33, a.retire_hardirq(last[0], 1) => 33);
        checks!(queue::next_wait(&mut gate, &mut waits, &mut failed).is_none(),
                waits.is_empty(), failed);
    }
    #[test]
    fn test_out_fence() {
        use kernel::dma_fence::RawDmaFence;
        use shim::{fence_is_signaled as is_sig, fence_leaves as leaves, out_resolve as res};
        let sig = |f: &kernel::dma_fence::Fence| {
            // SAFETY: `f` holds a reference.
            let flags = unsafe { (*f.raw()).flags };
            flags & (1 << kernel::bindings::dma_fence_flag_bits_DMA_FENCE_FLAG_SIGNALED_BIT) != 0
        };
        let of = || Value::value(shim::OutFence::new());
        let (comp, rend, mut lv) = (stamp_slot!(6), stamp_slot!(7), [const { None }; 8]);
        let ((c, sc), (r, sr)) = (ok!(comp.push(true)), ok!(rend.push(false)));
        let out = ok!(of()).arm(&[c.raw(), r.raw()], None);
        eqs!(leaves(&out, &mut lv) => Some(2)); checks!(!sig(&out));
        eqs!(comp.retire_hardirq(sc, 1) => 1); checks!(!sig(&out));
        eqs!(leaves(&out, &mut lv[2..]) => Some(1), rend.retire_hardirq(sr, 1) => 1,
            c4_fence_err(&out) => 0, leaves(&out, &mut lv[3..]) => Some(0));
        checks!(sig(&out));
        let mut last_c = None;
        for (armed, want) in [(None, ETIMEDOUT), (Some(EIO), EIO)] {
            let (c, _) = ok!(comp.push(true));
            let out = ok!(of()).arm(&[c.raw()], armed);
            comp.abort_all(ETIMEDOUT);
            checks!(is_sig(out.raw())); eqs!(c4_fence_err(&out) => want.to_errno());
            last_c = Some(c);
        }
        let o1 = ok!(of()).arm(&[ok!(last_c).raw()], None);
        let o2 = ok!(of()).arm(&[core::ptr::null_mut()], Some(EIO));
        checks!(sig(&o1), sig(&o2));
        eqs!(c4_fence_err(&o1) => ETIMEDOUT.to_errno(), c4_fence_err(&o2) => EIO.to_errno());
        let ((c, sc), out) = (ok!(comp.push(true)), ok!(of()).defer());
        checks!(!is_sig(out.raw())); eqs!(leaves(&out, &mut lv[3..4]) => Some(1));
        res(&out, &[c.raw()], None); checks!(!sig(&out));
        eqs!(leaves(&out, &mut lv[4..]) => Some(1), comp.retire_hardirq(sc, 1) => 1,
            c4_fence_err(&out) => 0);
        checks!(sig(&out));
        let out = ok!(of()).defer(); res(&out, &[], Some(ECANCELED));
        checks!(sig(&out)); eqs!(c4_fence_err(&out) => ECANCELED.to_errno());
        let slots = [stamp_slot!(20), stamp_slot!(21), stamp_slot!(22), stamp_slot!(23)];
        let (r, sr) = ok!(rend.push(false));
        let p = [ok!(slots[0].push(true)), ok!(slots[1].push(true)),
            ok!(slots[2].push(true)), ok!(slots[3].push(false))];
        let raws = [p[0].0.raw(), p[1].0.raw(), p[2].0.raw(), r.raw(), p[3].0.raw()];
        let out = ok!(of()).arm(&raws, None);
        eqs!(leaves(&out, &mut lv[..5]) => Some(5));
        for (s, (_, st)) in slots.iter().zip(p.iter()) {
            eqs!(s.retire_hardirq(*st, 1) => 1); checks!(!sig(&out));
        }
        eqs!(rend.retire_hardirq(sr, 1) => 1, c4_fence_err(&out) => 0); checks!(sig(&out));
    }
    #[test]
    fn test_fw_wait_merge() {
        use queue::fw_wait_merge as m;
        let (mut h, s) = ([None; 3], |q, t| c4_fw_src(q, t, 1));
        eqs!(m(&mut h, s(4, 10)) => Some((0, true)), m(&mut h, s(4, 9)) => Some((0, false)),
            m(&mut h, s(4, 12)) => Some((0, true)), h[0] => Some(s(4, 12)),
            m(&mut h, s(5, 1)) => Some((1, true)), m(&mut h, s(6, 1)) => Some((2, true)),
            m(&mut h, s(7, 1)) => None, m(&mut h, s(5, 3)) => Some((1, true)));
    }
    #[test]
    fn test_compute_kick_parent() {
        let mut p = queue::KickParent::none();
        eqs!(p.take(41) => 0, p.take(42) => 42);
        p.clear(); eqs!(p.take(57) => 0, p.take(58) => 58);
    }
    #[test]
    fn test_sksm_render_pairs() {
        eqs!(fw::SKSM_RENDER_GRAPH_SLOTS => fw::SKSM_COMP_GRAPH_SLOTS);
        let comp_end = fw::SKSM_COMP_QID_BASE + fw::SKSM_COMP_GRAPH_SLOTS as u32;
        let (comp, mut seen) = (fw::SKSM_COMP_QID_BASE..comp_end, [0u64; 2]);
        for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
            let (ta, fs) = fw::sksm_render_pair_qids(pair);
            eqs!(ta % 2 => 0, fs => ta + 1, fw::sksm_render_pair_of(ta) => pair);
            checks!(fs < chip::MAX_QIDS, !comp.contains(&ta) && !comp.contains(&fs));
            for q in [ta, fs] {
                let (w, bit) = ((q / 64) as usize, 1u64 << (q % 64));
                eqs!(*ok!(seen.get(w)) & bit => 0); *ok!(seen.get_mut(w)) |= bit;
            }
            if pair < 16 { eqs!((ta, fs) => (2 * pair, 2 * pair + 1)); } else { checks!(ta >= 64); }
            let (pb, fl) = (2 + pair as usize, 129 + pair as usize);
            checks!((pb + 1) * 0x10 <= chip::PAGE_SIZE, (fl + 1) * 0x40 <= chip::PAGE_SIZE,
                fl > comp_end as usize);
        }
        eqs!(seen[0].count_ones() + seen[1].count_ones() => 2 * fw::SKSM_RENDER_GRAPH_SLOTS as u32);
    }
    #[test]
    fn test_sksm_render_checkout_prefers_warm() {
        use fw::render_checkout_slot as p;
        let n = fw::SKSM_RENDER_GRAPH_SLOTS as u32;
        let (two, all, last) = ((1 << 9) | (1 << 4), u32::MAX >> (u32::BITS - n), n - 1);
        let rest = all & !(1 << last);
        eqs!(p(0, 0, 0) => Some(0), p(0b0111, 0, 0) => Some(3), p(0, 1 << 5, 1 << 5) => Some(5),
            p(0b0001, two, two) => Some(4), p(1 << 4, 1 << 4, 1 << 4) => Some(0),
            p(0, 1 << 6, (1 << 2) | (1 << 6)) => Some(6),
            p(1 << 6, 1 << 6, (1 << 2) | (1 << 6)) => Some(2), p(0b0001, 0, 1 << 3) => Some(3),
            p(all, all, all) => None, p(rest, 0, 0) => Some(last),
            p(rest, 1 << last, 1 << last) => Some(last), p(rest, 0, 1 << last) => Some(last));
    }
    #[test]
    fn test_sksm_checkout_never_sweeps_quarantine() {
        use file::QuotaKind::SksmRenderGraph as RG;
        let quota = ok!(file::FileQuota::new(ok!(chip::lookup_by_id(0x8140))));
        let w = fw::QuarantineWaiting::new(); checks!(!w.sweep_due());
        let (q0, mut in_use) = (ok!(quota.claim(RG)), 1u32);
        w.entered(false); checks!(w.sweep_due());
        let (next, slot) = (ok!(quota.claim(RG)), ok!(fw::render_checkout_slot(in_use, 0, 0)));
        eqs!(slot => 1); in_use |= 1 << slot; w.left(false); checks!(!w.sweep_due());
        in_use &= !(1 | (1 << slot)); drop((q0, next)); eqs!(in_use => 0);
        for (en, st, want) in [
            (true, true, false), (true, false, true), (false, false, false), (false, true, false),
        ] {
            if en { w.entered(st); } else { w.left(st); } eqs!(w.sweep_due() => want);
        }
        w.entered(false); w.clear(); checks!(!w.sweep_due());
        /* A graph kept over a deep sleep is no longer swept, and counts once. */
        let (mut fresh, mut held) = (false, true);
        w.entered(fresh); w.entered(held); w.hold(&mut held); checks!(w.sweep_due());
        w.hold(&mut fresh); checks!(fresh, held, !w.sweep_due());
        w.hold(&mut fresh); w.left(fresh); checks!(!w.sweep_due());
        let (mut claims, mut in_use) = (KVec::<file::QuotaClaim>::new(), 0u32);
        for _ in 0..fw::SKSM_RENDER_GRAPH_SLOTS {
            ok!(claims.push(ok!(quota.claim(RG)), GFP_KERNEL));
            let slot = ok!(fw::render_checkout_slot(in_use, 0, 0));
            in_use |= 1 << slot; if slot % 2 == 0 { w.entered(false); }
        }
        let all = u32::MAX >> (u32::BITS - fw::SKSM_RENDER_GRAPH_SLOTS as u32);
        eqs!(in_use => all, fw::render_checkout_slot(in_use, 0, 0) => None);
        checks!(quota.claim(RG).is_ok(), w.sweep_due());
    }
    struct TestGraph<'a> {
        retained: KBox<TestRetained<'a>>, bulk: Option<TestBulk<'a>>, done: bool,
    }
    struct TestRetained<'a> { bytes: [u8; 64], drops: &'a core::sync::atomic::AtomicU32 }
    struct TestBulk<'a>(&'a core::sync::atomic::AtomicU32);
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
        fn new(
            bytes: [u8; 64], kept: &'a core::sync::atomic::AtomicU32,
            bulks: &'a core::sync::atomic::AtomicU32, done: bool,
        ) -> Option<Self> {
            Some(Self {
                retained: Value::value(KBox::new(TestRetained { bytes, drops: kept }, GFP_KERNEL))?,
                bulk: Some(TestBulk(bulks)), done,
            })
        }
    }
    #[test]
    fn test_sksm_idle_shrink() {
        use core::sync::atomic::{AtomicU32, Ordering::Relaxed};
        use fw::ShrinkStep::{Shrunk, Wait};
        use kernel::time::{Delta, Instant, Monotonic};
        let (ms, t0) = (Delta::from_millis, Instant::<Monotonic>::now());
        let (kept, bulks) = (AtomicU32::new(0), AtomicU32::new(0));
        let g = |done| TestGraph::new([0; 64], &kept, &bulks, done);
        let mut pool = fw::IdlePool::<TestGraph<'_>, 8>::new();
        eqs!(fw::SKSM_GRAPH_IDLE_SHRINK => ms(5000), pool.shrink_step(t0, 0) => Wait(None));
        for i in [1, 2, 4, 6] { pool.put(i, ok!(g(true)), t0); }
        eqs!(pool.occupied() => 0b0101_0110, pool.warm() => 0b0101_0110,
            pool.shrink_step(t0 + ms(3000), 0) => Wait(Some(ms(2000))));
        pool.put(7, ok!(g(true)), t0 + ms(4000));
        let t5 = t0 + ms(5000);
        eqs!(pool.shrink_step(t5, 0) => Shrunk(2), pool.shrink_step(t5, 0) => Shrunk(4),
            pool.shrink_step(t5, 0) => Shrunk(6), pool.shrink_step(t5, 0) => Wait(Some(ms(4000))),
            pool.warm() => (1 << 1) | (1 << 7), pool.occupied() => 0b1101_0110,
            pool.shrink_step(t0 + ms(9000), 0) => Shrunk(7),
            pool.shrink_step(t0 + ms(29_999), 0) => Wait(Some(ms(1))),
            pool.warm() => 1 << 1, pool.occupied() => 0b1101_0110,
            fw::render_checkout_slot(0, pool.warm() as u32, pool.occupied() as u32) => Some(1),
            bulks.load(Relaxed) => 4, kept.load(Relaxed) => 0,
            pool.shrink_step(t0 + ms(30_000), 0) => Shrunk(1),
            pool.shrink_step(t0 + ms(30_000), 0) => Wait(None),
            pool.warm() => 0, pool.occupied() => 0b1101_0110,
            bulks.load(Relaxed) => 5, kept.load(Relaxed) => 0);
        let mut out = ok!(pool.take(6)); checks!(out.bulk.is_none());
        out.bulk = Some(TestBulk(&bulks)); pool.put(6, out, t0 + ms(600_000));
        eqs!(pool.shrink_step(t0 + ms(600_001), 0) => Wait(Some(ms(29_999))));
        pool.clear(); eqs!(bulks.load(Relaxed) => 6, kept.load(Relaxed) => 5);
        let mut pool = fw::IdlePool::<TestGraph<'_>, 8>::new();
        for i in [0, 1, 2] { pool.put(i, ok!(g(true)), t0); }
        let (out, t10) = (pool.take(1), t0 + ms(10_000)); checks!(out.is_some());
        eqs!(pool.shrink_step(t10, 1 << 0) => Wait(Some(ms(20_000))),
            pool.warm() => (1 << 0) | (1 << 2), pool.shrink_step(t10, 0) => Shrunk(2),
            pool.shrink_step(t10, 0) => Wait(Some(ms(20_000))));
        if let Some(out) = out { pool.put(1, out, t10); }
        eqs!(pool.shrink_step(t0 + ms(12_000), 0) => Wait(Some(ms(3000))),
            pool.shrink_step(t0 + ms(15_000), 0) => Shrunk(1),
            pool.warm() => 1 << 0, pool.occupied() => 0b0111);
        pool.put(3, ok!(g(false)), t0);
        eqs!(pool.shrink_step(t0 + ms(15_000), 0) => Wait(Some(ms(5000))),
            pool.warm() => (1 << 0) | (1 << 3));
        pool.clear(); eqs!(bulks.load(Relaxed) => 10, kept.load(Relaxed) => 9);
    }

    #[test]
    fn test_sksm_warm_graph_reuse() {
        use core::sync::atomic::{AtomicU32, Ordering::Relaxed};
        use fw::ShrinkStep::{Shrunk, Wait};
        use kernel::time::{Delta, Instant, Monotonic};
        let (ms, start) = (Delta::from_millis, Instant::<Monotonic>::now());
        let (kept, bulks) = (AtomicU32::new(0), AtomicU32::new(0));
        let mut pool = fw::IdlePool::<TestGraph<'_>, 4>::new();
        pool.put(2, ok!(TestGraph::new([0; 64], &kept, &bulks, true)), start);
        for round in 0..3 {
            let checkout = start + ms(round * 30_000 + 29_999);
            eqs!(pool.shrink_step(checkout, 0) => Wait(Some(ms(1))));
            let graph = ok!(pool.take(2));
            checks!(graph.bulk.is_some());
            eqs!(pool.shrink_step(checkout + ms(1), 0) => Wait(None), bulks.load(Relaxed) => 0);
            pool.put(2, graph, checkout + ms(1));
        }
        let expiry = start + ms(120_000);
        eqs!(pool.shrink_step(expiry - ms(1), 0) => Wait(Some(ms(1))),
            pool.shrink_step(expiry, 1 << 2) => Wait(None), bulks.load(Relaxed) => 0,
            pool.shrink_step(expiry, 0) => Shrunk(2), bulks.load(Relaxed) => 1,
            pool.occupied() => 1 << 2, kept.load(Relaxed) => 0);
        pool.put(1, ok!(TestGraph::new([0; 64], &kept, &bulks, false)), expiry);
        let due = expiry + ms(30_000);
        eqs!(pool.shrink_step(due, 0) => Wait(Some(fw::SKSM_GRAPH_IDLE_SHRINK)),
            pool.shrink_step(due + ms(5000), 0) => Wait(Some(fw::SKSM_GRAPH_IDLE_SHRINK)),
            pool.warm() => 1 << 1, bulks.load(Relaxed) => 1);
    }

    #[test]
    fn test_pressure_warm_pool_shrink() {
        use core::sync::atomic::{AtomicU32, Ordering::Relaxed};
        use fw::CachedPairStep::{Scrub, Trim, Wait};
        use kernel::time::{Delta, Instant, Monotonic};
        let (ms, t0) = (Delta::from_millis, Instant::<Monotonic>::now());
        let (kept, bulks) = (AtomicU32::new(0), AtomicU32::new(0));
        let g = |done| TestGraph::new([0; 64], &kept, &bulks, done);
        let mut pool = fw::IdlePool::<TestGraph<'_>, 8>::new();
        pool.put(1, ok!(g(true)), t0);
        pool.put(3, ok!(g(false)), t0);
        /* Normal timer keeps slot 1 warm; pressure shrink releases even the last warm
         * finished graph while leaving in-flight (done=false) and held slots alone. */
        eqs!(pool.shrink_all_warm(1 << 1) => 0, pool.warm() => (1 << 1) | (1 << 3));
        eqs!(pool.shrink_all_warm(0) => 1, pool.warm() => 1 << 3, bulks.load(Relaxed) => 1);
        pool.clear();

        /* Classic cached pairs: keep_warm=true keeps the lowest scrubbed pair warm,
         * while keep_warm=false trims it immediately (still honoring scrub & quarantine). */
        let pairs = [Some((0u64, ms(10))), Some((42u64, ms(100)))];
        eqs!(
            fw::cached_pair_step_ex(&pairs, true, true) => Scrub(1),
            fw::cached_pair_step_ex(&[Some((0u64, ms(10)))], true, true) => Wait(Some(ms(29_990))),
            fw::cached_pair_step_ex(&[Some((0u64, ms(10)))], true, false) => Trim(0),
            fw::cached_pair_step_ex(&[Some((0u64, ms(10)))], false, false)
                => Wait(Some(fw::CLASSIC_RENDER_TRIM_IDLE))
        );
    }
    #[test]
    fn test_sksm_shrink_keeps_retained_set() {
        use core::sync::atomic::{AtomicU32, Ordering::Relaxed};
        use fw::ShrinkStep::{Shrunk, Wait};
        use kernel::time::{Delta, Instant, Monotonic};
        use queue::{CompObj, RendObj, SKSM_COMPUTE_MAPS as CM, SKSM_RENDER_MAPS as RM};
        for m in CM.iter() { eqs!(m.bulk => m.obj == CompObj::Pool); }
        for m in RM.iter() {
            eqs!(m.bulk => !matches!(m.obj, RendObj::TaKickRing | RendObj::FsKickRing
                | RendObj::Descriptors | RendObj::PbPageList | RendObj::Metrics));
        }
        let check = |lo: &[(u64, u64)], bk: &[(u64, u64)], kt: &[(u64, u64)]| {
            for (i, &(va, n)) in bk.iter().enumerate() {
                if n != 0 { eqs!(*ok!(lo.get(i)) => (va, n)); }
            }
            for &(kva, kn) in kt.iter().filter(|r| r.1 != 0) {
                for &(va, n) in bk.iter().filter(|r| r.1 != 0) {
                    checks!(kva + kn <= va || va + n <= kva);
                }
            }
        };
        for is_m5 in [false, true] {
            for qid in 32..64u32 {
                let (lay, mut k) = (queue::SksmComputeLayout::new(is_m5, qid), KVec::new());
                for m in CM.iter().filter(|m| !m.bulk) {
                    ok!(k.push(lay.range(m.obj), GFP_KERNEL));
                }
                eqs!(lay.bulk_lower_ranges() => lay.lower_ranges());
                check(&lay.lower_ranges(), &lay.bulk_lower_ranges(), &k);
            }
            for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
                let lay = queue::SksmRenderLayout::new(cmd::PbLayout::new(is_m5, 24 << 30), pair);
                let mut k = KVec::new();
                for m in RM.iter().filter(|m| !m.bulk) {
                    ok!(k.push(lay.range(m.obj), GFP_KERNEL));
                }
                check(&lay.lower_ranges(), &lay.bulk_lower_ranges(), &k);
                let pb = lay.range(RendObj::PbPageList);
                checks!(!lay.bulk_lower_ranges().contains(&pb), lay.lower_ranges().contains(&pb));
            }
        }
        /* 4-cluster non-M5 SKSM (T6041) 0x80000 operand state stays disjoint from CompObj::Pool. */
        for qid in 32..64u32 {
            let lay = queue::SksmComputeLayout::new_for_clusters(false, true, 4, qid);
            let mut k = KVec::new();
            for m in CM.iter().filter(|m| !m.bulk) {
                ok!(k.push(lay.range(m.obj), GFP_KERNEL));
            }
            assert_disjoint_aligned(&lay.client_ranges());
            eqs!(lay.bulk_lower_ranges() => lay.lower_ranges());
            check(&lay.lower_ranges(), &lay.bulk_lower_ranges(), &k);
        }
        let (ms, t0) = (Delta::from_millis, Instant::<Monotonic>::now());
        let (kept, bulks) = (AtomicU32::new(0), AtomicU32::new(0));
        let (mut pool, mut addrs) =
            (fw::IdlePool::<TestGraph<'_>, 4>::new(), [core::ptr::null::<TestRetained<'_>>(); 3]);
        for (i, addr) in addrs.iter_mut().enumerate() {
            let bytes = core::array::from_fn(|k| (i * 64 + k) as u8);
            let g = ok!(TestGraph::new(bytes, &kept, &bulks, true));
            *addr = &*g.retained; pool.put(i, g, t0);
        }
        let (t5, t10) = (t0 + ms(5000), t0 + ms(10_000));
        eqs!(pool.shrink_step(t5, 0) => Shrunk(1), pool.shrink_step(t5, 0) => Shrunk(2),
            pool.shrink_step(t5, 0) => Wait(Some(ms(25_000))),
            bulks.load(Relaxed) => 2, kept.load(Relaxed) => 0);
        for (i, &addr) in addrs.iter().enumerate() {
            let mut g = ok!(pool.take(i));
            eqs!(g.bulk.is_some() => i == 0); checks!(core::ptr::eq(&*g.retained, addr));
            for (k, &b) in g.retained.bytes.iter().enumerate() { eqs!(b => (i * 64 + k) as u8); }
            if g.bulk.is_none() { g.bulk = Some(TestBulk(&bulks)); }
            checks!(core::ptr::eq(&*g.retained, addr)); pool.put(i, g, t5);
        }
        eqs!(pool.warm() => 0b0111, kept.load(Relaxed) => 0,
            pool.shrink_step(t10, 0) => Shrunk(1), pool.shrink_step(t10, 0) => Shrunk(2),
            kept.load(Relaxed) => 0);
        pool.clear(); eqs!(bulks.load(Relaxed) => 5, kept.load(Relaxed) => 3);
    }
    #[test]
    fn test_process_pool_shares() {
        use file::{may_take as mt, share_reserve as sr, QuotaKind as Q};
        checks!(mt(0, 31, 32, false), mt(16, 16, 32, false), !mt(16, 28, 32, false),
            mt(16, 20, 32, false), mt(27, 27, 32, true), !mt(28, 28, 32, true));
        eqs!(sr(20) => 2, sr(4) => 1);
        let spec = ok!(chip::lookup_by_id(0x8132));
        let (quota, mut held) = (ok!(file::FileQuota::new(spec)), KVec::new());
        let vms = quota.pool(Q::Vm);
        eqs!(vms as usize => spec.user_asid_count(), quota.pool(Q::Queue) => chip::MAX_QUEUE_POOL);
        while let Ok(c) = quota.claim(Q::Vm) { ok!(held.push(c, GFP_KERNEL)); }
        eqs!(held.len() as u32 => vms - sr(vms), quota.held(Q::Vm) => vms - sr(vms));
        let q = ok!(held.pop()); eqs!(quota.claim(Q::Vm).err() => Some(ENOSPC));
        drop(q); drop(ok!(quota.claim(Q::Vm))); drop(held); eqs!(quota.held(Q::Vm) => 0);
        let mut qs = KVec::new();
        for _ in 0..chip::MAX_QUEUE_POOL { ok!(qs.push(ok!(quota.claim(Q::Queue)), GFP_KERNEL)); }
        let (pairs, mut held_p) = (quota.pool(Q::ClassicRenderPair), KVec::new());
        while let Ok(c) = quota.claim(Q::ClassicRenderPair) { ok!(held_p.push(c, GFP_KERNEL)); }
        eqs!(held_p.len() as u32 => pairs - sr(pairs));
        checks!(Q::Vm.kept(), Q::ClassicRenderPair.kept(),
            !Q::Queue.kept(), !Q::SksmRenderGraph.kept());
    }
    #[test]
    fn test_second_render_graphs_leave_first_ones_their_share() {
        use file::QuotaKind::{SksmRenderGraph as First, SksmSecondGraph as Second};
        let quota = ok!(file::FileQuota::new(ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a))));
        let (desktop, program) = (1usize, 2usize);
        let mut held = KVec::new();
        let mut take = |process: usize, kind| -> bool {
            quota.claim_as(process, None, kind)
                .is_ok_and(|claim| held.push(claim, GFP_KERNEL).is_ok())
        };
        for _ in 0..2 { checks!(take(desktop, First), take(desktop, Second)); }
        /* One program with a context per window, each with two graphs while the share allows it.
         * The second graphs of the first windows must not cost the later ones their first. */
        let mut seconds = 0;
        for _ in 0..26 {
            checks!(take(program, First)); seconds += u32::from(take(program, Second));
        }
        eqs!(seconds => 12);
        /* First graphs alone still leave the others their part of the 32. */
        checks!(!take(program, First), !take(program, Second), take(desktop, First));
    }
    #[test]
    fn test_quarantined_second_graph_counts_as_first() {
        use file::QuotaKind::{SksmRenderGraph as First, SksmSecondGraph as Second};
        let quota = ok!(file::FileQuota::new(ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a))));
        let claim = ok!(quota.claim(Second));
        eqs!(quota.held(Second) => 1, quota.held(First) => 0);
        let claim = claim.quarantined().quarantined();
        eqs!(quota.held(Second) => 0, quota.held(First) => 1);
        drop(claim); eqs!(quota.held(First) => 0);
        let claim = ok!(quota.claim(First)).quarantined();
        eqs!(quota.held(First) => 1); drop(claim); eqs!(quota.held(First) => 0);
    }
    #[test]
    fn test_tier3_queue_pool_and_lease() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use file::QuotaKind as Q;

        let t6000 = ok!(chip::lookup_by_id(0x6000));
        let t8112 = ok!(chip::lookup_by_id(0x8112));
        let t8132 = ok!(chip::lookup_by_id(0x8132));
        let t8142 = ok!(chip::lookup_by_id(0x8142));
        eqs!(
            t6000.queue_pool() => chip::TIER3_QUEUE_LIMIT,
            t8112.queue_pool() => chip::TIER3_QUEUE_LIMIT,
            t8132.queue_pool() => chip::MAX_QUEUE_POOL,
            t8142.queue_pool() => chip::MAX_QUEUE_POOL
        );
        checks!(chip::TIER3_QUEUE_LIMIT > chip::MAX_QUEUE_POOL);

        let quota = ok!(file::FileQuota::new(t6000));
        eqs!(quota.pool(Q::Queue) => chip::TIER3_QUEUE_LIMIT);
        let mut claims = KVec::new();
        for _ in 0..(chip::MAX_QUEUE_POOL + 16) {
            ok!(claims.push(ok!(quota.claim(Q::Queue)), GFP_KERNEL));
        }
        eqs!(quota.held(Q::Queue) => chip::MAX_QUEUE_POOL + 16);
        drop(claims);

        let count = AtomicU32::new(0);
        for _ in 0..4 {
            assert!(fw::tier3_queue_try_inc(&count, 4).is_ok());
        }
        eqs!(fw::tier3_queue_try_inc(&count, 4).err() => Some(ENOSPC),
            count.load(Ordering::Acquire) => 4);
        count.fetch_sub(1, Ordering::AcqRel);
        assert!(fw::tier3_queue_try_inc(&count, 4).is_ok());
        eqs!(count.load(Ordering::Acquire) => 4);
    }
    #[test]
    fn test_killed_sched_page_parked_per_context() {
        use crate::fw::{FwObj, KilledSchedPages, SKSM_COMP_QID_BASE};
        let page = |va: u64| { let mut p = FwObj::empty(); p.gpu_va = va; p };
        let (q, mut k) = (SKSM_COMP_QID_BASE, KilledSchedPages::new());
        checks!(!k.holds_va(0x1000));
        k.park((1u128 << q) | (1u128 << 2), page(0x1000));
        checks!(k.holds_va(0x1000)); eqs!(k.killed_mask() => (1u128 << q) | (1u128 << 2));
        k.release(q); checks!(k.take_released().is_none()); eqs!(k.killed_mask() => 1u128 << 2);
        k.release(2); eqs!(ok!(k.take_released()).gpu_va => 0x1000);
        checks!(k.take_released().is_none(), !k.holds_va(0x1000));
        k.park(1u128 << q, page(0x2000)); k.release(u32::MAX); checks!(k.take_released().is_none());
        k.release(q); eqs!(ok!(k.take_released()).gpu_va => 0x2000);
    }
    #[test]
    fn test_killed_qid_last_resort() {
        use crate::fw::{avoid_mask, pick_qid, SKSM_COMP_QID_BASE as Q};
        let (qids, killed) = (Q..Q + 4, (1u128 << Q) | (1u128 << (Q + 1)));
        let (empty, busy) = ([0u64; 2], [(1u64 << (Q + 2)) | (1u64 << (Q + 3)), 0]);
        checks!(Q + 3 < 64);
        eqs!(pick_qid(&empty, qids.clone(), avoid_mask(killed, false)) => Some(Q + 2),
            pick_qid(&empty, qids.clone(), avoid_mask(killed, true)) => Some(Q),
            pick_qid(&busy, qids.clone(), killed) => Some(Q),
            pick_qid(&[u64::MAX; 2], qids, killed) => None);
    }
    #[test]
    fn test_old_owner_stamps_never_retire_new_work() {
        for base in [0u64, 157, 0x00ff_fff0] {
            let slot = stamp_slot!(32, base);
            let ((_, s1), (_, s2)) = (ok!(slot.push(true)), ok!(slot.push(true)));
            eqs!(s1 => base + 1);
            for st in if base == 0 { [0, 0x00ff_ffff] } else { [base, base - 1] } {
                eqs!(slot.retire_hardirq(st & 0x00ff_ffff, 1) => 0, slot.in_flight() => 2);
            }
            eqs!(slot.retire_hardirq(s1 & 0x00ff_ffff, 1) => 1,
                slot.retire_hardirq(s2 & 0x00ff_ffff, 1) => 1, slot.in_flight() => 0);
        }
    }
    #[test]
    fn test_g17p_unexecuted_command_never_succeeds() {
        use fence::FwTimes as T;
        let (slot, skip) = (stamp_slot!(32), [4000u64, 4000]);
        let (f1, _) = ok!(c4_slot_push(&slot, true, T::G17pCompute([1000, 2000])));
        let (f2, _) = ok!(c4_slot_push(&slot, true, T::G17pCompute([3000, 3000])));
        let (f3, _) = ok!(c4_slot_push(&slot, false, T::G17pRender(skip.as_ptr())));
        let (f4, s4) = ok!(c4_slot_push(&slot, true, T::M5Compute([0; 2])));
        eqs!(slot.retire_hardirq(s4, 1) => 4, c4_fence_err(&f1) => 0,
            c4_fence_err(&f2) => ENODATA.to_errno(), c4_fence_err(&f3) => ENODATA.to_errno(),
            c4_fence_err(&f4) => 0);
    }
    #[test]
    fn test_retire_times_in_firmware_ticks() {
        const HZ: u64 = fence::COMMAND_TIMESTAMP_HZ;
        let slot = stamp_slot!(9);

        /* No firmware times: the pass ends at the host counter, here at 1000 s. */
        let before = fence::now_ns();
        let (_f1, s1) = ok!(slot.push(true));
        let mut pass = None;
        eqs!(slot.retire_hardirq_with_feed(s1, 1000 * shim::timer_freq(), |start, end| {
            pass = Some((start, end));
        }) => 1);
        let elapsed = shim::ns_to_counter(fence::now_ns() - before, HZ).max(1);
        let (start, end) = ok!(pass);
        eqs!(end => 1000 * HZ);
        checks!(start < end, end - start <= elapsed);

        /* Firmware times: a 60 ms compute. */
        let slot = stamp_slot!(10);
        let owner = ok!(fence::ComputeOwner::new(2_000));
        let mut prep = ok!(slot.prepare(true));
        prep.owner = Some(owner.clone());
        let times = fence::FwTimes::G17pCompute([HZ, HZ + HZ * 60 / 1000]);
        let (_f2, s2) = ok!(slot.push_full(&mut prep, None, times));
        eqs!(slot.retire_hardirq(s2, 1) => 1, owner.ewma_us() => 60_000);
    }
    #[test]
    fn test_stamp_rollback_before_publish() {
        use kernel::dma_fence::RawDmaFence;
        let slot = stamp_slot!(9, 0x10);
        let ((f1, s1), (f2, s2)) = (ok!(slot.push(true)), ok!(slot.push(true)));
        eqs!((s1, s2) => (0x11, 0x12));
        checks!(!slot.rollback(s1, ECANCELED), slot.rollback(s2, ECANCELED),
            shim::fence_is_signaled(f2.raw()), !shim::fence_is_signaled(f1.raw()));
        eqs!(slot.in_flight() => 1);
        let (_f3, s3) = ok!(slot.push(true));
        eqs!(s3 => 0x12, slot.retire_hardirq(0x12, 1) => 2, slot.in_flight() => 0);
        checks!(!slot.rollback(s3, ECANCELED));
    }
    #[test]
    fn test_fault_fails_only_the_named_entry() {
        use kernel::dma_fence::RawDmaFence;
        use shim::fence_is_signaled as is_sig;
        let slot = stamp_slot!(9, 0x10);
        let ((f1, s1), (f2, s2), (f3, s3)) =
            (ok!(slot.push(true)), ok!(slot.push(true)), ok!(slot.push(true)));
        checks!(slot.fail_entry(s2, EIO), !is_sig(f1.raw()), !is_sig(f2.raw()));
        eqs!(slot.in_flight() => 3, slot.retire_hardirq(s1, 1) => 2);
        checks!(is_sig(f1.raw()), is_sig(f2.raw()), !is_sig(f3.raw()),
            !slot.fail_entry(s3 + 1, EIO));
        eqs!(c4_fence_err(&f1) => 0, c4_fence_err(&f2) => EIO.to_errno(),
            slot.retire_hardirq(s3, 1) => 1, slot.in_flight() => 0);
        let (f4, s4) = ok!(slot.push(true));
        checks!(slot.fail_entry(s4, EIO), is_sig(f4.raw()));
        eqs!(c4_fence_err(&f4) => EIO.to_errno());
        let ((f5, s5), (f6, _)) = (ok!(slot.push(true)), ok!(slot.push(true)));
        checks!(slot.fail_entry(s5 + 1, EIO)); slot.abort_all(ECANCELED);
        eqs!(c4_fence_err(&f5) => ECANCELED.to_errno(), c4_fence_err(&f6) => EIO.to_errno());
    }
    #[test]
    fn test_fw_times_charge_engine_time() {
        use fence::{FwTimes as T, ENGINE_COMPUTE, ENGINE_RENDER, ENGINE_TILING};
        let ((usage, slot), freq) = (c4_usage_slot!(), fence::COMMAND_TIMESTAMP_HZ);
        let ns = |t: u64| (t / freq) * 1_000_000_000 + (t % freq) * 1_000_000_000 / freq;
        let (comp, m5) = ([1000, 1000 + freq], [5000, 5000 + freq / 2, 6000, 6000 + 3 * freq]);
        let (g17p, unset) = ([9000, 9000 + freq / 4], [0u64, 77, 100, 200]);
        let tail = [6000 + 3 * freq - freq / 2, 6000 + 3 * freq + freq / 4];
        for (c, t) in [(true, T::M5Compute(comp)), (false, T::M5Render(m5.as_ptr())),
            (false, T::G17pRender(g17p.as_ptr())), (false, T::M5Render(unset.as_ptr()))] {
            ok!(c4_slot_push(&slot, c, t));
        }
        let (_, s5) = ok!(c4_slot_push(&slot, false, T::G17pRender(tail.as_ptr())));
        eqs!(slot.retire_hardirq(s5, 1) => 5, usage.ns(ENGINE_COMPUTE) => 1_000_000_000,
            usage.ns(ENGINE_TILING) => ns(freq / 2),
            usage.ns(ENGINE_RENDER) => 3_000_000_000 + ns(freq / 4));
    }
    #[test]
    fn test_render_stage_charged_alone() {
        use fence::{FwTimes, ENGINE_RENDER, ENGINE_TILING};
        let (usage, slot) = c4_usage_slot!();
        let ticks = [5000u64, 0, 6000, 6000 + fence::COMMAND_TIMESTAMP_HZ];
        let (_, stamp) = ok!(c4_slot_push(&slot, false, FwTimes::M5Render(ticks.as_ptr())));
        eqs!(slot.retire_hardirq(stamp, 1) => 1, usage.ns(ENGINE_TILING) => 0,
            usage.ns(ENGINE_RENDER) => 1_000_000_000);
    }

    #[test]
    fn test_user_timestamps_per_stage() {
        use fence::FwTimes;
        let ns = |t: u64| shim::counter_to_ns(t, fence::COMMAND_TIMESTAMP_HZ);
        let ord = |c: [u64; 4]| c[0] <= c[1] && c[2] <= c[3] && c[0] <= c[2] && c[1] <= c[3];
        let chk = |r: FwTimes, raw: &[u64; 4], ret: u64, want: [u64; 4]| {
            let g = r.user_ns(Some(raw), ret);
            eqs!(g => want);
            checks!(ord(g));
            g
        };
        let null = core::ptr::null();
        let (ts, fs, fe) = (24_000_000 - 4_800, 24_000_000, 24_002_400);
        let (te, ret, mid) = (fs - 1_200, ns(fe) + 5_000, ns(ts) + 1_000);
        let fb = [ns(fs), ns(fs), ns(fs), ns(fe)];
        for r in [
            FwTimes::M5Render(null),
            FwTimes::ClassicRender(null.cast()),
            FwTimes::Tier3Render(null.cast(), null.cast()),
        ] {
            let g = chk(r, &[ts, 0, fs, fe], ret, [ns(ts), ns(fs), ns(fs), ns(fe)]);
            eqs!(g[3] - g[2] => 100_000, g[3] - g[0] => 300_000);
            chk(r, &[ts, 0, fs, fe], mid, [ns(ts), mid, ns(fs), ns(fe)]);
            chk(r, &[ts, 0, fs, fe], 0, [ns(ts), ns(ts), ns(fs), ns(fe)]);
            for t in [[0, 0, fs, fe], [fs + 1, 0, fs, fe]] {
                chk(r, &t, ret, fb);
                chk(r, &t, 0, [0, 0, ns(fs), ns(fe)]);
            }
            chk(r, &[fs, ts, fs, fe], ret, fb);
            chk(r, &[ts, te, fs, fe], ret, [ns(ts), ns(te), ns(fs), ns(fe)]);
            for [a, b] in [[0, 0], [fs, 0], [fe, fs]] {
                chk(r, &[ts, te, a, b], ret, [ns(ts), ns(te), ret, ret]);
                chk(r, &[ts, te, a, b], 0, [ns(ts), ns(te), ns(te), ns(te)]);
            }
            for t in [Some([0, 0, 0, 0]), Some([ts, 0, fe, fs]), Some([0, 0, 0, fe]), None] {
                eqs!(r.user_ns(t.as_ref(), ret) => [ret; 4]);
            }
        }
        let g17p = FwTimes::G17pRender(null);
        for (raw, want) in [
            ([fs, fs, fs, fe], fb), ([fe, fe, fe, fs], [ret; 4]), ([0, 0, 0, fe], [ret; 4]),
        ] { eqs!(g17p.user_ns(Some(&raw), ret) => want); }
        for comp in [
            FwTimes::M5Compute([0, 0]), FwTimes::G17pCompute([0, 0]),
            FwTimes::ClassicCompute(null.cast()), FwTimes::Tier3Compute(null.cast()),
        ] {
            for (raw, want) in [
                ([fs, fe, 0, 0], [ns(fs), ns(fe)]),
                ([0, fe, 0, 0], [ret, ret]), ([fe, fs, 0, 0], [ret, ret]),
            ] { let g = comp.user_ns(Some(&raw), ret); eqs!([g[0], g[1]] => want); }
        }
        eqs!(FwTimes::None.user_ns(None, ret) => [ret; 4]);
    }
    #[test]
    fn test_timestamps_in_ns() {
        let (hz, ghz) = (fence::COMMAND_TIMESTAMP_HZ, 1_000_000_000u64);
        eqs!(
            shim::counter_to_ns(hz, hz) => ghz, shim::counter_to_ns(hz / 24, hz) => 41_666_666,
            shim::counter_to_ns(1_000_000_123, ghz) => 1_000_000_123,
            shim::counter_to_ns(150 * hz, hz) => shim::counter_to_ns(150 * ghz, ghz),
            shim::counter_to_ns(u64::MAX / 2, ghz) => u64::MAX / 2, shim::counter_to_ns(5, 0) => 0,
        );
    }
    #[test]
    fn test_ns_to_counter() {
        let (hz, ghz) = (fence::COMMAND_TIMESTAMP_HZ, 1_000_000_000u64);
        let multi_hour = 10 * 3600 * ghz;
        eqs!(
            shim::ns_to_counter(5, 0) => 0,
            shim::ns_to_counter(ghz, 0) => 0,
            shim::ns_to_counter(1, hz) => 0,
            shim::ns_to_counter(1, ghz) => 1,
            shim::ns_to_counter(1_000, hz) => 24,
            shim::ns_to_counter(1_000, ghz) => 1_000,
            shim::ns_to_counter(ghz, hz) => hz,
            shim::ns_to_counter(ghz, ghz) => ghz,
            shim::ns_to_counter(multi_hour, hz) => 10 * 3600 * hz,
            shim::ns_to_counter(multi_hour + 500_000_000, hz) => 10 * 3600 * hz + hz / 2,
            shim::ns_to_counter(u64::MAX, u64::MAX) => u64::MAX,
            shim::ns_to_counter(ghz, u64::MAX) => u64::MAX,
            shim::ns_to_counter(u64::MAX, 2 * ghz) => u64::MAX,
            shim::ns_to_counter(u64::MAX, hz) => 442_721_857_769_029_238,
        );
    }
    #[test]
    fn test_binding_generation() {
        use crate::uat::{binding_wire_generation as wire, next_binding_incarnation as next};
        for (g, w) in [(0, 0), (1, 1), (2, 2), (255, 255), (256, 1), (510, 255), (511, 1)] {
            eqs!(wire(g) => w);
        }
        for m4 in [false, true] {
            eqs!(next(0, false, m4) => 1, next(1, true, m4) => 2, next(255, true, m4) => 256);
        }
        eqs!(next(1, false, true) => 1, next(1, false, false) => 2);
    }
    #[test]
    fn test_asid_generation() {
        for (g, m5, w) in [
            (0, true, 1), (7, true, 8), (255, true, 1), (0, false, 1), (255, false, 0),
        ] { eqs!(crate::uat::next_asid_generation(g, m5) => w); }
    }
    #[test]
    fn test_render_object_ids() {
        let g = ok!(cmd::render_graph_object());
        let ((ta, fs), (ta2, fs2)) =
            (ok!(cmd::render_object_ids(g)), ok!(cmd::render_object_ids(g)));
        eqs!(
            [ta >> 32, fs >> 32, ta2 >> 32] => [u64::from(g); 3],
            ta & 0xffff_ffff => (fs & 0xffff_ffff) + 1, ta2 => fs2 + 1,
        );
        checks!((fs & 0xffff_ffff) > u64::from(g), fs2 > ta, cmd::render_object_ids(0).is_none());
    }
    #[test]
    fn test_wn_share_rule() {
        use crate::queue::{wn_batch_limit, wn_split_before as split};
        eqs!(wn_batch_limit(true) => 8, wn_batch_limit(false) => 4);
        checks!(
            !split(0, 8, true, true), !split(7, 8, false, false), split(8, 8, false, false),
            split(1, 8, true, false), split(1, 8, false, true),
        );
    }
    #[test]
    fn test_ts_barrier_waits_for_the_writer() {
        use kernel::dma_fence::{Fence, RawDmaFence};
        use queue::{ts_barrier, TsBarrier};
        let slot = stamp_slot!(50);
        let push = |ts: bool| {
            let mut prep = Value::value(slot.prepare(false))?;
            let c = if ts {
                Some(Value::value(fence::TsDropNode::new(KVec::new()))?)
            } else { None };
            Value::value(slot.push_full(&mut prep, c, fence::FwTimes::None))
        };
        let same = |a: &Option<Fence>, b: &Fence| a.as_ref().is_some_and(|a| a.raw() == b.raw());
        let waits = |p: bool, w: &[Option<Fence>], f: &Fence| {
            matches!(ts_barrier(p, w), TsBarrier::Wait(x) if x.raw() == f.raw())
        };
        checks!(slot.host_timestamps_writer().is_none());
        let ((_, a), (fb, b), (fc, _)) = (ok!(push(false)), ok!(push(true)), ok!(push(false)));
        let w = slot.host_timestamps_writer();
        checks!(
            same(&w, &fb), same(&slot.latest_pending(), &fc),
            waits(true, core::slice::from_ref(&w), &fb),
            matches!(ts_barrier(false, &[w]), TsBarrier::Pass),
        );
        eqs!(slot.retire_hardirq(a, 0) => 1);
        checks!(same(&slot.host_timestamps_writer(), &fb));
        eqs!(slot.retire_hardirq(b, 0) => 1);
        checks!(
            slot.host_timestamps_writer().is_none(), same(&slot.latest_pending(), &fc),
            matches!(ts_barrier(true, &[None]), TsBarrier::Clear),
        );
        let ((_, d), (fe, e), (ff, _)) = (ok!(push(true)), ok!(push(true)), ok!(push(false)));
        checks!(same(&slot.host_timestamps_writer(), &fe));
        eqs!(slot.retire_hardirq(d, 0) => 2);
        checks!(same(&slot.host_timestamps_writer(), &fe));
        eqs!(slot.retire_hardirq(e, 0) => 1);
        checks!(
            slot.host_timestamps_writer().is_none(),
            waits(true, &[None, Some(fb.clone()), Some(ff.clone())], &ff),
            matches!(ts_barrier(true, &[None, Some(fb), Some(fc)]), TsBarrier::Clear),
        );
        let _ = ok!(push(true));
        slot.abort_all(EIO);
        checks!(slot.host_timestamps_writer().is_none());
        let _ = ok!(push(true));
        let mut parked: KVec<fence::Parked> = KVec::new();
        ok!(parked.reserve(fence::STAMP_RING_SIZE, GFP_KERNEL));
        slot.take_set(&mut parked);
        eqs!(parked.len() => 1);
        checks!(slot.host_timestamps_writer().is_none());
        let (fi, _) = ok!(push(false));
        checks!(same(&slot.host_timestamps_writer(), &fi));
        slot.abort_all(EIO);
        for p in parked.iter() { p.fence.set_error(EIO); p.fence.signal(); }
    }
    #[test]
    fn test_m5_state_frequency() {
        use crate::fw::{
            pstate_report, state_frequency, FwPstateEpoch, PSTATE_GATED, PSTATE_STALE,
            PSTATE_UNAVAILABLE, PSTATE_VALID,
        };
        for (w, want) in [
            ([0x1b, 13, 13], Some(Some(13))), ([0x1b, 13, 12], Some(None)),
            ([0x1b, 0, 0], Some(None)), ([0x1b, 14, 14], Some(None)), ([0x19, 13, 13], None),
        ] { eqs!(pstate_report(w, 13) => want); }
        let (mhz, max, v, s) = (
            &crate::chip::M5_STATE_MHZ[..], 1_620_000_000, PSTATE_VALID << 8, PSTATE_STALE << 8,
        );
        for (raw, want) in [
            (v | 13, Some((Some(max), max))), (v | 1, Some((Some(338_000_000), max))),
            (s | 13, Some((None, max))), (0, Some((None, max))),
            (s | 13 | PSTATE_GATED, Some((Some(0), max))),
        ] { eqs!(state_frequency(mhz, raw) => want); }
        eqs!(state_frequency(&[0; 14], v | 13) => None);

        /* Cross-role 0x19 interval-end timestamp ordering (both drain orders): newer valid wins,
         * newer malformed overrides older valid, older malformed cannot overwrite newer valid,
         * equal-ts matching valid stays valid, equal-ts conflicts fail closed to UNAVAILABLE. */
        let ts_rec = |ts: u64| [0x19, ts as u32, (ts >> 32) as u32, 0];
        let ps_rec = |st: u32, chk: u32| [0x1b, st, 0, chk];
        let replay = |seq: &[(usize, [u32; 4])]| {
            let mut ep = FwPstateEpoch::new();
            let mut last = PSTATE_UNAVAILABLE << 8;
            for &(role, w) in seq {
                if let Some(nv) = ep.note_record(role, w, 13) { last = nv; }
            }
            (ep, last)
        };
        let u = PSTATE_UNAVAILABLE << 8;
        /* Newer valid (role 0 @ 200, state 10) vs older valid (role 1 @ 100, state 2). */
        eqs!(
            replay(&[(0, ts_rec(200)), (0, ps_rec(10, 10)), (1, ts_rec(100)), (1, ps_rec(2, 2))]).1
                => v | 10,
            replay(&[(1, ts_rec(100)), (1, ps_rec(2, 2)), (0, ts_rec(200)), (0, ps_rec(10, 10))]).1
                => v | 10,
        );
        /* Newer malformed (@ 200) vs older valid (@ 100) -> UNAVAILABLE in both orders. */
        eqs!(
            replay(&[(0, ts_rec(200)), (0, ps_rec(10, 9)), (1, ts_rec(100)), (1, ps_rec(4, 4))]).1
                => u,
            replay(&[(1, ts_rec(100)), (1, ps_rec(4, 4)), (0, ts_rec(200)), (0, ps_rec(10, 9))]).1
                => u,
        );
        /* Older malformed (@ 100) vs newer valid (@ 200) -> newer valid wins in both orders. */
        eqs!(
            replay(&[(0, ts_rec(200)), (0, ps_rec(7, 7)), (1, ts_rec(100)), (1, ps_rec(7, 6))]).1
                => v | 7,
            replay(&[(1, ts_rec(100)), (1, ps_rec(7, 6)), (0, ts_rec(200)), (0, ps_rec(7, 7))]).1
                => v | 7,
        );
        /* Equal-timestamp matching valid -> stays valid; conflicting valid -> UNAVAILABLE. */
        eqs!(
            replay(&[(0, ts_rec(300)), (0, ps_rec(5, 5)), (1, ts_rec(300)), (1, ps_rec(5, 5))]).1
                => v | 5,
            replay(&[(0, ts_rec(300)), (0, ps_rec(5, 5)), (1, ts_rec(300)), (1, ps_rec(8, 8))]).1
                => u,
            replay(&[(1, ts_rec(300)), (1, ps_rec(8, 8)), (0, ts_rec(300)), (0, ps_rec(5, 5))]).1
                => u,
            replay(&[(0, ts_rec(300)), (0, ps_rec(5, 5)), (1, ts_rec(300)), (1, ps_rec(5, 4))]).1
                => u,
            replay(&[(1, ts_rec(300)), (1, ps_rec(5, 4)), (0, ts_rec(300)), (0, ps_rec(5, 5))]).1
                => u,
        );
        /* Strictly newer valid recovers after conflict; end_epoch resets ts and marks STALE. */
        let (mut ep, last) = replay(&[
            (0, ts_rec(300)), (0, ps_rec(5, 5)), (1, ts_rec(300)), (1, ps_rec(8, 8)),
            (0, ts_rec(301)), (0, ps_rec(9, 9)),
        ]);
        eqs!(last => v | 9);
        eqs!(ep.end_epoch(true) => s | 9 | PSTATE_GATED);
        eqs!(ep.note_record(1, ps_rec(3, 3), 13) => Some(v | 3));
    }
    #[test]
    fn test_agx_stats_telemetry() {
        use crate::fw::{
            AgxStats, PSTATE_GATED, PSTATE_VALID, STATS_STALE, STATS_UNAVAILABLE,
            STATS_UNSUPPORTED, STATS_UTIL_MAX_AGE_NS_8MS, STATS_UTIL_PERIOD_TICKS_8MS,
            STATS_VALID,
        };
        struct FixedBuf {
            buf: [u8; 512],
            len: usize,
        }
        impl core::fmt::Write for FixedBuf {
            fn write_str(&mut self, s: &str) -> core::fmt::Result {
                let b = s.as_bytes();
                let n = b.len().min(self.buf.len().saturating_sub(self.len));
                self.buf[self.len..self.len + n].copy_from_slice(&b[..n]);
                self.len += n;
                Ok(())
            }
        }
        let mhz = &crate::chip::M5_STATE_MHZ[..];
        let mut st = AgxStats::new(true, STATS_UTIL_PERIOD_TICKS_8MS, STATS_UTIL_MAX_AGE_NS_8MS);
        let init = st.snapshot(10_000_000, 0, mhz);
        eqs!(init.util_status => STATS_UNAVAILABLE);
        eqs!(init.pstate_status => STATS_UNAVAILABLE);
        eqs!(init.busy_status => STATS_VALID);
        eqs!(init.busy_ns => 0);

        /* First sample sets busy mark; second integrates 8 ms @ 65% = 5.2 ms. */
        st.record_util(1_000_000, 25, 75, 50, 100_000_000, true);
        st.record_util(1_192_000, 35, 85, 65, 108_000_000, true);
        /* Duplicate timestamp is not double-counted; pre-cutoff record credits busy only. */
        st.record_util(1_192_000, 100, 100, 100, 108_000_000, false);
        /* Long gap (> 2 periods) clamps to one 8 ms period @ 50% = 4.0 ms. */
        st.record_util(2_000_000, 50, 50, 50, 109_000_000, false);
        let pv = (PSTATE_VALID << 8) | 1;
        let snap = st.snapshot(110_000_000, pv, mhz);
        eqs!(snap.util_status => STATS_VALID);
        eqs!(snap.tiler => 30);
        eqs!(snap.renderer => 80);
        eqs!(snap.device => 57);
        eqs!(snap.util_samples => 2);
        eqs!(snap.pstate_status => STATS_VALID);
        eqs!(snap.pstate => 1);
        eqs!(snap.achieved_frequency_hz => 338_000_000);
        eqs!(snap.busy_ns => 9_200_000);

        /* Verify qualified agx_stats sysfs text schema. */
        let mut out = FixedBuf { buf: [0; 512], len: 0 };
        checks!(snap.write(&mut out).is_ok());
        let text = core::str::from_utf8(&out.buf[..out.len]).unwrap_or("");
        checks!(text.contains("utilisation_status valid\n"));
        checks!(text.contains("util_tiler_percent 30\n"));
        checks!(text.contains("util_renderer_percent 80\n"));
        checks!(text.contains("util_device_percent 57\n"));
        checks!(text.contains("pstate_status valid\n"));
        checks!(text.contains("pstate 1\n"));
        checks!(text.contains("requested_frequency_hz unsupported\n"));
        checks!(text.contains("achieved_frequency_hz 338000000\n"));
        checks!(text.contains("busy_ns 9200000\n"));
        checks!(text.contains("utilisation_source firmware-statistics-tag-0x13\n"));

        let table = &[0, 310, 680, 0];
        let mut classic = AgxStats::new(true, STATS_UTIL_PERIOD_TICKS_8MS, STATS_UTIL_MAX_AGE_NS_8MS);
        let live = classic.classic_snapshot(0, table, 2, Some(1));
        eqs!(live.pstate_status => STATS_VALID, live.pstate => 2);
        eqs!(live.achieved_frequency_hz => 680_000_000);
        let mut out = FixedBuf { buf: [0; 512], len: 0 };
        checks!(live.write(&mut out).is_ok());
        let text = core::str::from_utf8(&out.buf[..out.len]).unwrap_or("");
        checks!(text.contains("requested_frequency_hz 310000000\n"));
        for bad in [0, 3, 15] {
            let snap = classic.classic_snapshot(0, table, bad, Some(bad));
            eqs!(snap.pstate_status => STATS_UNAVAILABLE, snap.requested_frequency_hz => None);
        }
        classic.gate();
        eqs!(classic.classic_snapshot(0, table, 0, Some(1)).achieved_frequency_hz => 0);
        classic.invalidate();
        let _ = classic.pstate_epoch.note_record(0, [0x1b, 1, 0, 1], 2);
        eqs!(classic.classic_snapshot(0, table, 2, None).pstate => 1);
        let _ = classic.pstate_epoch.note_record(0, [0x1b, 2, 0, 2], 2);
        eqs!(classic.classic_snapshot(0, table, 2, None).pstate_status => STATS_UNAVAILABLE);

        /* Window expiry marks utilisation stale while powered. */
        let stale = st.snapshot(200_000_000, pv, mhz);
        eqs!(stale.util_status => STATS_STALE);

        /* Power-gated cores read idle 0% and pstate 0 (0 Hz) once window expires. */
        st.gate();
        let gated = st.snapshot(200_000_000, pv | PSTATE_GATED, mhz);
        eqs!(gated.util_status => STATS_VALID);
        eqs!(gated.tiler => 0);
        eqs!(gated.renderer => 0);
        eqs!(gated.device => 0);
        eqs!(gated.pstate_status => STATS_VALID);
        eqs!(gated.pstate => 0);
        eqs!(gated.achieved_frequency_hz => 0);
        eqs!(gated.busy_ns => 9_200_000);

        /* Out-of-range percentages invalidate utilisation. */
        st.invalidate();
        st.record_util(2_192_000, 101, 50, 50, 210_000_000, true);
        eqs!(st.snapshot(211_000_000, pv, mhz).util_status => STATS_UNAVAILABLE);

        /* Tier 3 (unsupported) exports unsupported across all qualified fields. */
        let unsup = AgxStats::new(false, 0, 0).snapshot(100_000_000, 0, &[]);
        eqs!(unsup.util_status => STATS_UNSUPPORTED);
        eqs!(unsup.pstate_status => STATS_UNSUPPORTED);
        eqs!(unsup.busy_status => STATS_UNSUPPORTED);
        checks!(!unsup.util_supported);

        /* Verify populated power_mw and temperature_raw formatting. */
        let mut with_pt = snap;
        with_pt.requested_frequency_hz = Some(1_578_000_000);
        with_pt.power_mw = Some(14_250);
        with_pt.temperature_raw = Some(48);
        let mut out = FixedBuf { buf: [0; 512], len: 0 };
        checks!(with_pt.write(&mut out).is_ok());
        let text = core::str::from_utf8(&out.buf[..out.len]).unwrap_or("");
        checks!(text.contains("requested_frequency_hz 1578000000\n"));
        checks!(text.contains("power_mw 14250\n"));
        checks!(text.contains("temperature_raw 48\n"));
    }
    #[test]
    fn test_v26b123_telemetry_decoders() {
        use t6040_v26b123::{
            v26b123_next_temp_gen, v26b123_power_mw, v26b123_target_freq_hz, v26b123_temp_step,
            V26B123_MAX_SANE_POWER_MW, V26B123_TEMP_INVALID_SENTINEL,
        };

        /* Filtered GPU power in mW from power_state + 0x05e0. */
        eqs!(
            v26b123_power_mw(0) => Some(0),
            v26b123_power_mw(14_250) => Some(14_250),
            v26b123_power_mw(70_000) => Some(70_000),
            v26b123_power_mw(V26B123_MAX_SANE_POWER_MW) => Some(V26B123_MAX_SANE_POWER_MW),
            v26b123_power_mw(V26B123_MAX_SANE_POWER_MW + 1) => None,
            v26b123_power_mw(u32::MAX) => None,
        );

        /* Arbitrated target operating point (hundredths of a pstate) -> Hz. */
        let mhz = [0, 338, 618, 796, 924, 1056, 1188, 1296, 1398, 1488, 1578];
        eqs!(
            v26b123_target_freq_hz(0, &mhz) => Some(0),
            v26b123_target_freq_hz(50, &mhz) => Some(169_000_000),
            v26b123_target_freq_hz(100, &mhz) => Some(338_000_000),
            v26b123_target_freq_hz(150, &mhz) => Some(478_000_000),
            v26b123_target_freq_hz(525, &mhz) => Some(1_089_000_000),
            v26b123_target_freq_hz(1000, &mhz) => Some(1_578_000_000),
            v26b123_target_freq_hz(1001, &mhz) => None,
            v26b123_target_freq_hz(u32::MAX, &mhz) => None,
            v26b123_target_freq_hz(100, &[0]) => None,
            v26b123_target_freq_hz(100, &[0, 0]) => None,
        );

        /* Temperature generation handshake and epoch freshness. */
        eqs!(
            v26b123_next_temp_gen(0) => 1,
            v26b123_next_temp_gen(1) => 2,
            v26b123_next_temp_gen(u32::MAX) => 1,
            v26b123_temp_step(45, 0, 0, 0) => (None, Some(1), 0),
            v26b123_temp_step(45, 1, 0, 0) => (None, None, 0),
            v26b123_temp_step(45, 1, 1, 0) => (Some(45), Some(2), 1),
            /* Back-to-back read before firmware echoes gen 2 keeps same-epoch value. */
            v26b123_temp_step(45, 2, 1, 1) => (Some(45), None, 1),
            /* New power epoch with cleared epoch_gen rejects stale prior-epoch gen 1. */
            v26b123_temp_step(45, 2, 1, 0) => (None, None, 0),
            /* Invalid sentinel and out-of-range values fail closed but still advance gen. */
            v26b123_temp_step(V26B123_TEMP_INVALID_SENTINEL, 2, 2, 1) => (None, Some(3), 0),
            v26b123_temp_step(0, 3, 3, 0) => (None, Some(4), 0),
            v26b123_temp_step(-5, 4, 4, 0) => (None, Some(5), 0),
            v26b123_temp_step(201, 5, 5, 0) => (None, Some(6), 0),
            /* Wraparound across u32::MAX skips 0. */
            v26b123_temp_step(52, u32::MAX, u32::MAX, 0) => (Some(52), Some(1), u32::MAX),
            v26b123_temp_step(52, 1, u32::MAX, u32::MAX) => (Some(52), None, u32::MAX),
        );
    }
    #[test]
    fn test_m5_compute_record_ticks() {
        use fence::{EngineTime, FwTimes, ENGINE_COMPUTE};
        let freq = fence::COMMAND_TIMESTAMP_HZ;
        let mk = |id| Value::value(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(id, core::ptr::null_mut()), GFP_KERNEL,
        ));
        let push = |slot: &fence::StampSlot, ft: FwTimes, kick: u64| {
            let (_, s) = Value::value(
                slot.push_full(&mut Value::value(slot.prepare(true))?, None, ft),
            )?;
            slot.set_kick(s, kick);
            Some(s)
        };
        let hw = |s: u64| s & 0x00ff_ffff;
        let usage = ok!(kernel::sync::Arc::new(EngineTime::new(), GFP_KERNEL));
        let slot = ok!(mk(33));
        slot.set_usage(usage.clone());
        let (s1, s2) = (
            ok!(push(&slot, FwTimes::M5Compute([0; 2]), 0x100_0000_0005)),
            ok!(push(&slot, FwTimes::M5Compute([0; 2]), 0x100_0000_0006)),
        );
        checks!(slot.awaits_compute_record(hw(s2)));
        slot.note_compute_record(0x7, 10, 20);
        slot.note_compute_record(0x6, 1000 + freq, 1000 + 2 * freq);
        checks!(slot.awaits_compute_record(hw(s2)), !slot.awaits_compute_record(hw(s1) - 1));
        slot.note_compute_record(0x5, 1000, 1000 + freq / 2);
        checks!(!slot.awaits_compute_record(hw(s2)));
        eqs!(slot.retire_hardirq(s2, 1) => 2, usage.ns(ENGINE_COMPUTE) => 1_500_000_000);

        let g17p = ok!(mk(34));
        let s3 = ok!(push(&g17p, FwTimes::G17pCompute([0; 2]), 0x200_0000_0009));
        checks!(g17p.awaits_compute_record(hw(s3)));
        g17p.note_compute_record(0x9, 2000, 2000 + freq);
        checks!(!g17p.awaits_compute_record(hw(s3)));

        let late = ok!(kernel::sync::Arc::new(EngineTime::new(), GFP_KERNEL));
        g17p.set_usage(late.clone());
        let s4 = ok!(push(&g17p, FwTimes::G17pCompute([0; 2]), 0x200_0000_000a));
        eqs!(g17p.retire_hardirq(hw(s4), 1) => 2, late.ns(ENGINE_COMPUTE) => 1_000_000_000);
        for _ in 0..2 {
            g17p.note_compute_record(0xa, 2000 + 2 * freq, 2000 + 2 * freq + freq / 4);
            eqs!(late.ns(ENGINE_COMPUTE) => 1_250_000_000);
        }
    }
    #[test]
    fn test_classic_fw_times_charge_engine_time() {
        use fence::{EngineTime, FwTimes, ENGINE_COMPUTE, ENGINE_RENDER, ENGINE_TILING};
        let freq = fence::COMMAND_TIMESTAMP_HZ;
        let usage = ok!(kernel::sync::Arc::new(EngineTime::new(), GFP_KERNEL));
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(3, core::ptr::null_mut()), GFP_KERNEL,
        ));
        slot.set_usage(usage.clone());
        let (s, e) = (0x1_0000_1000u64, 0x1_0000_1000u64 + 2 * freq);
        let work = [0, s as u32, (s >> 32) as u32, e as u32, (e >> 32) as u32, 0, 0, 0];
        let p = work.as_ptr().cast::<u8>().wrapping_add(4);
        let _ = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, FwTimes::ClassicCompute(p)));
        let pass: [u64; 6] = [100, 100 + freq, 7, 7, 200 + freq, 200 + 4 * freq];
        let (_, last) = ok!(slot.push_full(
            &mut ok!(slot.prepare(false)), None, FwTimes::ClassicRender(pass.as_ptr().cast()),
        ));
        eqs!(
            slot.retire_hardirq(last, 1) => 2, usage.ns(ENGINE_COMPUTE) => 2_000_000_000,
            usage.ns(ENGINE_TILING) => 1_000_000_000, usage.ns(ENGINE_RENDER) => 3_000_000_000,
        );
    }
    #[test]
    fn test_classic_restart_suspect_compute() {
        use fence::FwTimes;
        use kernel::dma_fence::RawDmaFence;
        let (s, e) = (0x1_0000_1000u64, 0x1_0000_1000u64 + fence::COMMAND_TIMESTAMP_HZ);
        let (ticks, zero) = ([s as u32, (s >> 32) as u32, e as u32, (e >> 32) as u32], [0u32; 4]);
        let (ran, unrun) = (FwTimes::ClassicCompute(ticks.as_ptr().cast()),
            FwTimes::ClassicCompute(zero.as_ptr().cast()));
        let slot = stamp_slot!(3);
        let (done, sd) = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, unrun));
        let (cancelled, _) = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, unrun));
        let (finished, _) = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, ran));
        let (sampler, _) = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, FwTimes::None));
        let (render, sr) = ok!(slot.push_full(&mut ok!(slot.prepare(false)), None, FwTimes::None));
        let (queued, _) = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, unrun));
        eqs!(slot.retire_hardirq(sd, 1) => 1, slot.mark_classic_restart() => 4,
            slot.retire_hardirq(sr, 1) => 4);
        slot.abort_all(ECANCELED);
        for (f, err) in [(&done, 0), (&cancelled, ECANCELED.to_errno()), (&finished, 0),
            (&sampler, ECANCELED.to_errno()), (&render, 0), (&queued, ECANCELED.to_errno())] {
            checks!(shim::fence_is_signaled(f.raw()));
            eqs!(shim::fence_error(f.raw()) => err);
        }
        let (next, sn) = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, unrun));
        eqs!(slot.retire_hardirq(sn, 1) => 1, shim::fence_error(next.raw()) => 0);
    }
    #[test]
    fn test_sksm_event7_decode() {
        use abi::SksmEvent7 as Ev;
        let fault = [1, 2, 0x39, 0x300, 0xffff_fc00, 1];
        eqs!(
            abi::decode_sksm_event7(&fault, false) => Ev::ComputeFault { qid: 0x39, stamp: 0x300 },
            abi::decode_sksm_event7(&fault, true) =>
                Ev::ChannelError { class: 1, engine: abi::ENGINE_COMPUTE, qid: 0x39, stamp: 0x300 },
            abi::decode_sksm_event7(&[0, 1, 46, 0x301], true) =>
                Ev::ChannelError { class: 0, engine: 1, qid: 46, stamp: 0x301 },
        );
        for (w, m5) in [
            (&[1u32, 2, 128, 0x300][..], false), (&[1, 2, 128, 0x300][..], true),
            (&[1, 2][..], false), (&[1, 2][..], true), (&[1, 2, 9, 0x301][..], false),
            (&[5, 0, 1, 0x301][..], true), (&[0, 3, 1, 0x301][..], true),
        ] { eqs!(abi::decode_sksm_event7(w, m5) => Ev::Unknown); }
    }

    fn render_target(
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
    #[test]
    fn test_sksm_target_layout() {
        use target::{SksmTargetLayout as Lay, TpcGeometry, DEFAULT_RECORD_STRIDE, M5_SEGMENTS};
        for (w, h, layers, utile, u) in [
            (2976u32, 1872u32, 1u16, 16u8, 1536u64), (3840, 2160, 1, 16, 2560),
            (4096, 4096, 1, 16, 4096), (4096, 4096, 4, 32, 4096), (8192, 8192, 1, 32, 4096),
            (16384, 16384, 1, 32, 16384), (16384, 16384, 32, 32, 524288),
        ] {
            let l = Lay::new(&render_target(w, h, layers, utile, false), 2);
            eqs!(
                l.tilemap => 80 * u, l.tpc => 128 * 2 * u, l.segment => l.tilemap,
                l.layer_off => target::align_up(80 * u, 0x1000),
                l.heap_off => l.layer_off + if layers > 1 { 0x100 } else { 0 },
                l.record => l.heap_off + 0x200,
            );
        }
        let desk = Lay::new(&render_target(2560, 1600, 1, 32, false), 2);
        let swap = Lay::new(&render_target(2976, 1872, 1, 16, false), 2);
        let uhd = Lay::new(&render_target(3840, 2160, 1, 16, false), 2);
        let few = Lay::new(&render_target(3840, 2160, 1, 16, true), 2);
        let max = Lay::new(&render_target(u32::MAX, u32::MAX, u16::MAX, 16, false), 8);
        let (m5, g17p) = (TpcGeometry::default_for(true), TpcGeometry::default_for(false));
        eqs!(
            (swap.tilemap, swap.record, swap.tpc) => (0x1_e000, 0x1_e200, 0x6_0000),
            (few.segment, few.tpc) => (0, uhd.tpc),
            Lay::new(&render_target(3840, 2160, 1, 16, false), 1).segment => 0,
            (max.tilemap, max.tpc, max.record) => (u64::MAX, u64::MAX, u64::MAX),
            m5.bytes(true) => 0x4c_0000, g17p.bytes(false) => 0x8_0000,
            m5.gtp_va(0x10_0250_0000, true) => [
                0x10_0250_0000, 0x10_0258_0000, 0x10_0298_0000, 0,
                0x10_0298_4000, 0x10_0298_8000, 0x10_0298_c000, 0x10_0299_0000,
            ],
            g17p.gtp_va(0x10_0250_0000, false) => [0x10_0250_0000, 0, 0, 0, 0, 0, 0, 0],
            // T6041: a render's own metadata copy takes gtp[4..8], at their offsets from gtp[4].
            m5.gtp_va_with_meta(0x10_0250_0000, true, Some(0x10_4200_0000)) => [
                0x10_0250_0000, 0x10_0258_0000, 0x10_0298_0000, 0,
                0x10_4200_0000, 0x10_4200_4000, 0x10_4200_8000, 0x10_4200_c000,
            ],
            m5.gtp_va_with_meta(0x10_0250_0000, true, None) => m5.gtp_va(0x10_0250_0000, true),
            g17p.gtp_va_with_meta(0x10_0250_0000, false, Some(0x10_4200_0000))
                => g17p.gtp_va(0x10_0250_0000, false),
            // The copy runs from gtp[4] to the end of the shared object's tail.
            crate::target::META_SLOT_BYTES => m5.bytes(true) - m5.gtp_va(0, true)[4],
        );
        {
            use crate::target::SksmTargets;
            let (copies, shared, m5_targets) = (
                SksmTargets::new(false, true, true), SksmTargets::new(false, true, false),
                SksmTargets::new(true, true, true),
            );
            // A T6041 graph allocates its copies before its first render; others never do.
            checks!(
                !copies.holds(&desk), shared.holds(&desk), m5_targets.holds(&desk),
                copies.render_meta(0).is_err(), matches!(shared.render_meta(0), Ok(None)),
                matches!(m5_targets.render_meta(0), Ok(None)),
            );
        }
        checks!(
            m5.holds(&desk, true), g17p.holds(&desk, false), g17p.holds(&swap, false),
            swap.record > DEFAULT_RECORD_STRIDE, uhd.record > DEFAULT_RECORD_STRIDE,
            !m5.holds(&max, true),
        );
        let (pages, gtp, end) =
            ((16u64 * 0x8_0000).div_ceil(0x8000), m5.gtp_va(0, true), m5.bytes(true));
        for k in [2u64, 4, 8] {
            for (i, sz, al) in [
                (2usize, 0x100 * M5_SEGMENTS, 0x100u64), (4, k * 0x300 + 0x680, 0x40),
                (5, k * 0x5c0, 0x40), (6, (pages.div_ceil(0x1800) + 1) * 8 * M5_SEGMENTS, 0x80),
                (7, 0x80, 0x40),
            ] {
                let next = ok!(gtp.get(i + 1..)).iter().copied().find(|&v| v != 0).unwrap_or(end);
                let base = *ok!(gtp.get(i));
                eqs!(base % al => 0);
                checks!(base + sz <= next);
            }
        }
    }
    #[test]
    fn test_m5_record_clear_range() {
        let layout = target::SksmTargetLayout::new(&render_target(32, 32, 1, 32, false), 2);
        for (m5, slot, stride, bytes, want) in [
            (true, 1, 0x8000, 0xc000, Some(0x8000..0xc000)),
            (false, 1, 0x8000, 0xc000, Some(0x8000..0x9200)), (true, 1, 0x8000, 0xbfff, None),
            (true, 0, 0x2000, 0x8000, None), (true, usize::MAX, 0x4000, usize::MAX, None),
        ] { eqs!(layout.clear_range(m5, slot, stride, bytes) => want); }
    }
    #[test]
    fn test_sksm_target_growth() {
        use target::{
            plan_growth, stamp_passed, target_arena_end, target_arena_start, Growth,
            SksmTargetLayout, TpcGeometry, VaArena, DEFAULT_RECORD_STRIDE as DEF,
        };
        let (m5_a, neo_a) = (
            target_arena_end(true, false) - target_arena_start(true, false),
            target_arena_end(false, false) - target_arena_start(false, false),
        );
        eqs!((m5_a, neo_a) => (0x7e00_0000, 0x3e00_0000));
        eqs!(target_arena_end(true, true) - target_arena_start(true, true) => 0x1200_0000);
        let (dm, dn) = (TpcGeometry::default_for(true), TpcGeometry::default_for(false));
        let lay = |w, h, l, u, c| SksmTargetLayout::new(&render_target(w, h, l, u, false), c);
        let geo = |tpc, segment| TpcGeometry { tpc, segment };
        let gr = |s, g| Growth { stride: Some(s), geometry: g };
        let pm = |s, g: &TpcGeometry, l: &SksmTargetLayout| plan_growth(s, g, l, true, m5_a);
        let pn = |l: &SksmTargetLayout| plan_growth(DEF, &dn, l, false, neo_a);

        let (desk, swap, uhd) = (
            lay(2560, 1600, 1, 32, 2), lay(2976, 1872, 1, 16, 2), lay(3840, 2160, 1, 16, 2),
        );
        let (casc, big) = (lay(4096, 4096, 4, 32, 2), lay(16384, 16384, 1, 32, 2));
        let (grown, layered) = (geo(0xa_0000, 0x3_2000), lay(16384, 16384, 2, 16, 2));
        let (g_uhd, g_big) = (ok!(pm(DEF, &dm, &uhd)), ok!(pm(DEF, &dm, &big)));
        eqs!(
            desk.record_stride() => 0x8000, pm(DEF, &dm, &desk) => Ok(Growth::default()),
            pn(&desk) => Ok(Growth::default()),
            swap.record_stride() => 0x2_0000,
            pm(DEF, &dm, &swap) => Ok(gr(0x2_0000, Some(geo(0x8_0000, 0x1_e000)))),
            pn(&swap) => Ok(gr(0x2_0000, None)),
            g_uhd => gr(0x3_4000, Some(grown)),
            g_uhd.bytes(true) => 64 * 0x3_4000 + 0xd6_0000,
            pn(&uhd) => Ok(gr(0x3_4000, Some(geo(0xa_0000, 0)))),
            pm(0x3_4000, &grown, &swap) => Ok(Growth::default()),
            (casc.record, casc.tpc) => (0x5_0300, 0x10_0000),
            pm(0x3_4000, &grown, &casc) => Ok(gr(0x5_4000, Some(geo(0x10_0000, 0x5_0000)))),
            g_big.geometry => Some(geo(0x40_0000, 0x14_0000)),
            pn(&lay(16384, 16384, 1, 16, 1)) => Ok(gr(0x50_4000, Some(geo(0x80_0000, 0)))),
            pn(&layered) => Err(E2BIG),
            pm(DEF, &dm, &lay(16384, 16384, 2048, 16, 2)) => Err(E2BIG),
            pm(DEF, &dm, &lay(16384, 16384, 32, 32, 2)) => Err(E2BIG),
        );
        checks!(g_big.bytes(true) < m5_a, pm(DEF, &dm, &layered).is_ok());

        let (pg, base) = (chip::PAGE_SIZE as u64, target_arena_start(true, false));
        let mut wins = [
            VaArena::new(base, target_arena_end(true, false)),
            VaArena::new(base, target_arena_end(true, false)),
        ];
        for w in wins.iter_mut() {
            eqs!(w.alloc(g_big.bytes(true), pg) => Ok(base), w.alloc(m5_a, pg) => Err(ENOMEM));
        }
        let sp = |r, t| stamp_passed(r, t, false);
        checks!(
            sp(0x100, 0x100), sp(0x200, 0x100), !sp(0x100, 0x200),
            sp(0x100, 0xffff_ff00), !sp(0xffff_ff00, 0x100),
        );
        let mut a = VaArena::new(base, base + 0x10_0000);
        eqs!(a.bytes() => 0x10_0000);
        let (x, y, z) = (
            ok!(a.alloc(0x1_0000, pg)), ok!(a.alloc(0x2_0000, pg)), ok!(a.alloc(0x1_0000, pg)),
        );
        eqs!(
            (x, y, z) => (base, base + 0x1_0000, base + 0x3_0000),
            a.alloc(0x10_0000, pg) => Err(ENOMEM), a.alloc(0x3000, pg) => Err(EINVAL),
        );
        a.free(y);
        eqs!(
            a.largest_free() => 0xc_0000, a.alloc(0x8000, pg) => Ok(base + 0x1_0000),
            a.alloc(0x2_0000, pg) => Ok(base + 0x4_0000),
            a.alloc(0x1_8000, pg) => Ok(base + 0x1_8000),
        );
        for r in [x, z, base + 0x1_0000, base + 0x4_0000, base + 0x1_8000] { a.free(r); }
        eqs!(a.largest_free() => 0x10_0000);
        let (p, q) = (ok!(a.alloc(pg, pg)), ok!(a.alloc(0x2_8000, 0x8000)));
        eqs!(
            (p, q) => (base, base + 0x8000), a.alloc(pg, pg) => Ok(base + pg),
            a.alloc(pg, 3 * pg) => Err(EINVAL), a.alloc(pg, pg / 2) => Err(EINVAL),
            a.alloc(pg, 0x20_0000) => Err(ENOMEM),
        );
        for r in [p, q, base + pg] { a.free(r); }
        eqs!(a.largest_free() => 0x10_0000);
        let (neo, m5) = (ok!(chip::lookup_by_id(0x8140)), ok!(chip::lookup_by_id(0x6050)));
        for (c, s, e, want) in [
            (neo, 0x10_7fff_c000, 0x10_8000_0000, true),
            (neo, 0x10_8000_0000, 0x10_8000_4000, false),
            (m5, 0x10_ffff_c000, 0x11_0000_0000, true),
            (m5, 0x11_0000_0000, 0x11_0000_4000, false),
        ] { eqs!(vm::Vm::va_overlaps_reserved(c, 0x70_0000_0000, 0x71_0000_0000, s, e) => want); }
    }

    fn put_pod<T: Copy>(buf: &mut [u8], off: usize, value: &T) -> usize {
        let n = core::mem::size_of::<T>();
        assert!(off + n <= buf.len());
        // SAFETY: `T` is a plain-old-data UAPI struct and `off + n <= buf.len()`.
        unsafe {
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<T>(value).cast::<u8>(), buf.as_mut_ptr().add(off), n,
            );
        }
        off + n
    }
    fn program(
        primary: u32, secondary: u32, linked: u32, minimum: u32, tg: u32, threads: u32,
    ) -> uapi::drm_aurora_compute_program {
        uapi::drm_aurora_compute_program {
            primary_bytes: primary, secondary_bytes: secondary, linked_bytes: linked,
            minimum_primary_bytes: minimum, threadgroup_bytes: tg, threads, flags: 0, pad: 0,
        }
    }
    fn compute_resources_packet(
        buf: &mut [u8], progs: &[uapi::drm_aurora_compute_program],
        edit: impl FnOnce(&mut uapi::drm_aurora_sub_hdr),
    ) -> usize {
        use core::mem::{size_of, size_of_val};
        let sub_b = size_of::<uapi::drm_aurora_sub_hdr>() + size_of_val(progs);
        let tot = size_of::<uapi::drm_aurora_pkt_hdr>()
            + size_of::<uapi::drm_aurora_pkt_compute>() + sub_b;
        ok!(buf.get_mut(..tot)).fill(0);
        let hdr = uapi::drm_aurora_pkt_hdr {
            type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
            flags: 0, size_bytes: tot as u32,
        };
        let body = uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x40_0000_4000, cdm_ctrl_stream_end: 0x40_0000_8000,
            ..Default::default()
        };
        let mut sub = uapi::drm_aurora_sub_hdr {
            type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RESOURCES as u16,
            count: progs.len() as u16, size_bytes: sub_b as u32,
        };
        edit(&mut sub);
        let mut off = put_pod(buf, 0, &hdr);
        off = put_pod(buf, off, &body);
        off = put_pod(buf, off, &sub);
        for p in progs { off = put_pod(buf, off, p); }
        off
    }
    fn rprog(
        stage: u32, primary: u32, aux: u32, tg: u32, ib: u32, flags: u32,
    ) -> uapi::drm_aurora_render_program {
        uapi::drm_aurora_render_program {
            stage, primary_bytes: primary, secondary_bytes: 0, linked_bytes: 0,
            minimum_primary_bytes: 0, auxiliary_count: aux, threadgroup_bytes: tg,
            imageblock_bytes: ib, multisample_bytes: 0, flags,
        }
    }
    #[test]
    fn test_m5_render_plan() {
        use resources::{FragmentStorage, PoolGeometry, RenderProgram, StagePlan, TileStorage};
        let (mib, stg) = (|n: u64| n << 20, |f, p| StagePlan { resource_flags: f, ptc_max: p });
        let fits = |b, n| {
            let g = PoolGeometry::g17s(b, n)?;
            queue::m5_render_pool_fits(&g)
        };
        let policy = ok!(j714s_policy());
        let empty = ok!(policy.plan_render(core::iter::empty(), 2, 0));
        let max = ok!(resources::M5Policy::new(&chip::M5_J716C, &[0x3ff; 4], 10));
        let max_e = ok!(max.plan_render(core::iter::empty(), 2, 0));
        eqs!(
            empty.stages => [stg(0x54b, 122), stg(0x54b, 122)],
            (empty.minimum_bytes, empty.ideal_bytes) => (mib(44), mib(72)),
            (max_e.minimum_bytes, max_e.ideal_bytes) => (mib(88), mib(144)),
            fits(&chip::M5_J716C, 1024) => Err(ENOMEM),
        );
        checks!(
            fits(&chip::M5_J714, 18).is_ok(), fits(&chip::M5_J714, 1024).is_ok(),
            fits(&chip::M5_J716C, 18).is_ok(),
        );
        let vtx = |p, s| Ok(RenderProgram::Vertex(FragmentStorage {
            primary_bytes: p, secondary_bytes: s, ..Default::default()
        }));
        let frag = |p, tg, ib, ms, aux| Ok(RenderProgram::Fragment(
            FragmentStorage { primary_bytes: p, auxiliary_count: aux, ..Default::default() },
            TileStorage { threadgroup_bytes: tg, imageblock_bytes: ib, multisample_bytes: ms },
        ));
        let programs = [vtx(4096, 64), frag(256, 0, 8, 0, 0)];
        let plan = ok!(policy.plan_render(programs.into_iter(), 2, 0));
        let hvy = ok!(policy.plan_render(
            [vtx(16384, 0), frag(2048, 4096, 128, 512, 3)].into_iter(), 2, 0,
        ));
        eqs!(
            plan.stages => [stg(0x4_0d4b, 512), stg(0x100_054b, 173)],
            (plan.minimum_bytes, plan.ideal_bytes) => (mib(44), mib(324)),
            hvy.stages => [stg(0x254b, 512), stg(0x1_0140_094b, 512)],
            (hvy.minimum_bytes, hvy.ideal_bytes) => (mib(48), mib(1040)),
        );
        for (st, aux, fl, ok_v) in [
            (0, 0, 0, true), (1, 2, 0, true), (0, 2, 0, false), (2, 0, 0, false), (1, 0, 1, false),
        ] { eqs!(RenderProgram::from_uapi(&rprog(st, 64, aux, 0, 0, fl)).is_ok() => ok_v); }
    }
    #[test]
    fn test_m5_render_programs_v2() {
        use resources::{RenderProgram, MESH_CLASS_MESH, MESH_CLASS_NONE, MESH_CLASS_TASK};
        let mesh = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_MESH;
        let obj = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_OBJECT;
        let task = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_TASK;
        let entry = |st, threads, usage_flags, tg, ib| uapi::drm_aurora_render_program_v2 {
            legacy: rprog(st, 256, 0, tg, ib, 0), threads, usage_flags,
        };
        let class = |e| RenderProgram::from_uapi_v2(&e).map(|(_, c)| c);
        for (e, want) in [
            (entry(0, 0, 0, 0, 0), Ok(MESH_CLASS_NONE)),
            (entry(1, 0, 0, 0, 64), Ok(MESH_CLASS_NONE)),
            (entry(0, 32, mesh, 0x4000, 0), Ok(MESH_CLASS_MESH)),
            (entry(0, 3, obj, 0, 0), Ok(MESH_CLASS_MESH)),
            (entry(0, 64, obj | task, 0, 0), Ok(MESH_CLASS_TASK)),
        ] { eqs!(class(e) => want); }
        for bad in [
            entry(0, 32, mesh | obj, 0, 0), entry(0, 32, task, 0, 0),
            entry(0, 32, mesh | task, 0, 0), entry(0, 32, mesh | 1, 0, 0),
            entry(0, 32, 1 << 4, 0, 0), entry(1, 32, mesh, 0, 0), entry(0, 0, mesh, 0, 0),
            entry(0, 32, 0, 0, 0), entry(0, 32, mesh, 0, 64), entry(0, 0, 0, 0x100, 0),
        ] { eqs!(class(bad) => Err(EINVAL)); }
        let policy = ok!(j714s_policy());
        let empty = ok!(policy.plan_render(core::iter::empty(), 2, 0));
        let (staged, _) = ok!(RenderProgram::from_uapi_v2(&entry(0, 128, mesh, 0x1_0000, 0)));
        let plan = ok!(policy.plan_render([Ok(staged)].into_iter(), 2, 0));
        eqs!(
            (plan.stages[0].resource_flags >> 22) & 3 => 1,
            (empty.stages[0].resource_flags >> 22) & 3 => 0,
            plan.stages[1] => empty.stages[1], plan.mesh_class => MESH_CLASS_NONE,
        );
        checks!(plan.ideal_bytes >= empty.ideal_bytes);
    }

    fn j714s_policy() -> Option<resources::M5Policy> {
        Value::value(resources::M5Policy::new(&chip::M5_J714, &[0x3ff, 0x3ff], 10))
    }
    fn plan_of(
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
    #[test]
    fn test_m5_compute_plan_matches_stock_policy() {
        use resources::{M5Policy, PoolGeometry, DEFAULT_POOL_BLOCKS as DEF_B};
        let policy = ok!(j714s_policy());
        let (p0, p1) = ([[0, 0, 0, 0, 0, 64]], [[0, 0, 0, 0, 32768, 1024]]);
        let (p2, p3) = ([[256, 0, 0, 0, 0, 64]], [[2048, 0, 0, 0, 0, 1024]]);
        let p4 = [[0, 0, 0, 0, 0, 64], [512, 128, 64, 256, 16384, 256]];
        for (progs, prio, min, ideal, blks, fl, press, rpol) in [
            (&p0[..], 2u8, 0x180_0000u64, 0x380_0000u64, 14usize, 0x54bu64, 245, 0xf5_0040_0020u64),
            (&p1[..], 2, 0x200_0000, 0x380_0000, 14, 0x40054b, 258, 0x102_0040_0020),
            (&p2[..], 2, 0x180_0000, 0x480_0000, 18, 0x54b, 341, 0x155_0040_0020),
            (&p3[..], 2, 0x4c0_0000, 0xb00_0000, 44, 0x94b, 512, 0x200_0040_0020),
            (&p4[..], 2, 0x1c0_0000, 0x400_0000, 16, 0x44054b, 307, 0x133_0040_0020),
            (&p3[..], 0, 0x540_0000, 0xb80_0000, 46, 0x94b, 512, 0x200_0040_0020),
        ] {
            let p = ok!(plan_of(&policy, progs, prio));
            eqs!(
                p.minimum_bytes => min, p.ideal_bytes => ideal, p.geometry.blocks => blks,
                p.geometry.directory_entries => 0x10_0000,
                p.geometry.pages as usize => blks * 0x400,
                p.geometry.directory_bytes => 0x80_0000, p.geometry.freelist_bytes => 0x4000,
                p.resource_control() => fl, p.pressure => press, p.resource_policy() => rpol,
            );
        }
        let empty = ok!(plan_of(&policy, &p0, 2));
        let p16 = ok!(M5Policy::new(&chip::M5_J714, &[0xff, 0xff], 10));
        let q = ok!(plan_of(&p16, &[[1024, 0, 0, 0, 0, 256]], 2));
        eqs!(
            empty.resource_control() => resources::DEFAULT_RESOURCE_CONTROL,
            empty.resource_policy() => resources::DEFAULT_RESOURCE_POLICY,
            (q.minimum_bytes, q.ideal_bytes, q.geometry.blocks) => (0x180_0000, 0x5c0_0000, 23),
            (q.resource_control(), q.pressure) => (0x54b, 512),
            plan_of(&policy, &p0, 4).err() => Some(EINVAL),
            policy.plan(&policy.demand(), 2, 0, 0).err() => Some(EINVAL),
        );
        for bad in [
            [0x80_0000, 0, 0, 0, 0, 64], [0, 0, 0, 0, 114689, 32], [0, 0, 0, 0, 0, 0],
            [0, 0, 0, 0, 0, 4097], [0, 0x8000, 0, 0, 0, 64], [u32::MAX, 0, u32::MAX, 0, 0, 64],
        ] { eqs!(plan_of(&policy, &[bad], 2).err() => Some(EINVAL)); }
        let (j714, j716c, ultra) = (&chip::M5_J714, &chip::M5_J716C, &chip::M5_J775D);
        checks!(
            M5Policy::new(j714, &[], 10).is_err(), M5Policy::new(j714, &[0, 0], 10).is_err(),
            M5Policy::new(j714, &[0x3ff, 0x3ff], 4).is_err(),
            PoolGeometry::g17s(j714, 0).is_err(), PoolGeometry::g17s(j714, 0x401).is_err(),
            PoolGeometry::g17s(j716c, 0x401).is_err(),
        );
        let arena = vm::M5_CANONICAL_RESV_END - target::M5_POOL_ARENA_START;
        let bof = |b, n| ok!(ok!(PoolGeometry::g17s(b, n)).backing_bytes());
        let (full_pro, full_max, def_u) = (bof(j714, 0x400), bof(j716c, 0x400), bof(ultra, DEF_B));
        eqs!(
            full_pro => 0x80_0000 + 0x4000 + 0x1_0000_0000,
            full_max => 0x100_0000 + 0x4000 + 0x2_0000_0000,
            bof(j714, DEF_B) => 0x80_0000 + 0x4000 + 8 * 0x40_0000,
            bof(j716c, DEF_B) => 0x100_0000 + 0x4000 + 8 * 0x80_0000,
            def_u => 0x3f_f000 * 8 + 0x4000 + 8 * 0x100_0000,
            queue::SksmComputeLayout::new(true, 32).pinned_bytes() => bof(chip::m5_board(), DEF_B),
        );
        checks!(
            full_pro as u64 * 8 <= arena, full_max as u64 * 4 <= arena,
            def_u as u64 <= crate::target::M5_DEFAULT_POOL_SLOT,
        );
        for board in [j714, j716c] {
            for blks in [1usize, 4, 8, 14, 40, 93] {
                let lay = queue::SksmPoolLayout::m5_with_blocks(board, false, 0x84_0000_0000, blks);
                let geo = ok!(PoolGeometry::g17s(board, blks));
                eqs!(
                    lay.total => ok!(geo.backing_bytes()), lay.blocks => geo.blocks,
                    lay.table_bytes => geo.directory_bytes + geo.freelist_bytes,
                );
            }
        }
    }
    #[test]
    fn test_m5_compute_resources_decode() {
        use core::mem::size_of;
        let policy = ok!(j714s_policy());
        let res = ring::PlanResources {
            policy: &policy, priority: 2, render: true, render_v2: false,
        };
        let dec = |b: &[u8], r: Option<&ring::PlanResources<'_>>| {
            ring::decode_packet(b, &ring::RenderLimits::KUNIT, r)
        };
        let mixed = [program(0, 0, 0, 0, 0, 64), program(512, 128, 64, 256, 16384, 256)];
        let mut buf = kbuf!(uapi::DRM_AURORA_MAX_PKT_BYTES as usize);

        let n = compute_resources_packet(&mut buf, &mixed, |_| {});
        let cmd = ok!(dec(ok!(buf.get(..n)), Some(&res)));
        let want_c =
            ok!(plan_of(&policy, &[[0, 0, 0, 0, 0, 64], [512, 128, 64, 256, 16384, 256]], 2));
        checks!(cmd.has_resources);
        eqs!(cmd.compute_plan => want_c, dec(ok!(buf.get(..n)), None).err() => Some(EOPNOTSUPP));
        for cnt in [1u16, 0, 3] {
            let n = compute_resources_packet(&mut buf, &mixed, |h| h.count = cnt);
            eqs!(dec(ok!(buf.get(..n)), Some(&res)).err() => Some(EINVAL));
        }
        let (mut flagged, mut padded) = (mixed, mixed);
        flagged[1].flags = 1;
        padded[0].pad = 1;
        for bad in [
            &flagged[..], &padded[..], &[program(0, 0, 0, 0, 0, 0)][..],
            &[program(0x80_0000, 0, 0, 0, 0, 64)][..],
        ] {
            let n = compute_resources_packet(&mut buf, bad, |_| {});
            eqs!(dec(ok!(buf.get(..n)), Some(&res)).err() => Some(EINVAL));
        }
        let n = compute_resources_packet(&mut buf, &mixed, |h| h.size_bytes += 8);
        ok!(buf.get_mut(4..8)).copy_from_slice(&((n + 8) as u32).to_le_bytes());
        ok!(buf.get_mut(n..n + 8)).fill(0);
        eqs!(dec(ok!(buf.get(..n + 8)), Some(&res)).err() => Some(EINVAL));

        let n = compute_resources_packet(&mut buf, &mixed[..1], |_| {});
        let ssz = size_of::<uapi::drm_aurora_sub_hdr>();
        let sub_len = ssz + size_of::<uapi::drm_aurora_compute_program>();
        let (head, tail) = buf.split_at_mut(n);
        ok!(tail.get_mut(..sub_len)).copy_from_slice(ok!(head.get(n - sub_len..n)));
        ok!(buf.get_mut(4..8)).copy_from_slice(&((n + sub_len) as u32).to_le_bytes());
        eqs!(dec(ok!(buf.get(..n + sub_len)), Some(&res)).err() => Some(EINVAL));

        let hdr_sz = size_of::<uapi::drm_aurora_pkt_hdr>()
            + size_of::<uapi::drm_aurora_pkt_render>();
        let render = uapi::drm_aurora_pkt_render {
            width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 8,
            utile_width_px: 32, utile_height_px: 32,
            vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
            ..Default::default()
        };
        let rpkt = |b: &mut [u8], sub_ty: u16, ent: &[u8], count: u16| {
            let sub_b = ssz + ent.len();
            let rhdr = uapi::drm_aurora_pkt_hdr {
                type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16,
                flags: 0, size_bytes: (hdr_sz + sub_b) as u32,
            };
            let sub = uapi::drm_aurora_sub_hdr { type_: sub_ty, count, size_bytes: sub_b as u32 };
            b.fill(0);
            let mut off = put_pod(b, 0, &rhdr);
            off = put_pod(b, off, &render);
            off = put_pod(b, off, &sub);
            ok!(b.get_mut(off..off + ent.len())).copy_from_slice(ent);
            off + ent.len()
        };
        let sub_res = uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RESOURCES as u16;
        let sub_v2 = uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RENDER_PROGRAMS_V2 as u16;
        let entry = |stage, aux| uapi::drm_aurora_render_program {
            secondary_bytes: 128, linked_bytes: 64, minimum_primary_bytes: 256,
            ..rprog(stage, 512, aux, 0, if stage == 1 { 128 } else { 0 }, 0)
        };
        let entries = [entry(0, 0), entry(1, 2)];
        const R1_SZ: usize = size_of::<uapi::drm_aurora_render_program>();
        let mut bytes = [0u8; 2 * R1_SZ];
        let o0 = put_pod(&mut bytes, 0, &entries[0]);
        put_pod(&mut bytes, o0, &entries[1]);
        let n = rpkt(&mut buf, sub_res, &bytes, 2);
        let cmd = ok!(dec(ok!(buf.get(..n)), Some(&res)));
        let want_r1 = ok!(policy.plan_render(
            entries.iter().map(resources::RenderProgram::from_uapi), 2, 0,
        ));
        let comp_only = ring::PlanResources { render: false, ..res };
        checks!(cmd.has_resources);
        eqs!(
            cmd.render_plan => want_r1,
            dec(ok!(buf.get(..n)), Some(&comp_only)).err() => Some(EOPNOTSUPP),
            dec(ok!(buf.get(..n)), None).err() => Some(EOPNOTSUPP),
        );
        let mut cb = [0u8; size_of::<uapi::drm_aurora_compute_program>()];
        put_pod(&mut cb, 0, &program(0, 0, 0, 0, 0, 64));
        let mut br = [0u8; R1_SZ];
        put_pod(&mut br, 0, &entry(2, 0));
        for (sl, cnt) in [
            (&bytes[..], 1u16), (&bytes[..], 3), (&[][..], 0), (&cb[..], 1), (&br[..], 1),
        ] {
            let n = rpkt(&mut buf, sub_res, sl, cnt);
            eqs!(dec(ok!(buf.get(..n)), Some(&res)).err() => Some(EINVAL));
        }

        let mesh_f = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_MESH;
        let obj_f = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_OBJECT;
        let task_f = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_TASK;
        let v2 = |legacy, threads, usage_flags| uapi::drm_aurora_render_program_v2 {
            legacy, threads, usage_flags,
        };
        let staged = uapi::drm_aurora_render_program { threadgroup_bytes: 0x4000, ..entry(0, 0) };
        let entries_v2 = [
            v2(entries[0], 0, 0), v2(entries[1], 0, 0),
            v2(staged, 64, mesh_f), v2(staged, 32, obj_f | task_f),
        ];
        const V2_SZ: usize = size_of::<uapi::drm_aurora_render_program_v2>();
        let mut bytes_v2 = [0u8; 4 * V2_SZ];
        for (i, e) in entries_v2.iter().enumerate() { put_pod(&mut bytes_v2, i * V2_SZ, e); }
        let res_v2 = ring::PlanResources { render_v2: true, ..res };
        let n = rpkt(&mut buf, sub_v2, &bytes_v2, 4);
        let cmd = ok!(dec(ok!(buf.get(..n)), Some(&res_v2)));
        let want_v2 = ok!(policy.plan_render(
            entries_v2.iter().map(|e| resources::RenderProgram::from_uapi_v2(e).map(|(p, _)| p)),
            2, 0,
        ));
        checks!(cmd.has_resources);
        eqs!(
            cmd.render_plan.mesh_class => resources::MESH_CLASS_TASK,
            cmd.render_plan =>
                resources::RenderPlan { mesh_class: resources::MESH_CLASS_TASK, ..want_v2 },
        );
        let n2 = rpkt(&mut buf, sub_v2, &bytes_v2[..2 * V2_SZ], 2);
        eqs!(
            ok!(dec(ok!(buf.get(..n2)), Some(&res_v2))).render_plan => want_r1,
            dec(ok!(buf.get(..n2)), Some(&res)).err() => Some(EOPNOTSUPP),
        );
        let n3 = rpkt(&mut buf, sub_v2, &bytes_v2[..3 * V2_SZ], 3);
        eqs!(
            ok!(dec(ok!(buf.get(..n3)), Some(&res_v2))).render_plan.mesh_class
                => resources::MESH_CLASS_MESH
        );
        let nb = rpkt(&mut buf, sub_v2, &bytes, 2);
        eqs!(dec(ok!(buf.get(..nb)), Some(&res_v2)).err() => Some(EINVAL));

        eqs!(ring::MAX_COMPUTE_PROGRAMS => 509);
        let mut many: KVec<uapi::drm_aurora_compute_program> = KVec::new();
        for i in 0..ring::MAX_COMPUTE_PROGRAMS as u32 {
            ok!(many.push(program(i * 16, 0, 0, 0, 0, 64), GFP_KERNEL));
        }
        let n = compute_resources_packet(&mut buf, &many, |_| {});
        checks!(n <= uapi::DRM_AURORA_MAX_PKT_BYTES as usize, n > 512);
        let ring_bytes = 2 * uapi::DRM_AURORA_MAX_PKT_BYTES as usize;
        let mut ring_mem = kbuf!(ring_bytes);
        ok!(ring_mem.get_mut(..n)).copy_from_slice(ok!(buf.get(..n)));
        let (mut cons, mut pkt_buf) = (0u32, kbuf!(ring::MAX_PKT_BYTES as usize));
        let (cmd, is_nop) = ok!(ok!(ring::read_next(
            ring::RingView::from_slice(&ring_mem), ring_bytes as u32 - 1, &mut cons, n as u32,
            &mut pkt_buf, &ring::RenderLimits::KUNIT, Some(&res),
        )));
        let last = (ring::MAX_COMPUTE_PROGRAMS as u32 - 1) * 16;
        checks!(!is_nop, cmd.has_resources);
        eqs!(cmd.compute_plan => ok!(plan_of(&policy, &[[last, 0, 0, 0, 0, 64]], 2)));

        ok!(many.push(program(0, 0, 0, 0, 0, 64), GFP_KERNEL));
        let mut big = kbuf!(ring_bytes);
        let n = compute_resources_packet(&mut big, &many, |_| {});
        checks!(n > uapi::DRM_AURORA_MAX_PKT_BYTES as usize);
        eqs!(dec(ok!(big.get(..n)), Some(&res)).err() => Some(EINVAL));
    }
    #[test]
    fn test_keep_plan_empty_kick() {
        use queue::{KeepPlan, KeepReason, LANE_COMPUTE, LANE_RENDER};
        let why = (KeepReason::Waits, 0);
        let mut empty = KeepPlan::new([true, true]);
        ok!(empty.ensure_part(why));
        let part = ok!(empty.parts.first());
        eqs!(empty.parts.len() => 1, part.lane => LANE_RENDER);
        checks!(part.cmds.is_empty(), part.after.is_none());
        let mut work = KeepPlan::new([true, true]);
        ok!(work.keep(LANE_COMPUTE, &ring::DecodedCmd::zeroed(), None, why, None));
        ok!(work.ensure_part(why));
        let part = ok!(work.parts.first());
        eqs!(work.parts.len() => 1, (part.lane, part.cmds.len()) => (LANE_COMPUTE, 1));
    }
    #[inline(never)]
    fn mixed_kick_packet(buf: &mut [u8], render: bool) -> usize {
        if render {
            let pkt = uapi::drm_aurora_pkt_render {
                width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 8,
                utile_width_px: 32, utile_height_px: 32, vdm_ctrl_stream_base: 0x10_1000_0000,
                isp_scissor_base: 0x10_1000_1000, ..Default::default()
            };
            let (off, _) = pkt_hdr_put(buf, uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER,
                core::mem::size_of_val(&pkt));
            put_pod(buf, off, &pkt)
        } else {
            let pkt = uapi::drm_aurora_pkt_compute {
                cdm_ctrl_stream_base: 0x10_0000_4000, cdm_ctrl_stream_end: 0x10_0000_8000,
                ..Default::default()
            };
            let (off, _) = pkt_hdr_put(buf, uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE,
                core::mem::size_of_val(&pkt));
            put_pod(buf, off, &pkt)
        }
    }

    #[test]
    fn test_classic_keep_mixed_kick() {
        use queue::{KeepPlan, KeepReason, LANE_RENDER};

        let limits = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8132)));
        let mut buf = wire_buf(32768);
        let mut pkt = wire_buf(ring::MAX_PKT_BYTES as usize);
        let mut cmd = ok!(ring::DecodedCmd::new_boxed());
        for (count, nr) in [(35usize, 14usize), (44, 18), (64, 18)] {
            let mut end = 0;
            for i in 0..count {
                end += mixed_kick_packet(ok!(buf.get_mut(end..)), i < 2 * nr && i % 2 == 0);
            }
            let mut plan = KeepPlan::new([true, true]);
            ok!(plan.reserve_classic(count));
            let parts = plan.parts.as_ptr();
            let reserved = ok!(plan.classic_cmds.as_ref());
            let (ptr, cap) = (reserved.as_ptr(), reserved.capacity());
            checks!(cap >= count, plan.parts.capacity() >= 1);
            let (mut cons, mut renders, mut computes, mut index) = (0, 0, 0, 0);
            while let Some(nop) = ok!(ring::read_next_into(
                ring::RingView::from_slice(&buf), buf.len() as u32 - 1, &mut cons, end as u32,
                &mut pkt, &limits, None, &mut cmd,
            )) {
                checks!(!nop);
                ring::number(&mut cmd, &mut renders, &mut computes);
                ok!(plan.keep(LANE_RENDER, &cmd, None, (KeepReason::Waits, index), None));
                index += 1;
            }
            eqs!(cons => end as u32, plan.parts.len() => 1, index => count);
            checks!(parts == plan.parts.as_ptr());
            let cmds = &ok!(plan.parts.first()).cmds;
            checks!(ptr == cmds.as_ptr(), cap == cmds.capacity());
            for (i, c) in cmds.iter().enumerate() {
                let n = (i + 1) as u64;
                let render = n.div_ceil(2).min(nr as u64);
                eqs!((c.rseq, c.cseq) => (render, n - render));
            }
            // A rewritten ring cannot force a growth allocation on the second scan.
            eqs!(plan.keep(LANE_RENDER, &cmd, None, (KeepReason::Waits, count), None).err()
                => Some(EINVAL));
            eqs!(ok!(queue::drain_classic_for_test(ok!(plan.parts.pop()))) => (32, count));
        }
    }

    #[test]
    fn test_keep_plan_lanes() {
        use queue::{After, KeepPlan, KeepReason, LANE_COMPUTE, LANE_RENDER};
        let (c, why) = (ring::DecodedCmd::zeroed(), (KeepReason::BehindEngine, 0));
        let mut p = KeepPlan::new([true, false]);
        ok!(p.keep(LANE_RENDER, &c, None, why, None));
        ok!(p.keep(LANE_RENDER, &c, None, why, None));
        eqs!(
            p.parts.len() => 1, p.parts.first().map(|x| x.cmds.len()) => Some(2),
            p.held => [true, false],
        );
        let after = p.after_other(LANE_COMPUTE, Some(7));
        checks!(matches!(after, Some(After::Part(0))));
        ok!(p.keep(LANE_COMPUTE, &c, None, (KeepReason::Barrier, 2), after));
        ok!(p.keep(LANE_RENDER, &c, None, why, None));
        eqs!(
            p.parts.len() => 3, p.held => [true, true],
            p.parts.get(1).map(|x| x.lane) => Some(LANE_COMPUTE),
            p.parts.get(2).map(|x| (x.lane, x.cmds.len())) => Some((LANE_RENDER, 1)),
        );
        let mut q = KeepPlan::new([true, false]);
        checks!(
            matches!(p.parts.get(1).and_then(|x| x.after), Some(After::Part(0))),
            matches!(q.after_other(LANE_COMPUTE, Some(7)), Some(After::Seq(7))),
            q.after_other(LANE_COMPUTE, None).is_none(),
        );
    }

    fn decoded_pkt(pkt_type: u16) -> ring::DecodedCmd {
        let mut c = ring::DecodedCmd::zeroed();
        c.pkt_type = pkt_type;
        c
    }
    #[test]
    fn test_ring_barrier_bits() {
        let mut c = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        eqs!(ring::barrier_bits(&c) => 0);
        c.compute.prior_render = 1;
        eqs!(ring::barrier_bits(&c) => 1);
        c.compute.prior_compute = 1;
        eqs!(ring::barrier_bits(&c) => 3);
        let mut r = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16);
        r.render.ta_prior_compute = 1;
        eqs!(ring::barrier_bits(&r) => 0b00_1010);
        r.render.frag_prior_render = 1;
        eqs!(ring::barrier_bits(&r) => 0b01_1011);
    }
    #[test]
    fn test_m5_initdata_abi_profiles() {
        use core::ptr::null_mut as nul;
        let spec = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
        let topo = chip::Topology::discover(spec, nul(), 0, false);
        let opp = chip::OppTable::load(nul(), false, 720);
        let mk = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va, size: v.len(),
        };
        let empty = initdata::FwBuf::empty;
        let va = |gpu_va| initdata::FwBuf { gpu_va, ..empty() };
        let (bva, pva, ra_va, ks_va) = (
            0xffff_fc20_0013_4000u64, 0xffff_fc20_0020_0000u64,
            0xffff_fc20_0011_0000u64, 0xffff_fc20_0050_0000u64,
        );
        let run = |prof: &'static abi::AbiProfile| {
            let (mut root, mut reg_a, mut bundle, mut priv_c, mut policy) = (
                wire_buf(0xc000), wire_buf(0x4000), wire_buf(0x34000),
                wire_buf(0x180000), wire_buf(0x4000),
            );
            let mut data = initdata::InitData {
                profile: prof, root: mk(&mut root, 0xffff_fc20_0010_8000),
                region_a: mk(&mut reg_a, ra_va), fwctl: va(0xffff_fc20_0011_8000),
                log_buf: empty(), bundle: mk(&mut bundle, bva), priv_cluster: mk(&mut priv_c, pva),
                hwdata_b: empty(), policy: mk(&mut policy, 0xffff_fc20_0012_0000),
                qos: va(0xffff_fc20_0051_0000), zero_page: va(0xffff_fc20_0052_0000),
                pb_desc: empty(), page_pool_desc: empty(), comp_ring0: va(0xffff_fc20_0060_0000),
                comp_ring1: empty(), lower_uma: va(ks_va), lower_param: empty(),
                pri_ctrl_state: nul(), sec_ctrl_state: nul(), pri_devctl_ring: nul(),
                sec_devctl_ring: nul(), event_state: nul(), event_ring: nul(),
                sec_event_state: nul(), sec_event_ring: nul(), work_states: [nul(); 12],
                work_rings: [nul(); 12], ready_ctrl_word: nul(), pri_devctl_prod: 0,
            };
            initdata::populate_sksm_bundle(spec, &topo, None, &opp, &mut data);
            (root, bundle, priv_c)
        };
        let (root0, b0, p0) = run(&abi::PROFILE_HAL300_27_0);
        check_words!(rd64, &root0;
            0x00 => abi::ROOT_VER_HAL300_27_0, 0x18 => bva + 0x2a380, 0xa8 => pva + 0x00f200,
            0x8018 => bva + 0x2e840, 0x80a8 => pva + 0x0c34c0, 0x80c0 => pva + 0x1777c0,
        );
        check_words!(rd64, &b0;
            0x27dc => ks_va, 0x5380 + 0x8254 => pva + 0x177880, 0x5380 + 0x11a1c => ra_va + 0x2000,
        );
        check_words!(rd32, &p0; 0x00ea80 + 0x774 => 1);
        check_words!(rd64, &p0;
            0x00ea80 + 0x778 => pva + 0x340 + 0xe71c, 0x340 + 0xe720 => pva + 0x00ea80 + 0x774,
        );
        let (root2, b2, p2) = run(&abi::PROFILE_HAL300_27_2);
        check_words!(rd64, &root2;
            0x00 => abi::ROOT_VER_HAL300_27_2, 0x18 => bva + 0x2a400, 0xa8 => pva + 0x00f240,
            0x8018 => bva + 0x2e8c0, 0x80a8 => pva + 0x0c3500, 0x80c0 => pva + 0x177800,
        );
        check_words!(rd64, &b2;
            0x27dc => ks_va, 0x5380 + 0x8254 => 0, 0x5380 + 0x8284 => pva + 0x1778c0,
            0x5380 + 0x11a1c => 0, 0x5380 + 0x11a4c => ra_va + 0x2000,
            0x2a400 + 0x254 + 3 * 8 => bva + 0x17ac0, 0x2a400 + 0x254 + 4 * 8 => bva + 0x17b40,
            0x2a400 + 0x20 + 9 * 32 + 24 => bva + 0x18400,
            0x2a400 + 0x20 + 12 * 32 + 24 => bva + 0x2a8c0,
            0x2e8c0 + 0x20 + 12 * 32 => pva + 0x1777c0,
            0x2e8c0 + 0x20 + 12 * 32 + 24 => bva + 0x2ed80,
        );
        check_words!(rd32, &b2;
            0x5380 + 0x492c => 5000, 0x5380 + 0x4a14 => 1600,
            0x5380 + 0x11a64 + 0x30 => 3, 0x5380 + 0x121b0 + 0x30 => 0x4524_9000,
        );
        check_words!(rd32, &p2; 0x00ea80 + 0x60c => 5000, 0x00ea80 + 0x784 => 1);
        check_words!(rd64, &p2;
            0x00ea80 + 0x788 => pva + 0x340 + 0xe71c, 0x340 + 0xe720 => pva + 0x00ea80 + 0x784,
        );
        eqs!(
            initdata::m5_submission_history_offs(abi::FwAbiId::V27_0) => (0x73c, 0x74c, 0x750),
            initdata::m5_submission_history_offs(abi::FwAbiId::V27_2) => (0x74c, 0x75c, 0x760),
        );
        let (root3, b3, _) = run(&abi::PROFILE_HAL300_27_3);
        check_words!(rd64, &root3; 0x00 => abi::ROOT_VER_HAL300_27_2);
        check_words!(rd64, &b3;
            0x5380 + 0x8284 => pva + 0x1778c0, 0x5380 + 0x11a4c => ra_va + 0x2000, 0x27e0 => ks_va,
        );
        check_words!(rd32, &b3; 0x2720 => 5000, 0x2846 => 1, 0x284a => 1);
    }
    #[test]
    fn test_other_pair_render_prior() {
        let mut c = ring::DecodedCmd::zeroed();
        c.rseq = 7;
        for (frag, ta, cross, want) in [
            (0, 0, true, Some(0)), (4, 0, true, Some(3)), (4, 0, false, None),
            (4, 2, true, Some(5)), (1, 2, true, None), (0, 7, true, None),
        ] {
            c.render.frag_prior_render = frag;
            c.render.ta_prior_render = ta;
            eqs!(queue::cross_pair_prior(&c, cross) => want);
        }
    }

    /// Classic tiling that names a render waits for the later of the two stages', and for the
    /// pair's newest whenever the log cannot name one the pair will reach.
    #[test]
    fn test_classic_ta_fs_wait() {
        use queue::{RenderLog, RenderMark, TilingWaits};
        let mut c = ring::DecodedCmd::zeroed();
        /* No earlier tiling on the pair named a render. */
        let mut wait = |log: &RenderLog, ta: u64, frag: u64, own: RenderMark, retired: u64,
                        initbm: bool| {
            c.rseq = own.seq;
            c.render.ta_prior_render = ta;
            c.render.frag_prior_render = frag;
            queue::classic_ta_fs_wait(log, &c, own, &mut TilingWaits::default(), retired, initbm)
        };
        /* The queues of a VM share the pair: its kicks run ahead of this queue's renders. */
        let mark = |seq, stamp| RenderMark { seq, kick: seq + 5, stamp, pair: 0, initbm: false };
        let at = |seq: u32| Some((seq + 5) * 0x100);
        let mut log = ok!(RenderLog::new());
        let own = RenderMark { kick: 100, ..mark(10, 3) };
        eqs!(wait(&log, 2, 2, own, 0, false) => None);
        for seq in 1..=9 { log.note(mark(seq, 3)); }
        log.note(own);
        let newest = Some(0x6300);
        let far = u64::from(u32::MAX);
        for (ta, frag, retired, initbm, want) in [
            (0, 0, 0, false, None), (0, 0, 0, true, None), (0, 1, 0, false, None),
            (0, 3, 0, false, None), (1, 0, 0, false, newest), (1, 1, 0, false, newest),
            (2, 0, 0, false, at(8)), (3, 3, 0, false, at(7)), (9, 9, 0, false, at(1)),
            /* A partial render needs the fragment stage's render too. */
            (3, 1, 0, false, newest), (3, 2, 0, false, at(8)), (2, 3, 0, false, at(8)),
            (1, 3, 0, false, newest), (3, 1, 13, false, newest),
            /* The named render retired (kick 13), a later one still runs. */
            (2, 2, 12, false, at(8)), (2, 2, 13, false, None), (3, 2, 13, false, None),
            /* InitBM in flight keeps the full wait. */
            (2, 2, 0, true, newest), (2, 2, 13, true, newest),
            /* Past the start of the queue. */
            (10, 10, 0, false, newest), (far, 0, 0, false, newest), (3, 10, 0, false, newest),
        ] {
            eqs!(wait(&log, ta, frag, own, retired, initbm) => want);
        }
        /* A render of an earlier pipe, one the pair cannot have kicked, an InitBM producer. */
        let old_kick = RenderMark { kick: 14, ..own };
        log.note(mark(8, 4));
        eqs!(wait(&log, 2, 2, own, 0, false) => newest, wait(&log, 3, 3, own, 0, false) => at(7),
            wait(&log, 3, 2, own, 0, false) => newest);
        log.note(RenderMark { kick: 14, ..mark(8, 3) });
        eqs!(wait(&log, 2, 2, old_kick, 0, false) => Some(0xd00));
        log.note(RenderMark { initbm: true, ..mark(8, 3) });
        eqs!(wait(&log, 2, 2, own, 0, false) => newest);
        /* Renders the log dropped. */
        for seq in 11..=200 { log.note(mark(seq, 3)); }
        let own = RenderMark { kick: 300, ..mark(200, 3) };
        let last = Some(299 * 0x100);
        eqs!(wait(&log, 127, 127, own, 0, false) => at(73),
            wait(&log, 128, 128, own, 0, false) => last,
            wait(&log, 150, 150, own, 0, false) => last,
            wait(&log, 150, 127, own, 0, false) => at(73));
    }
    /// Classic fragment-only render dependencies (`ta_prior_render == 0`, `frag_prior_render != 0`)
    /// emit an explicit `rrefs.fw_stamp[1]` barrier on `CL_R_FS_RING_OFF` unless TA already waited
    /// at or past that render or the target render has retired.
    #[test]
    fn test_classic_fs_prior_wait() {
        use queue::{RenderLog, RenderMark};
        let mut c = ring::DecodedCmd::zeroed();
        let mut wait = |log: &RenderLog, frag: u64, own: RenderMark, fs_wait: Option<u32>,
                        retired: u64, initbm: bool| {
            c.rseq = own.seq;
            c.render.ta_prior_render = 0;
            c.render.frag_prior_render = frag;
            queue::classic_fs_prior_wait(log, &c, own, fs_wait, retired, initbm)
        };
        let mark = |seq, stamp| RenderMark { seq, kick: seq + 5, stamp, pair: 0, initbm: false };
        let at = |seq: u32| Some((seq + 5) * 0x100);
        let mut log = ok!(RenderLog::new());
        let own = RenderMark { kick: 100, ..mark(10, 3) };
        let newest = Some(99 * 0x100);
        eqs!(wait(&log, 0, own, None, 0, false) => None,
            wait(&log, 2, own, None, 0, false) => None,
            wait(&log, 1, own, None, 0, false) => newest,
            wait(&log, 1, own, None, 99, false) => None);
        for seq in 1..=9 { log.note(mark(seq, 3)); }
        log.note(own);
        for (frag, fs_wait, retired, initbm, want) in [
            (0, None, 0, false, None),
            (0, None, 0, true, None),
            (1, None, 0, false, newest),
            (2, None, 0, false, at(8)),
            (3, None, 0, false, at(7)),
            (9, None, 0, false, at(1)),
            /* Already covered by TA's fragment wait (equal or newer, including wrap). */
            (1, newest, 0, false, None),
            (2, at(8), 0, false, None),
            (2, at(9), 0, false, None),
            /* Older TA fragment wait does not cover a newer fragment dependency. */
            (2, at(7), 0, false, at(8)),
            (1, at(8), 0, false, newest),
            /* Target render retired. */
            (2, None, 12, false, at(8)),
            (2, None, 13, false, None),
            /* InitBM in flight conservatively waits on newest unless retired or covered. */
            (2, None, 0, true, newest),
            (2, newest, 0, true, None),
            (2, None, 99, true, None),
            /* Past the start of the queue falls back to newest. */
            (10, None, 0, false, newest),
        ] {
            eqs!(wait(&log, frag, own, fs_wait, retired, initbm) => want);
        }
        /* Earlier pipe, invalid kick, and InitBM producer fall back to newest. */
        log.note(mark(8, 4));
        eqs!(wait(&log, 2, own, None, 0, false) => newest);
        log.note(RenderMark { kick: own.kick, ..mark(8, 3) });
        eqs!(wait(&log, 2, own, None, 0, false) => newest);
        log.note(RenderMark { initbm: true, ..mark(8, 3) });
        eqs!(wait(&log, 2, own, None, 0, false) => newest);
        /* Wraparound deduplication against `fs_wait`. */
        let wrap_own = RenderMark { seq: 10, kick: 0x0100_0001, stamp: 3, pair: 0, initbm: false };
        eqs!(
            wait(&log, 1, wrap_own, Some(0x0000_0100), 0, false) => None,
            wait(&log, 1, wrap_own, Some(0xffff_ff00), 0, false) => Some(0x0000_0000)
        );
    }
    /// `DRM_AURORA_FEAT_ORDERED_PARTIAL_RENDERS` is advertised on Classic (where
    /// `classic_fs_prior_wait()` orders fragment-only render priors on `CL_R_FS_RING_OFF` and
    /// firmware serializes OOM partial renders) and HAL300/HAL400, and withheld on HAL200 and
    /// Tier 3.
    #[test]
    fn test_ordered_partial_renders_feature_tiers() {
        const BIT: u64 =
            uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_ORDERED_PARTIAL_RENDERS as u64;
        const PRIOR: u64 =
            uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_EXACT_RENDER_PRIOR as u64
                | uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_RAY_QUERY_RESOURCES as u64
                | uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_SPLIT_EMPTY_TILES as u64;
        eqs!(BIT => 1u64 << 30, BIT & PRIOR => 0);

        let (mut classic, mut hal300_400, mut hal200, mut tier3) = (0usize, 0usize, 0usize, 0usize);
        for spec in &chip::CHIPS {
            let want = if spec.is_classic() {
                classic += 1;
                true
            } else if matches!(
                spec.cmd_abi,
                chip::CmdAbi::SksmHal300 | chip::CmdAbi::SksmHal400
            ) {
                hal300_400 += 1;
                true
            } else if spec.cmd_abi == chip::CmdAbi::SksmHal200 {
                hal200 += 1;
                false
            } else {
                checks!(spec.is_tier3());
                tier3 += 1;
                false
            };
            eqs!(
                spec.ordered_partial_renders() => want,
                file::ordered_partial_renders_feat(spec) => if want { BIT } else { 0 },
            );
        }
        checks!(classic >= 6, hal300_400 >= 7, hal200 >= 3, tier3 >= 8);
        eqs!(
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x8132))) => BIT,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x6030))) => BIT,
            file::ordered_partial_renders_feat(j700_27_2()) => BIT,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x6050))) => BIT,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x8152))) => BIT,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x6040))) => 0,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x6041))) => 0,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x8140))) => 0,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x8103))) => 0,
        );
    }
    /// A fragment wait stands in for the tilemap owner's tiling only at or past its render.
    #[test]
    fn test_classic_ct_wait() {
        use queue::classic_ct_wait as ct;
        eqs!(ct(None, None) => None, ct(None, Some(0x500)) => None,
            ct(Some(0x500), None) => Some(0x500), ct(Some(0x500), Some(0x400)) => Some(0x500),
            ct(Some(0x500), Some(0x500)) => None, ct(Some(0x500), Some(0x900)) => None,
            ct(Some(0xffff_ff00), Some(0x100)) => None,
            ct(Some(0x100), Some(0xffff_ff00)) => Some(0x100));
    }
    /// Tiling that names a render on HAL200's only pair waits for the later of the two stages'.
    #[test]
    fn test_hal200_one_pair_ta_wait() {
        let mut log = ok!(queue::RenderLog::new());
        for seq in 1..=9 {
            log.note(queue::RenderMark { seq, kick: seq * 10, stamp: seq, pair: 0, initbm: false });
        }
        let mut c = ring::DecodedCmd::zeroed();
        c.rseq = 10;
        for (ta, frag, retired, want) in [
            (0, 0, 0, None), (0, 1, 0, None), (0, 3, 0, None), (1, 0, 0, Some(90)),
            (1, 1, 0, Some(90)), (3, 1, 0, Some(90)), (3, 2, 0, Some(80)), (3, 0, 0, Some(70)),
            (2, 2, 7, Some(80)), (2, 2, 8, None), (3, 0, 8, None), (10, 0, 0, Some(90)),
            (40, 0, 0, Some(90)), (3, 40, 0, Some(90)),
        ] {
            c.render.ta_prior_render = ta;
            c.render.frag_prior_render = frag;
            let through = queue::hal200_ta_through(&log, &c, 0, retired);
            /* No earlier tiling on the pair named a render. */
            let mut tiling = queue::TilingWaits::default();
            eqs!(queue::hal200_ta_fs_wait(&c, through, &mut tiling, (90, 9), retired) => want);
        }
    }
    /// The fragment kick the tiling of each of a pair's renders waits for, on Classic and on a
    /// HAL200 queue's only pair. A step is a render's `ta_prior_render` and `frag_prior_render`,
    /// what the pair had retired by then and the wait, both as the render's place from 1. Kicks
    /// start past `base`.
    fn check_tiling_waits(base: u64, steps: &[(u64, u64, u64, u64)]) {
        use queue::RenderMark;
        for classic in [true, false] {
            let mut log = ok!(queue::RenderLog::new());
            let mut tiling = queue::TilingWaits::default();
            let mut c = ring::DecodedCmd::zeroed();
            for (seq, &(ta, frag, retired, want)) in (1u64..).zip(steps) {
                c.rseq = seq;
                c.render.ta_prior_render = ta;
                c.render.frag_prior_render = frag;
                /* A Classic kick is its stamp and the mark names the pipe. HAL200 has both. */
                let stamp = if classic { 3 } else { 40 + seq };
                let own = RenderMark { seq, kick: base + seq, stamp, pair: 0, initbm: false };
                let at = |n: u64| (n != 0).then_some(base + n);
                if classic {
                    let got = queue::classic_ta_fs_wait(
                        &log, &c, own, &mut tiling, base + retired, false,
                    );
                    eqs!(got => at(want).map(|kick| (kick as u32) << 8));
                } else {
                    let through = queue::hal200_ta_through(&log, &c, 0, 40 + retired);
                    let newest = (own.kick - 1, stamp - 1);
                    let got = queue::hal200_ta_fs_wait(
                        &c, through, &mut tiling, newest, 40 + retired,
                    );
                    eqs!(got => at(want));
                }
                log.note(own);
            }
        }
    }
    /// Tiling that names no render waits for the one its fragment stage names if an earlier
    /// render's tiling skipped it, and for nothing past what that tiling could have waited for.
    #[test]
    fn test_inherited_tiling_wait() {
        /* The Classic stamp wraps at the 2nd, 3rd and 4th render, HAL200's kick passes 32 bits. */
        for base in [0, 0xff_fffe, 0xff_fffd, 0xff_fffc, 0xffff_fffd] {
            let run = |steps: &[_]| check_tiling_waits(base, steps);
            /* Render 3 needs only render 1, and render 4 samples what render 2 writes. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (0, 2, 0, 2)]);
            /* No tiling named a render. */
            run(&[(0, 0, 0, 0), (0, 1, 0, 0), (0, 2, 0, 0), (0, 1, 0, 0)]);
            /* Renders 3 and 4 came after the tiling that could have waited for them. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (0, 1, 0, 2), (0, 1, 0, 0)]);
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (0, 0, 0, 0), (0, 1, 0, 2)]);
            /* The next tiling that names a render moves that bound. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (3, 3, 0, 1), (0, 2, 0, 3)]);
            /* The ring already waits for the render, or for a later one. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (0, 3, 0, 0), (0, 3, 0, 2)]);
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (1, 1, 0, 2), (0, 2, 0, 0), (0, 4, 0, 0)]);
            /* A wait for the render before leaves the later one to wait for. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (0, 0, 0, 0), (3, 3, 0, 1), (0, 3, 0, 2),
                (0, 3, 0, 3)]);
            /* The render retired, or did after render 3 skipped it. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (0, 2, 2, 0)]);
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 1, 0), (0, 2, 1, 2), (0, 3, 2, 0)]);
            /* What it names still runs, but all that tiling could have waited for retired. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (0, 1, 2, 0)]);
        }
    }
    /// InitBM takes the place of its render's own fragment wait, so the tiling behind it keeps
    /// what earlier tiling skipped and no more. The pair's other queues share both.
    #[test]
    fn test_classic_initbm_tiling_wait() {
        use queue::{RenderMark, TilingWaits};
        let mut c = ring::DecodedCmd::zeroed();
        let mut wait = |log: &queue::RenderLog, tiling: &mut TilingWaits, own: RenderMark,
                        ta: u64, frag: u64| {
            c.rseq = own.seq;
            c.render.ta_prior_render = ta;
            c.render.frag_prior_render = frag;
            queue::classic_ta_fs_wait(log, &c, own, tiling, 0, own.initbm)
        };
        let mark = |seq, kick, initbm| RenderMark { seq, kick, stamp: 3, pair: 0, initbm };
        let mut log = ok!(queue::RenderLog::new());
        for seq in 1..=2 { log.note(mark(seq, seq, false)); }
        for (ta, frag, want) in [(0, 0, None), (0, 1, Some(0x200)), (2, 2, Some(0x200))] {
            let mut tiling = TilingWaits::default();
            eqs!(wait(&log, &mut tiling, mark(3, 3, true), 2, 2) => None,
                tiling => TilingWaits::default(),
                wait(&log, &mut tiling, mark(3, 3, false), 2, 2) => Some(0x100),
                wait(&log, &mut tiling, mark(4, 4, true), ta, frag) => want);
        }
        /* Kicks 1 to 3 are another queue's. */
        let mut tiling = TilingWaits::default();
        let mut other = ok!(queue::RenderLog::new());
        eqs!(wait(&log, &mut tiling, mark(3, 3, false), 2, 2) => Some(0x100));
        other.note(mark(1, 4, false));
        eqs!(wait(&other, &mut tiling, mark(2, 5, false), 0, 1) => Some(0x200));
    }

    /// M5 same-pair ordering: selective `(class 1, 0x0a741=0)` for fragment-dependent renders,
    /// `(class 3, 0x0a741=3)` preserved for independent renders, and exact `ta_prior_render > 1`
    /// resolution through `RenderLog::through`.
    #[test]
    fn test_m5_same_pair_order() {
        use queue::{m5_same_pair_order, M5SamePairOrder, RenderMark, Through};
        let older = RenderMark { seq: 8, kick: 100, stamp: 8, pair: 0, initbm: false };
        let ord = |ta_wait_ts, skip_same_pair_hazard_ta, fs_parent_class, fs_aux_control| {
            M5SamePairOrder {
                ta_wait_ts, skip_same_pair_hazard_ta, fs_parent_class, fs_aux_control,
            }
        };
        let (no, nw, at) = (Through::Nothing, Through::Newest, Through::At(older));
        for ((ps, pt, busy, ta, frag, haz, tt, ft), want) in [
            /* First render on a pair: no same-pair wait, default class 3 + 0x0a741=3. */
            ((0, 0, false, 0, 1, false, no, nw), ord(None, false, 3, 3)),
            /* Independent render: TA free, 3D keeps class 3 + 0x0a741=3 pipelining. */
            ((10, 105, true, 0, 0, false, no, no), ord(None, true, 3, 3)),
            /* Fragment-only barrier (ta=0, frag=1): TA free, 3D class 1 + 0x0a741=0. */
            ((10, 105, true, 0, 1, false, no, nw), ord(None, true, 1, 0)),
            /* Exact older TA render (ta=3 -> kick 100 < prev_ts 105, frag=1):
             * TA waits on older kick 100 (overlaps prev_ts 105), 3D uses class 1 + 0x0a741=0. */
            ((10, 105, true, 3, 1, false, at, nw), ord(Some(100), true, 1, 0)),
            /* Evicted TA render (Through::Newest): conservatively waits on prev_ts. */
            ((10, 105, true, 80, 1, false, nw, nw), ord(Some(105), true, 1, 0)),
            /* Unbarriered same-pair attachment hazard: TA free, 3D class 1 + 0x0a741=0. */
            ((10, 105, true, 0, 0, true, no, no), ord(None, true, 1, 0)),
            /* Exact disjoint frag suffix (ta=3, frag=3 -> kick 100 < prev_ts 105):
             * when prev is retired, 3D keeps class 3; when prev is in flight, conservatively class 1. */
            ((10, 105, false, 3, 3, false, at, at), ord(Some(100), true, 3, 3)),
            ((10, 105, true, 3, 3, false, at, at), ord(Some(100), true, 1, 0)),
        ] {
            eqs!(m5_same_pair_order(ps, pt, busy, ta, frag, haz, tt, ft) => want);
        }
        /* Exact log lookup glue: counts at or past queue start keep full wait (`Newest`);
         * valid in-range counts resolve the newest render on the same pair up to `rseq - prior`. */
        let mut log = ok!(queue::RenderLog::new());
        log.note(older);
        eqs!(
            queue::same_pair_log_through(&log, 11, 3, 0) => at,
            queue::same_pair_log_through(&log, 11, 3, 1) => no,
            queue::same_pair_log_through(&log, 11, 11, 0) => nw,
            queue::same_pair_log_through(&log, 11, 20, 0) => nw,
            queue::same_pair_log_through(&log, 11, 1, 0) => nw,
        );
    }
    #[test]
    fn test_m5_27_2_g17d_policy_words() {
        let common: &[(usize, u32)] = &[(0x492c, 5000), (0x4a14, 1600)];
        let g17d: &[(usize, u32)] = &[
            (0x4920, 2500), (0x4928, 800), (0x492c, 1100), (0x49e4, 0), (0x4a14, 1600),
        ];
        eqs!(
            initdata::m5_27_2_policy_words(&chip::M5_J775D) => g17d,
            initdata::m5_27_2_policy_words(&chip::M5_J714) => common,
            initdata::m5_27_2_policy_words(&chip::M5_J716C) => common,
        );
    }

    #[derive(Default)]
    struct FakeMailbox {
        holds: core::cell::Cell<u32>,
        hold_ok: core::cell::Cell<bool>,
        fail: core::cell::Cell<bool>,
        rang: core::cell::Cell<[Option<(queue::DoorbellKey, u32)>; 8]>,
        rang_len: core::cell::Cell<usize>,
        refused: core::cell::Cell<Option<(queue::DoorbellKey, Error)>>,
        refused_len: core::cell::Cell<usize>,
        locked: core::cell::Cell<bool>,
        rang_locked: core::cell::Cell<[bool; 8]>,
        holds_at_lock: core::cell::Cell<[u32; 8]>,
        locks: core::cell::Cell<usize>,
        holds_at_unlock: core::cell::Cell<Option<u32>>,
        tx_recs: core::cell::Cell<[Option<(u32, u64, u16, u8, bool)>; 8]>,
        tx_len: core::cell::Cell<usize>,
        render_marks: core::cell::RefCell<fw::ClassicRenderTxMarks>,
        compute_marks: core::cell::RefCell<fw::ClassicComputeTxMarks>,
    }
    impl FakeMailbox {
        fn new() -> Self { let s = Self::default(); s.hold_ok.set(true); s }
        fn tx_rec(&self, i: usize) -> Option<(u32, u64, u16, u8, bool)> {
            self.tx_recs.get().get(i).copied().flatten()
        }
        fn rh(&self) -> (usize, u32) { (self.rang_len.get(), self.holds.get()) }
        fn ref_st(&self) -> (usize, Option<(queue::DoorbellKey, Error)>, u32) {
            (self.refused_len.get(), self.refused.get(), self.holds.get())
        }
        fn rang_locked(&self, i: usize) -> bool {
            self.rang_locked.get().get(i).copied().unwrap_or(false)
        }
        fn holds_at_lock(&self, i: usize) -> u32 {
            self.holds_at_lock.get().get(i).copied().unwrap_or(u32::MAX)
        }
        fn rang(&self, i: usize) -> Option<(queue::DoorbellKey, u32)> {
            self.rang.get().get(i).copied().flatten()
        }
    }
    struct FakeHold<'a>(&'a core::cell::Cell<u32>);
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
    struct FakeQueueLock<'a>(&'a FakeMailbox);
    impl<'a> FakeQueueLock<'a> {
        fn lock(m: &'a FakeMailbox) -> Self {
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
    fn doorbell(compute: bool, prio: u8) -> queue::DoorbellKey {
        queue::DoorbellKey { compute, dm: 2, prio }
    }
    #[test]
    fn test_may_defer_doorbell() {
        use queue::may_defer_doorbell as defer;
        let mut comp = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        let rend = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16);
        for ends in [false, true] {
            checks!(
                defer(true, true, Some(&comp), ends), defer(true, true, Some(&rend), ends),
                !defer(true, false, Some(&comp), ends), !defer(true, false, Some(&rend), ends),
                !defer(false, true, Some(&comp), ends), !defer(false, true, Some(&rend), ends),
                !defer(false, true, None, ends), !defer(false, false, None, ends),
            );
        }
        comp.has_timestamps = true;
        checks!(
            !defer(true, true, Some(&comp), true), !defer(true, true, None, false),
            !defer(true, false, None, false), defer(true, true, None, true),
            defer(true, false, None, true),
        );
    }
    #[test]
    fn test_doorbell_key_same_message() {
        let wire = |k: queue::DoorbellKey| {
            (0x83u64 << 48) | u64::from(k.dm) | (u64::from(k.prio) << 2)
        };
        for prio in 0..3u8 {
            let (c, r) = (doorbell(true, prio), doorbell(false, prio));
            checks!(c.same_message(&r), r.same_message(&c));
            eqs!(wire(c) => wire(r));
            for other in 0..3u8 {
                let o = doorbell(false, other);
                eqs!(c.same_message(&o) => prio == other, c.same_message(&o) => wire(c) == wire(o));
            }
            let g17p = queue::DoorbellKey { compute: false, dm: 0, prio };
            checks!(!c.same_message(&g17p), wire(c) != wire(g17p));
        }
    }
    #[test]
    fn test_doorbell_cross_engine_coalesces() {
        let (mb, comp, rend) = (FakeMailbox::new(), doorbell(true, 1), doorbell(false, 1));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            for k in [comp, rend, rend] { db.publish(k, true); }
            checks!(db.is_pending());
            eqs!(mb.rh() => (0, 1));
            db.publish(comp, false);
            checks!(!db.is_pending());
            eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((comp, 1)));
        }
        eqs!(mb.rang_len.get() => 1, mb.refused_len.get() => 0);
    }
    #[test]
    fn test_doorbell_idle_after_other_engine_rings_at_once() {
        let (mb, rend, comp) = (FakeMailbox::new(), doorbell(false, 0), doorbell(true, 0));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(rend, true);
            eqs!(mb.rang_len.get() => 0);
            db.publish(comp, false);
            checks!(!db.is_pending());
            eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((comp, 1)));
        }
        eqs!(mb.rang_len.get() => 1);
    }
    #[test]
    fn test_doorbell_busy_burst_coalesces() {
        let (mb, key) = (FakeMailbox::new(), doorbell(true, 1));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(key, true);
            checks!(db.is_pending());
            eqs!(mb.holds.get() => 1);
            db.publish(key, true);
            db.publish(key, true);
            eqs!(mb.rh() => (0, 1));
            db.publish(key, false);
            checks!(!db.is_pending());
            eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((key, 1)));
        }
        eqs!(mb.rang_len.get() => 1, mb.refused_len.get() => 0);
        let (mb, key) = (FakeMailbox::new(), doorbell(false, 2));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(key, true);
            db.publish(key, true);
            db.flush();
            eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((key, 1)));
            db.flush();
        }
        eqs!(mb.rang_len.get() => 1);
    }
    #[test]
    fn test_doorbell_idle_rings_at_once() {
        let (mb, key) = (FakeMailbox::new(), doorbell(true, 0));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(key, false);
            checks!(!db.is_pending());
            eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((key, 0)));
            mb.hold_ok.set(false);
            db.publish(key, true);
            checks!(!db.is_pending());
            eqs!(mb.rh() => (2, 0));
        }
        eqs!(mb.rang_len.get() => 2);
    }
    #[test]
    fn test_doorbell_mismatch_rings_older_first() {
        let (mb, p0, p2) = (FakeMailbox::new(), doorbell(false, 0), doorbell(false, 2));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(p0, true);
            db.publish(p2, false);
        }
        eqs!(mb.rh() => (2, 0), mb.rang(0) => Some((p0, 1)), mb.rang(1) => Some((p2, 0)));
        let (mb, c1, r2) = (FakeMailbox::new(), doorbell(true, 1), doorbell(false, 2));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(c1, true);
            db.publish(r2, true);
            checks!(db.is_pending());
            eqs!(mb.rh() => (1, 1), mb.rang(0) => Some((c1, 2)));
            db.flush();
        }
        eqs!(mb.rh() => (2, 0), mb.rang(1) => Some((r2, 1)));
        let (mb, a, b) = (FakeMailbox::new(), doorbell(true, 0), doorbell(false, 1));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            for (k, d) in [(a, true), (b, true), (a, true), (b, false)] { db.publish(k, d); }
        }
        eqs!(
            mb.rh() => (4, 0), mb.rang(0).map(|r| r.0) => Some(a),
            mb.rang(1).map(|r| r.0) => Some(b), mb.rang(2).map(|r| r.0) => Some(a),
            mb.rang(3) => Some((b, 0)),
        );
    }
    #[test]
    fn test_doorbell_exit_flushes_and_reports_refusal() {
        use queue::DoorbellBatch as Db;
        let key = doorbell(true, 1);
        let mb = FakeMailbox::new();
        { let mut db = Db::new(&mb); db.publish(key, true); eqs!(mb.rh() => (0, 1)); }
        eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((key, 1)));
        let mb = FakeMailbox::new();
        {
            let mut db = Db::new(&mb);
            db.publish(key, true);
            db.flush();
            eqs!(mb.rang_len.get() => 1);
            checks!(!db.is_pending());
        }
        eqs!(mb.rang_len.get() => 1);
        let mb = FakeMailbox::new();
        {
            let mut db = Db::new(&mb);
            db.publish(key, true);
            mb.fail.set(true);
            db.flush();
            checks!(!db.is_pending());
            eqs!(mb.ref_st() => (1, Some((key, EIO)), 0));
        }
        eqs!(mb.refused_len.get() => 1, mb.rang_len.get() => 0);
        let mb = FakeMailbox::new();
        { let mut db = Db::new(&mb); db.publish(key, true); mb.fail.set(true); }
        eqs!(mb.refused_len.get() => 1, mb.holds.get() => 0);
        let mb = FakeMailbox::new();
        {
            let mut db = Db::new(&mb);
            db.publish(key, true);
            mb.fail.set(true);
            db.publish(doorbell(false, 2), false);
            checks!(!db.is_pending());
        }
        eqs!(mb.ref_st() => (1, Some((key, EIO)), 0));
        let mut st = queue::DeferredDoorbell::<()>::new();
        eqs!(st.publish(key, Some(()), |_| Ok(())) => Ok(()), st.flush(|_| Err(EIO)) => Err(EIO));
        checks!(!st.is_pending());
        eqs!(st.flush(|_| Err(EIO)) => Ok(()));
    }
    #[test]
    fn test_backlog_partial_publish() {
        use queue::{requeue_next, Next};
        let slot = stamp_slot!(6);
        let (gate, _) = ok!(slot.push(true));
        checks!(
            matches!(requeue_next(Some(&gate), true), Next::Done),
            matches!(requeue_next(Some(&gate), false), Next::Wait(_)),
            matches!(requeue_next(None, true), Next::Retry),
            matches!(requeue_next(None, false), Next::Retry),
        );
        for published in [false, true] {
            let mb = FakeMailbox::new();
            let (mut db, g, mut armed) =
                (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb), false);
            if published { db.publish(doorbell(false, 1), true); }
            queue::finish_backlog_pass(g, &mut db, published, || {
                checks!(!mb.locked.get());
                eqs!(mb.rh() => (1, 0));
                armed = true;
            });
            eqs!(armed => published);
            checks!(!db.is_pending(), !mb.locked.get());
        }
        slot.abort_all(ECANCELED);
    }
    #[test]
    fn test_doorbell_last_rings_after_unlock() {
        let (mb, key) = (FakeMailbox::new(), doorbell(false, 1));
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(key, queue::may_defer_doorbell(true, false, None, true));
            checks!(db.is_pending());
            eqs!(mb.rh() => (0, 1));
            queue::unlock_then_ring(g, &mut db);
            checks!(!db.is_pending(), !mb.locked.get(), !mb.rang_locked(0));
            eqs!(
                mb.holds_at_unlock.get() => Some(1), mb.rh() => (1, 0),
                mb.rang(0) => Some((key, 1)),
            );
        }
        eqs!(mb.rang_len.get() => 1, mb.refused_len.get() => 0);
    }
    #[test]
    fn test_doorbell_burst_then_last_after_unlock() {
        use queue::may_defer_doorbell as defer;
        let cc = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        let rc = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16);
        let (mb, comp, rend) = (FakeMailbox::new(), doorbell(true, 2), doorbell(false, 2));
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(comp, defer(true, true, Some(&rc), true));
            db.publish(rend, defer(true, true, Some(&cc), true));
            eqs!(mb.rang_len.get() => 0);
            db.publish(comp, defer(true, false, Some(&rc), true));
            checks!(mb.rang_locked(0));
            eqs!(mb.rh() => (1, 0));
            db.publish(rend, defer(true, true, Some(&rc), true));
            db.publish(rend, defer(true, false, None, true));
            eqs!(mb.rh() => (1, 1));
            queue::unlock_then_ring(g, &mut db);
            checks!(!mb.rang_locked(1));
            eqs!(mb.rh() => (2, 0), mb.rang(1) => Some((rend, 1)));
        }
        eqs!(mb.rang_len.get() => 2);
    }
    #[test]
    fn test_g17p_split_doorbell_coalesces() {
        use queue::{may_defer_doorbell as defer, next_shares_split_doorbell as shares};
        let cc = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        let rc = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16);
        checks!(
            shares(true, Some(&cc)), !shares(true, Some(&rc)), !shares(true, None),
            shares(false, Some(&rc)), !shares(false, Some(&cc)), !shares(false, None),
        );
        let comp = doorbell(true, 1);
        let rend = queue::DoorbellKey { compute: false, dm: 0, prio: 1 };
        let kick = |busy: bool, compute: bool, next: Option<&ring::DecodedCmd>| {
            defer(true, busy && shares(compute, next), next, false)
        };
        let mb = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(rend, kick(false, false, None));
            checks!(!db.is_pending(), mb.rang_locked(0));
            eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((rend, 0)));
            drop(g);
        }
        let mb = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(rend, kick(true, false, Some(&rc)));
            db.publish(rend, kick(true, false, Some(&rc)));
            eqs!(mb.rh() => (0, 1));
            db.publish(rend, kick(true, false, None));
            checks!(!db.is_pending(), mb.rang_locked(0));
            eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((rend, 1)));
            drop(g);
        }
        eqs!(mb.rang_len.get() => 1, mb.refused_len.get() => 0);
        let mb = FakeMailbox::new();
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(comp, kick(true, true, Some(&cc)));
            db.publish(comp, kick(true, true, Some(&rc)));
            eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((comp, 1)));
            db.publish(rend, kick(true, false, Some(&cc)));
            db.publish(comp, kick(true, true, None));
        }
        eqs!(
            mb.rh() => (3, 0), mb.rang(1) => Some((rend, 0)), mb.rang(2) => Some((comp, 0)),
        );
        let mb = FakeMailbox::new();
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(rend, kick(true, false, Some(&rc)));
            db.flush();
            eqs!(mb.rh() => (1, 0));
            db.publish(rend, kick(true, false, Some(&rc)));
            mb.fail.set(true);
        }
        eqs!(mb.ref_st() => (1, Some((rend, EIO)), 0), mb.rang_len.get() => 1);
    }
    #[test]
    fn test_doorbell_last_with_recovery() {
        let key = doorbell(true, 0);
        let mb = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            mb.hold_ok.set(false);
            db.publish(key, queue::may_defer_doorbell(true, true, None, true));
            checks!(!db.is_pending(), mb.rang_locked(0));
            eqs!(mb.rang_len.get() => 1, mb.rang(0) => Some((key, 0)));
            queue::unlock_then_ring(g, &mut db);
            eqs!(mb.rang_len.get() => 1);
        }
        eqs!(mb.rh() => (1, 0));
        let mb = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(key, true);
            mb.hold_ok.set(false);
            eqs!(mb.holds.get() => 1);
            queue::unlock_then_ring(g, &mut db);
            checks!(!mb.rang_locked(0));
            eqs!(
                mb.holds_at_unlock.get() => Some(1), mb.rang(0) => Some((key, 1)),
                mb.holds.get() => 0,
            );
        }
        eqs!(mb.rang_len.get() => 1);
    }
    #[test]
    fn test_doorbell_last_refused_after_unlock() {
        let (mb, key) = (FakeMailbox::new(), doorbell(false, 0));
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(key, true);
            mb.fail.set(true);
            queue::unlock_then_ring(g, &mut db);
            checks!(!mb.locked.get(), !db.is_pending());
            eqs!(mb.ref_st() => (1, Some((key, EIO)), 0));
        }
        eqs!(mb.refused_len.get() => 1, mb.rang_len.get() => 0);
    }
    #[test]
    fn test_doorbell_error_exit_rings_under_lock() {
        let (mb, key) = (FakeMailbox::new(), doorbell(true, 1));
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(key, true);
            db.flush();
            checks!(mb.rang_locked(0));
            eqs!(mb.rh() => (1, 0));
            queue::unlock_then_ring(g, &mut db);
        }
        eqs!(mb.rang_len.get() => 1);
        let mb = FakeMailbox::new();
        { let (_db, _g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb)); }
        eqs!(mb.rh() => (0, 0));
    }
    #[test]
    fn test_doorbell_never_held_across_relock() {
        let mb = FakeMailbox::new();
        let keys = [doorbell(true, 1), doorbell(false, 1), doorbell(false, 1)];
        for (i, &key) in keys.iter().enumerate() {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(key, queue::may_defer_doorbell(true, i != 0, None, true));
            eqs!(mb.holds.get() => 1);
            queue::unlock_then_ring(g, &mut db);
            eqs!(mb.rang_len.get() => i + 1);
            checks!(!mb.rang_locked(i));
        }
        eqs!(mb.locks.get() => 3, mb.holds.get() => 0);
        for i in 0..3 { eqs!(mb.holds_at_lock(i) => 0); }
    }
    #[test]
    fn test_classic_slot_busy_and_doorbell_batch() {
        use queue::{may_defer_classic_doorbell as defer, DoorbellKey};
        use vm::{
            classic_slot_settle_step as settle, ClassicSlotSettle as S,
            CLASSIC_SLOT_SETTLE_LIMIT_NS as LIMIT, CLASSIC_SLOT_SPIN_ITERS as SPINS,
        };
        // Bounded non-sleeping settle step: brief spin, then non-blocking Keep, then hard timeout.
        eqs!(
            settle(0, 0, LIMIT) => S::Spin,
            settle(SPINS - 1, 0, LIMIT) => S::Spin,
            settle(SPINS, 0, LIMIT) => S::Keep,
            settle(SPINS, LIMIT - 1, LIMIT) => S::Keep,
            settle(SPINS, LIMIT, LIMIT) => S::TimedOut
        );

        let cc = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        let rc = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16);
        let mut rc_ts = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16);
        rc_ts.has_timestamps = true;
        // Idle or first-ever submit always rings immediately; busy same-engine chains coalesce.
        checks!(
            !defer(false, false, false, Some(&rc), true),
            !defer(true, false, true, Some(&rc), true),
            defer(true, false, false, Some(&rc), false),
            !defer(true, false, false, Some(&rc_ts), true),
            !defer(true, false, false, Some(&cc), true),
            defer(true, false, false, None, true),
            !defer(true, false, false, None, false)
        );

        let fs = DoorbellKey { compute: false, dm: 1, prio: 0 };
        let ta = DoorbellKey { compute: false, dm: 0, prio: 0 };
        let comp = DoorbellKey { compute: true, dm: 2, prio: 0 };

        // 14-pass render.pass_chain from idle: pass 0 rings FS->TA immediately; passes 1..13
        // coalesce into one FS->TA flush after unlock_then_ring (4 doorbells instead of 28).
        let mb = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            for pass in 0..14usize {
                let next = (pass + 1 < 14).then_some(&rc);
                let d = defer(pass > 0, false, false, next, true);
                db.publish_classic(1, d);
                db.publish_classic(0, d);
            }
            checks!(db.is_pending());
            eqs!(mb.rh() => (2, 1), mb.rang(0) => Some((fs, 0)), mb.rang(1) => Some((ta, 0)));
            queue::unlock_then_ring(g, &mut db);
            checks!(!db.is_pending(), !mb.rang_locked(2), !mb.rang_locked(3));
            eqs!(
                mb.rh() => (4, 0),
                mb.rang(2) => Some((fs, 1)),
                mb.rang(3) => Some((ta, 1))
            );
        }

        // Pre-block flush on slot-busy + cross-engine flush ordering (FS -> TA -> Compute).
        let mb2 = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb2), FakeQueueLock::lock(&mb2));
            db.publish_classic(1, true);
            db.publish_classic(0, true);
            checks!(db.is_pending());
            eqs!(mb2.rh() => (0, 1));
            // Pre-block flush before yielding on ClassicSlot.
            db.flush();
            checks!(!db.is_pending());
            eqs!(
                mb2.rh() => (2, 0),
                mb2.rang(0) => Some((fs, 1)),
                mb2.rang(1) => Some((ta, 1))
            );
            // Cross-engine switch flushes pending render FS->TA before compute ch 2.
            db.publish_classic(1, true);
            db.publish_classic(0, true);
            db.publish_classic(2, false);
            checks!(!db.is_pending());
            eqs!(
                mb2.rh() => (5, 0),
                mb2.rang(2) => Some((fs, 1)),
                mb2.rang(3) => Some((ta, 1)),
                mb2.rang(4) => Some((comp, 0))
            );
            queue::unlock_then_ring(g, &mut db);
        }
    }

    #[test]
    fn test_classic_render_tx_coalesce_and_comp_bar() {
        use queue::{
            can_coalesce_classic_render, may_defer_classic_doorbell as defer,
            resolve_classic_comp_bar, ClassicRenderSubmit, ComputeLog, ComputeMark,
            CLASSIC_RENDER_COALESCE_MAX_RING_ENTRIES as CAP,
        };
        let rc = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16);
        let mk = |fs_h: u16, ta_h: u16, new_q: bool, ta_e: u32, fs_e: u32, seq: u64| {
            ClassicRenderSubmit {
                fs_qinfo_va: 0x1000, ta_qinfo_va: 0x2000, fs_head: fs_h, ta_head: ta_h,
                fs_event_id: 0x71, ta_event_id: 0x70, new_queue: new_q,
                ta_entries: ta_e, fs_entries: fs_e, pair_id: 0, seq,
            }
        };

        // Cold 14-pass chain: pass 0 emits immediately (new_queue=true); passes 1..13 fold
        // into one FS + one TA TX SubmitRecord (4 TX records total instead of 28), with pass 13
        // enqueueing TX records inside the render-pipe lock while still deferring the doorbells.
        let mb_cold = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb_cold), FakeQueueLock::lock(&mb_cold));
            let (mut ta_h, mut fs_h) = (0u16, 0u16);
            for pass in 0..14usize {
                ta_h = (ta_h + 2) & 0xff;
                fs_h = (fs_h + 2) & 0xff;
                let next = (pass + 1 < 14).then_some(&rc);
                let d = defer(pass > 0, false, pass == 0, next, true);
                let coalesce = d && next.is_some();
                db.publish_classic_render(
                    mk(fs_h, ta_h, pass == 0, 2, 2, (pass + 1) as u64), 1, 0, coalesce, d, false,
                );
            }
            eqs!(mb_cold.tx_len.get() => 4, mb_cold.rh() => (2, 1));
            queue::unlock_then_ring(g, &mut db);
            eqs!(
                mb_cold.tx_len.get() => 4,
                mb_cold.rh() => (4, 0),
                mb_cold.tx_rec(0) => Some((1, 0x1000, 2, 0x71, true)),
                mb_cold.tx_rec(1) => Some((0, 0x2000, 2, 0x70, true)),
                mb_cold.tx_rec(2) => Some((1, 0x1000, 28, 0x71, false)),
                mb_cold.tx_rec(3) => Some((0, 0x2000, 28, 0x70, false))
            );
        }

        // Warm 14-pass chain crossing 256-entry ring wraparound: 2 TX records total, enqueued
        // on the tail pass while both doorbells remain deferred until unlock.
        let mb_warm = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb_warm), FakeQueueLock::lock(&mb_warm));
            let (mut ta_h, mut fs_h) = (250u16, 252u16);
            for pass in 0..14usize {
                ta_h = (ta_h + 3) & 0xff;
                fs_h = (fs_h + 2) & 0xff;
                let next = (pass + 1 < 14).then_some(&rc);
                let d = defer(true, false, false, next, true);
                let coalesce = d && next.is_some();
                db.publish_classic_render(
                    mk(fs_h, ta_h, false, 3, 2, (pass + 1) as u64), 1, 0, coalesce, d, false,
                );
            }
            eqs!(mb_warm.tx_len.get() => 2, mb_warm.rh() => (0, 1));
            queue::unlock_then_ring(g, &mut db);
            eqs!(
                mb_warm.tx_len.get() => 2,
                mb_warm.rh() => (2, 0),
                mb_warm.tx_rec(0) => Some((1, 0x1000, (252 + 28) & 0xff, 0x71, false)),
                mb_warm.tx_rec(1) => Some((0, 0x2000, (250 + 42) & 0xff, 0x70, false))
            );
        }

        // Ring-entry cap (<= 240) and InitBM boundaries force a clean split.
        let base = mk(10, 10, false, CAP - 2, 10, 1);
        checks!(
            can_coalesce_classic_render(&base, &mk(12, 12, false, 2, 2, 2), false),
            !can_coalesce_classic_render(&base, &mk(12, 13, false, 3, 2, 2), false),
            !can_coalesce_classic_render(&base, &mk(12, 12, false, 2, 2, 2), true),
            !can_coalesce_classic_render(&base, &mk(12, 12, true, 2, 2, 2), false)
        );

        // Two queues sharing one Classic VM render pipe: single-command busy kicks enqueue TX
        // records immediately inside `rp_guard` in strict head order while deferring doorbells;
        // and if a multi-pass batch parks after pass 5854 while a peer queue flushes pass 5855,
        // the superseded pass 5854 never emits a backwards TX SubmitRecord.
        let mb_mq = FakeMailbox::new();
        {
            let mut db_a = queue::DoorbellBatch::new(&mb_mq);
            let mut db_b = queue::DoorbellBatch::new(&mb_mq);
            // Single-command busy kicks (`coalesce_tx = false, defer_doorbell = true`):
            // TX records land immediately in monotonic order; doorbells defer past unlock.
            db_a.publish_classic_render(mk(0xe0, 0xe2, false, 2, 2, 5853), 1, 0, false, true, false);
            db_b.publish_classic_render(mk(0xe2, 0xe4, false, 2, 2, 5854), 1, 0, false, true, false);
            eqs!(
                mb_mq.tx_len.get() => 4,
                mb_mq.rh() => (0, 2),
                mb_mq.tx_rec(0) => Some((1, 0x1000, 0xe0, 0x71, false)),
                mb_mq.tx_rec(1) => Some((0, 0x2000, 0xe2, 0x70, false)),
                mb_mq.tx_rec(2) => Some((1, 0x1000, 0xe2, 0x71, false)),
                mb_mq.tx_rec(3) => Some((0, 0x2000, 0xe4, 0x70, false))
            );
            db_b.flush();
            db_a.flush();
            eqs!(mb_mq.tx_len.get() => 4, mb_mq.rh() => (4, 0));

            // Multi-pass batch race: Queue A coalesces pass 5855 (`coalesce_tx = true`), then
            // Queue B submits and flushes pass 5856 before Queue A flushes pass 5855.
            db_a.publish_classic_render(mk(0xe4, 0xe6, false, 2, 2, 5855), 1, 0, true, true, false);
            db_b.publish_classic_render(mk(0xe6, 0xe8, false, 2, 2, 5856), 1, 0, false, false, false);
            eqs!(
                mb_mq.tx_len.get() => 6,
                mb_mq.tx_rec(4) => Some((1, 0x1000, 0xe6, 0x71, false)),
                mb_mq.tx_rec(5) => Some((0, 0x2000, 0xe8, 0x70, false))
            );
            db_a.flush();
            // Stale pass 5855 must NOT append a backwards TX record, while doorbells still arm.
            eqs!(mb_mq.tx_len.get() => 6, mb_mq.rh() => (8, 0));
        }

        // Direct ClassicRenderTxMarks checks: interleaved FS-ahead/TA-behind and new_queue reset.
        let mut marks = fw::ClassicRenderTxMarks::new();
        checks!(
            marks.admit(1, 0, 0x1000, 1, true),
            marks.admit(0, 0, 0x2000, 1, true),
            marks.admit(1, 0, 0x1000, 5855, false),
            !marks.admit(1, 0, 0x1000, 5854, false),
            !marks.admit(1, 0, 0x1000, 5855, false),
            marks.admit(0, 0, 0x2000, 5854, false),
            marks.admit(0, 0, 0x2000, 5855, false),
            !marks.admit(0, 0, 0x2000, 5854, false),
            marks.admit(1, 0, 0x1000, 1, true),
            marks.admit(0, 0, 0x2000, 1, true)
        );

        // comp_log exact comp_bar resolution, retired skip, and aged-out fallback.
        let mut log = ok!(ComputeLog::new());
        let pipe = Some((0x5000u64, 0x0500u32, 15u32));
        for seq in 1..=5u64 {
            log.note(ComputeMark { seq, kick: seq, stamp: seq * 0x100, ch: 0 });
        }
        eqs!(
            resolve_classic_comp_bar(&log, 3, true, pipe, 1) => Some((0x5000, 0x0300, 15, 3)),
            resolve_classic_comp_bar(&log, 2, true, pipe, 2) => None,
            resolve_classic_comp_bar(&log, 3, false, pipe, 0) => None
        );
        // Age out seq 1..5 past COMPUTE_LOG (128): older target falls back to pipe.last_target.
        for seq in 6..=140u64 {
            log.note(ComputeMark { seq, kick: seq, stamp: seq * 0x100, ch: 0 });
        }
        eqs!(
            resolve_classic_comp_bar(&log, 2, true, Some((0x5000, 0x8c00, 15)), 100)
                => Some((0x5000, 0x8c00, 15, u64::MAX)),
            resolve_classic_comp_bar(&log, 135, true, Some((0x5000, 0x8c00, 15)), 100)
                => Some((0x5000, 135 * 0x100, 15, 135))
        );
    }

    #[test]
    fn test_classic_compute_tx_coalesce() {
        use queue::{
            can_coalesce_classic_compute, may_defer_classic_doorbell as defer,
            ClassicComputeSubmit, CLASSIC_COMPUTE_COALESCE_MAX_RING_ENTRIES as CAP,
        };
        let cc = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        let mk = |head: u16, new_q: bool, entries: u32| ClassicComputeSubmit {
            qinfo_va: 0x3000, head, event_id: 0x42, new_queue: new_q, entries,
            pipe_id: 0, seq: 1,
        };

        let mb = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            let mut h = 250u16;
            for i in 0..16usize {
                h = (h + 1) & 0xff;
                let next = (i + 1 < 16).then_some(&cc);
                let d = defer(true, true, false, next, true);
                let coalesce = d && next.is_some();
                db.publish_classic_compute(mk(h, false, 1), 2, coalesce, d);
            }
            eqs!(mb.tx_len.get() => 1, mb.rh() => (0, 1));
            queue::unlock_then_ring(g, &mut db);
            eqs!(
                mb.tx_len.get() => 1,
                mb.rh() => (1, 0),
                mb.tx_rec(0) => Some((2, 0x3000, (250 + 16) & 0xff, 0x42, false))
            );
        }

        let base = mk(10, false, CAP - 1);
        checks!(
            can_coalesce_classic_compute(&base, &mk(11, false, 1)),
            !can_coalesce_classic_compute(&base, &mk(12, false, 2)),
            !can_coalesce_classic_compute(&base, &mk(11, true, 1))
        );
    }

    fn fw_va(o: u64) -> u64 { 0xffff_fc20_0000_0000 | o }

    fn mesa_ray_query(layout: u64, pool: u64) -> uapi::drm_aurora_ray_query {
        uapi::drm_aurora_ray_query {
            scs_layout: layout, auxiliary: 0, pad: 0, intersection_pool: pool,
            intersection_pool_bytes: 0x4000, intersection_first: 1, intersection_count: 112,
            intersection_default_program: 0x100_1002_0000,
            intersection_default_control: 0x160_0000_0000,
        }
    }

    fn rt_reg(regs: &[(u32, u64)], r: u32) -> Option<u64> {
        regs.iter().find(|&&(x, _)| x == r).map(|&(_, v)| v)
    }

    fn check_rt_regs(regs: &[(u32, u64)], want: &[(u32, u64)]) {
        for &(r, v) in want { eqs!(rt_reg(regs, r) => Some(v)); }
    }

    fn check_rt_tbl(regs: &[(u32, u64)], keys: [u32; 6], vals: [u64; 6]) {
        for (r, w) in keys.into_iter().zip(vals) { eqs!(rt_reg(regs, r) => Some(w)); }
    }

    fn desc_regs_at(b: &[u8], start: usize, cnt_off: usize) -> KVec<(u32, u64)> {
        descriptor_regs(b, start, usize::from(rd16(b, cnt_off)))
    }

    #[test]
    fn test_rt_gen1_scratch_matches_stock() {
        for (layout, pages, size, window, stack) in [
            (0x0028_0000_6000_0070u64, 791u16, 0x40317u64, 0x160_0000u64, 0x70u64),
            (0x0058_0000_6001_0070, 827, 0x4033b, 0x160_0000, 0x70),
            (0x0130_0000_6001_0070, 989, 0x403dd, 0x160_0000, 0x70),
            ((1 << 32) | (1 << 24) | 8, 90, 0x1005a, 0x101_0000, 8),
        ] {
            let s = ok!(rt::Gen1Scratch::new(layout));
            checks!(s.enabled());
            eqs!(s.pages() => pages, s.size_word() => size, s.window_word() => window,
                 s.stack_word() => stack, s.tail_word(rt::G17P_TAIL) => 8);
        }
        let n = ok!(rt::Gen1Scratch::new(0x6000_0070));
        checks!(!n.enabled(), rt::Gen1Scratch::new(0xffff_ffff_ffff_ffff).is_err());
        eqs!(n.size_word() => 0, n.window_word() => 0xff_0000,
             n.stack_word() => 8, n.tail_word(8) => 0);
    }

    #[test]
    fn test_rt_g17p_compute_blocks_match_stock() {
        for (cores, pages, want) in [
            (5, 0, Ok(21)), (16, 0, Ok(48)), (20, 791, Ok(60 + 63)), (5, 791, Ok(21 + 16)),
            (400, 0, Err(E2BIG)), (0, 0, Err(EINVAL)), (5, 989, Ok(41)), (6, 989, Ok(45)),
        ] { assert_eq!(rt::g17p_compute_blocks(cores, pages), want); }
    }

    #[test]
    fn test_rt_tables_and_ray_rules() {
        let q = mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000);
        let (c, none) = (ok!(rt::ComputeRay::new(&q, rt::Tier::G17p)), rt::ComputeRay::default());
        checks!(c.traces() && c.scratch(), !none.traces() && none.tables.gen1_words() == [0; 6]);
        eqs!(
            c.tables.gen1_words() => [
                0x10_0040_0080, 0xc000_3800, 0x6f_0000_0000,
                0x3feff, 0x100_1002_0000, 0x160_0000_0000,
            ],
            rt::ComputeRay::new(&q, rt::Tier::None).err() => Some(EOPNOTSUPP),
        );
        let edits: [&dyn Fn(&mut uapi::drm_aurora_ray_query); 8] = [
            &|b| b.intersection_pool += 0x1000, &|b| b.intersection_count = 0,
            &|b| b.intersection_count = 128, &|b| b.intersection_default_control = 0,
            &|b| b.pad = 1, &|b| b.auxiliary = 8, &|b| b.auxiliary = 4,
            &|b| { b.intersection_pool = 0; b.intersection_pool_bytes = 0; },
        ];
        for edit in edits {
            let mut b = q; edit(&mut b);
            assert_eq!(rt::ComputeRay::new(&b, rt::Tier::G17p).err(), Some(EINVAL));
        }
        let (mut aux, mut lone, zero) = (q, q, uapi::drm_aurora_ray_query::default());
        aux.auxiliary = 32; lone.scs_layout = 0;
        for tier in [rt::Tier::G17p, rt::Tier::Classic] {
            let stage = ok!(rt::StageRay::new(&q, tier));
            checks!(stage.enabled(), rt::StageRay::new(&aux, tier).is_ok(),
                    !ok!(rt::StageRay::new(&zero, tier)).enabled());
            eqs!(stage.pool_pages => 0,
                 rt::StageRay::new(&lone, tier).err() => Some(EINVAL));
        }
    }

    #[test]
    fn test_g17p_compute_ray_words_and_kick() {
        let mut d = [0u8; 0x1000];
        let mut args = cmd::SksmComputeArgs {
            preempt_gva: 0x70_0410_0000, operand_gva: 0x70_0412_0000, usage_gva: 0x70_0411_0000,
            free_list_slot: 1, qid: 1, num_clusters: 1, ..compute_args()
        };
        cmd::encode_sksm_compute_g17p(&mut d, &args);
        let plain = desc_regs_at(&d, 0x40, 0x748);
        eqs!(compute_checkpoints(&d) => [39, 40, 40, 41], plain.len() => 41);
        checks!(plain.iter().all(|&(r, _)| r != 0x017d9));
        args.ray = ok!(rt::ComputeRay::new(
            &mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000), rt::Tier::G17p));
        cmd::encode_sksm_compute_g17p(&mut d, &args);
        let rq = desc_regs_at(&d, 0x40, 0x748);
        eqs!(compute_checkpoints(&d) => [40, 41, 41, 42], rq.len() => 42,
             rq.first().copied() => Some((0x017d9, 1)));
        check_rt_regs(&rq, &[
            (0x1a089, 0x10_0040_0080), (0x1a091, 0xc000_3800), (0x1a059, 0x6f_0000_0000),
            (0x1a061, 0x3feff), (0x1a0b9, 0x100_1002_0000), (0x1a0c1, 0x160_0000_0000),
            (0x101d1, 0x403dd), (0x0d479, 8), (0x1a0e9, 0x70), (0x1a141, 0),
            (0x107a1, 0x160_0000),
        ]);
        let mut aux_args = args;
        aux_args.ray.auxiliary = 0x1234_5678;
        cmd::encode_sksm_compute_g17p(&mut d, &aux_args);
        assert_eq!(rt_reg(&desc_regs_at(&d, 0x40, 0x748), 0x0d479), Some(0x1234_5678));
        checks!(rq.iter().skip(1).zip(plain.iter()).all(|(&(a, _), &(b, _))| a == b));
        let mut ke = [0u8; 0x200];
        for scs in [false, true] {
            cmd::encode_sksm_kick_entry(
                &mut ke, 33, 2, 1, 0, true, &[], fw_va(0x10_0000), 0x70_0404_0000,
                fw_va(0x20_0000), 32, 6, false, false, false, scs,
            );
            let s = u64::from(scs);
            eqs!(rd64(&ke, 0) >> 61 & 1 => s, rd64(&ke, 0x150) >> 43 => 39 + s);
        }
    }

    #[test]
    fn test_rt_gen2_scratch_matches_stock() {
        for (layout, pages, size, window, stack, driver) in [
            (0x0080_0000_2801_00e8u64, 0x2d8u16, 0x302d8u64, 0x128_0000u64, 0xe8u64, 0x12d_4000u64),
            ((1 << 32) | (1 << 24) | 8, 0x6a, 0x1006a, 0x101_0000, 8, 0x6_8800),
            (0x0102_0008, 0x6a, 0x1006a, 0x101_0000, 8, 0x306_8800),
            (0x0130_0000_6001_0070, 0x3f3, 0x403f3, 0x160_0000, 0x70, 0x13e_c000),
            (0x6000_0070, 0x309, 0x40309, 0x160_0000, 0x70, 0x30_8000),
            (0x0001_0101_0400, 0xaa, 0x100aa, 0x101_0000, 0x400, 0x10a_8000),
        ] {
            let s = ok!(rt::Gen2Scratch::new(layout));
            checks!(s.enabled());
            eqs!(s.pages() => pages, s.size_word() => size, s.window_word() => window,
                 s.stack_word() => stack, s.driver_word() => driver);
        }
        let n = ok!(rt::Gen2Scratch::new(0x0001_0000_00ff_ffff));
        checks!(!n.enabled());
        eqs!(n.pages() => 0, n.size_word() => 0, n.window_word() => 0xff_0000,
             n.stack_word() => 8, n.driver_word() => 0,
             rt::Gen2Scratch::new(0x0100_ffff).err() => Some(EINVAL),
             rt::Gen2Scratch::new(0xffff_ff00_0000).err() => Some(EINVAL));
    }

    #[test]
    fn test_rt_m5_compute_ray_rules() {
        let mut q = mesa_ray_query(0x0080_0000_2801_00e8, 0x10_0040_0000);
        q.auxiliary = 16;
        let c = ok!(rt::ComputeRay::new(&q, rt::Tier::M5));
        checks!(c.traces() && c.scratch() && !c.gen1.enabled());
        eqs!((c.gen2.pages(), c.auxiliary) => (0x2d8, 16),
             c.tables.m5_words() => [
                 0x8_0010_0040_0080, 0xc000_3800, 0x10_0040_0000,
                 1, 0x100_1002_0000, 0x160_0000_0000,
             ]);
        let edit = |f: &dyn Fn(&mut uapi::drm_aurora_ray_query)| {
            let mut b = q; f(&mut b); rt::ComputeRay::new(&b, rt::Tier::M5)
        };
        checks!(edit(&|b| b.auxiliary = 0x1000).is_ok());
        eqs!(edit(&|b| b.pad = 1).err() => Some(EINVAL),
             edit(&|b| b.scs_layout = 0x0100_ffff).err() => Some(EINVAL),
             edit(&|b| b.scs_layout = 0).err() => Some(EINVAL),
             edit(&|b| b.intersection_count = 0).err() => Some(EINVAL));
        let tables = ok!(edit(&|b| { b.scs_layout = 0; b.auxiliary = 0; }));
        let lone = ok!(edit(&|b| {
            b.intersection_pool = 0; b.intersection_pool_bytes = 0; b.intersection_first = 0;
            b.intersection_count = 0; b.intersection_default_program = 0;
            b.intersection_default_control = 0;
        }));
        checks!(tables.traces() && !tables.scratch(), lone.scratch() && !lone.tables.enabled());
        assert_eq!(lone.tables.m5_words(), [0; 6]);
        let mut tiers = [0; 2];
        for s in crate::chip::CHIPS.iter().filter(|s| s.is_m5_family()) {
            let gen1 = s.is_g17p_silicon();
            let want = if gen1 { rt::Tier::Gen1Resources } else { rt::Tier::M5 };
            eqs!(ring::rt_tier(s) => want, ring::render_ray(s) => gen1);
            tiers[usize::from(gen1)] += 1;
        }
        assert_eq!(tiers, [6, 1]);
    }

    #[test]
    fn test_m5_compute_ray_words_and_kick() {
        let mut d = [0u8; 0x1000];
        let mut q = mesa_ray_query(0x0080_0000_2801_00e8, 0x10_0040_0000);
        q.auxiliary = 16;
        let ray = ok!(rt::ComputeRay::new(&q, rt::Tier::M5));
        for matrix_ops in [false, true] {
            let m = u16::from(matrix_ops);
            let mut args = cmd::SksmComputeArgs { matrix_ops, ..compute_args() };
            cmd::encode_sksm_compute_m5(&mut d, &args);
            let plain = desc_regs_at(&d, 0x40, 0x748);
            assert_eq!(compute_checkpoints(&d), [37 + 2 * m, 39 + 2 * m, 39 + 2 * m, 40 + 2 * m]);
            check_rt_regs(&plain, &[
                (0x1a089, 0), (0x101d1, 0), (0x0d479, 0), (0x1a0e9, 8), (0x1a141, 0),
                (0x107a1, 0xff_0000 | (u64::from(m) << 25)),
            ]);
            checks!(plain.iter().all(|&(r, _)| r != 0x17e1 && r != 0x17d9));
            args.ray = ray;
            cmd::encode_sksm_compute_m5(&mut d, &args);
            let rq = desc_regs_at(&d, 0x40, 0x748);
            let at = |r: u32| rq.iter().position(|&(x, _)| x == r);
            let last = ok!(at(0x10099));
            eqs!(compute_checkpoints(&d) => [39 + 2 * m, 41 + 2 * m, 41 + 2 * m, 42 + 2 * m],
                 rq.len() => plain.len() + 2, rq.first().copied() => Some((0x17e1, 1)),
                 at(0x17d9) => Some(last - 1 - usize::from(matrix_ops)));
            if matrix_ops {
                eqs!(rq.get(1).copied() => Some((0x17f1, 1)), at(0x17e9) => Some(last - 1));
            }
            check_rt_regs(&rq, &[
                (0x17d9, 1), (0x1a089, 0x8_0010_0040_0080), (0x1a091, 0xc000_3800),
                (0x1a059, 0x10_0040_0000), (0x1a061, 1), (0x1a0b9, 0x100_1002_0000),
                (0x1a0c1, 0x160_0000_0000), (0x101d1, 0x302d8), (0x0d479, 16), (0x1a0e9, 0xe8),
                (0x1a141, 0x12d_4000), (0x107a1, 0x128_0000 | (u64::from(m) << 25)),
            ]);
            let mut rest = rq.iter().filter(|&&(r, _)| r != 0x17e1 && r != 0x17d9);
            checks!(plain.iter().all(|&(a, _)| rest.next().map(|&(b, _)| b) == Some(a)));
            let mut ke = [0u8; 0x200];
            for scs in [false, true] {
                cmd::encode_sksm_kick_entry(
                    &mut ke, 32, 2, 1, 0, true, &[], fw_va(0x10_0000), 0x70_0404_0000,
                    fw_va(0x20_0000), 32, 6, true, false, matrix_ops, scs,
                );
                let (h, s, mu) = (rd64(&ke, 0), u64::from(scs), u64::from(matrix_ops));
                eqs!(h >> 61 & 1 => s, h >> 63 => mu, rd64(&ke, 0x150) >> 43 => 37 + 2 * (s + mu));
            }
        }
    }

    #[test]
    fn test_m5_compute_scs_plan_matches_stock() {
        let policy = ok!(j714s_policy());
        let p16 = ok!(resources::M5Policy::new(&chip::M5_J714, &[0xff, 0xff], 10));
        let mesa = ok!(rt::Gen2Scratch::new(0x0080_0000_2801_00e8)).pages();
        let fix = ok!(rt::Gen2Scratch::new((1 << 32) | (1 << 24) | 8)).pages();
        let (p0, p1) = ([0, 0, 0, 0, 0, 64], [2048, 0, 0, 0, 0, 1024]);
        let p2 = [0, 0, 0, 0, 32768, 1024];
        #[allow(clippy::type_complexity)]
        let cases: [(bool, [u32; 6], u8, u16, u32, u64, u64, usize, u64, u32); 16] = [
            (false, p0, 2, 0, 0, 0x180_0000, 0x380_0000, 14, 0x54b, 0xf5),
            (false, p0, 2, mesa, 0, 0x540_0000, 0x740_0000, 29, 0x54b, 0xf5),
            (false, p0, 2, mesa, 16, 0x540_0000, 0x740_0000, 29, 0x54b, 0xf5),
            (false, p0, 2, fix, 300, 0x3c0_0000, 0x580_0000, 22, 0x54b, 0xf5),
            (false, p0, 0, mesa, 16, 0x5c0_0000, 0x7c0_0000, 31, 0x54b, 0xa3),
            (false, p0, 0, fix, 300, 0x440_0000, 0x600_0000, 24, 0x54b, 0xa3),
            (false, p1, 2, mesa, 0, 0x840_0000, 0xec0_0000, 59, 0x94b, 0x200),
            (false, p1, 2, mesa, 16, 0x880_0000, 0xec0_0000, 59, 0x94b, 0x200),
            (false, p1, 0, mesa, 16, 0x900_0000, 0xf40_0000, 61, 0x94b, 0x200),
            (false, p1, 2, fix, 300, 0x6c0_0000, 0xd00_0000, 52, 0x94b, 0x200),
            (false, p2, 2, mesa, 16, 0x5c0_0000, 0x740_0000, 29, 0x40054b, 0x102),
            (true, p0, 2, mesa, 16, 0x440_0000, 0x5c0_0000, 23, 0x54b, 0xf5),
            (true, p1, 0, mesa, 16, 0x740_0000, 0xc40_0000, 49, 0x94b, 0x200),
            (true, p2, 2, mesa, 0, 0x4c0_0000, 0x5c0_0000, 23, 0x40054b, 0x102),
            (true, p2, 2, mesa, 16, 0x4c0_0000, 0x600_0000, 24, 0x40054b, 0x102),
            (true, p2, 0, mesa, 16, 0x540_0000, 0x640_0000, 25, 0x40054b, 0xac),
        ];
        for (small, p, prio, pages, aux, min_b, ideal, blks, flags, press) in cases {
            let pol = if small { &p16 } else { &policy };
            let mut demand = pol.demand();
            ok!(demand.include_compute(resources::ComputeStorage {
                primary_bytes: p[0], secondary_bytes: p[1], linked_bytes: p[2],
                minimum_primary_bytes: p[3], threadgroup_bytes: p[4], threads: p[5],
            }));
            let pl = ok!(pol.plan(&demand, prio, pages, aux));
            eqs!(pl.minimum_bytes => min_b, pl.ideal_bytes => ideal, pl.geometry.blocks => blks,
                 pl.resource_control() => flags, pl.pressure => press);
        }
    }

    #[test]
    fn test_graph_release_spares_traversal() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{graph_release as gr, GraphRelease as GR};
        eqs!(gr(true, false, false, false, false, false, true) => GR::Quarantine { kill: false },
             gr(true, false, false, false, false, true, true) => GR::Quarantine { kill: true },
             gr(true, false, true, false, false, false, true) => GR::Release);
        let slot = stamp_slot!(32);
        let (f, s) = ok!(slot.push(true));
        slot.set_ray(s, true, true);
        checks!(slot.traversal_running());
        slot.time_out_all(ETIMEDOUT);
        checks!(shim::fence_is_signaled(f.raw()), slot.traversal_running());
        eqs!(slot.in_flight() => 0, slot.retire_hardirq(s, 1) => 0);
        checks!(!slot.traversal_running());
        let (_g, s2) = ok!(slot.push(true));
        slot.set_ray(s2, true, true);
        slot.time_out_all(ETIMEDOUT);
        checks!(slot.traversal_running());
        slot.end_held_traversal();
        checks!(!slot.traversal_running());
        let (_h, s3) = ok!(slot.push(true));
        slot.set_ray(s3, true, false);
        slot.time_out_all(ETIMEDOUT);
        checks!(!slot.traversal_running());
    }

    #[test]
    fn test_sksm_long_job_execution_renewals() {
        use fw::{sksm_head_watch, sksm_renewal, HeadWatch, Renewal};
        let (mut h, mut short) = (HeadWatch::default(), HeadWatch::default());
        for at in [2000, 4000, 6000, 8000] {
            assert_eq!(sksm_renewal(&mut h, at, 2000, true, false, None), Some(Renewal::Execution));
        }
        eqs!(h.execution => 4, sksm_renewal(&mut h, 10_000, 2000, true, false, None) => None,
             sksm_renewal(&mut h, 10_000, 2000, true, true, None) => Some(Renewal::Shared),
             sksm_renewal(&mut short, 2000, 2000, false, false, None) => None,
             sksm_head_watch(5, Some(h.account()), 2_000_000_000).execution => 4);
    }

    #[test]
    fn test_rt_g17p_render_blocks_match_stock() {
        for (c, cl) in [(5, 1), (6, 1), (8, 1), (10, 1), (16, 2), (20, 2)] {
            assert_eq!(rt::g17p_render_blocks(c, cl, [0, 0], 1), Ok(44));
        }
        for (c, cl, scs, d, want) in [
            (32, 4, [0, 0], 1, Ok(96)), (40, 4, [0, 0], 1, Ok(120)), (8, 4, [0, 0], 1, Ok(44)),
            (64, 8, [0, 0], 2, Ok(192)), (80, 8, [0, 0], 2, Ok(240)),
            (20, 2, [64, 64], 1, Ok(44 + 12)), (32, 4, [64, 64], 1, Ok(96 + 19)),
            (40, 4, [64, 64], 1, Ok(120 + 23)), (0, 4, [0, 0], 1, Err(EINVAL)),
            (32, 0, [0, 0], 1, Err(EINVAL)), (400, 4, [0, 0], 1, Err(E2BIG)),
            (5, 1, [989, 989], 1, Ok(84)), (6, 1, [989, 989], 1, Ok(91)),
        ] { assert_eq!(rt::g17p_render_blocks(c, cl, scs, d), want); }
    }

    #[test]
    fn test_render_scs_reservation() {
        let layout = 0x0130_0000_6001_0070;
        let a18 = ok!(chip::CHIPS.iter().find(|c| c.chip_id == 0x8140));
        let m5 = ok!(chip::CHIPS.iter().find(|c| c.chip_id == 0x6050));
        eqs!(queue::render_scs_pages(a18, 5, 1, [layout, 0]) => Ok([989, 0]),
             queue::render_scs_pages(m5, 20, 2, [0, 0]) => Ok([0, 0]),
             queue::render_scs_pages(m5, 20, 2, [layout, layout]).err() => Some(EOPNOTSUPP),
             queue::render_scs_pages(j700_27_2(), 5, 1, [0, 0]) => Ok([0, 0]),
             queue::render_scs_pages(j700_27_2(), 5, 1, [layout, 0]).err() => Some(EOPNOTSUPP),
             queue::render_scs_pages(a18, 5, 1, [0xffff_ffff_ffff_ffff, 0]).err() => Some(EINVAL));
    }

    #[test]
    fn test_g17p_pool_window() {
        use target::{VaArena, G17P_POOL_MAX_BYTES, G17P_POOL_WINDOW};
        let [lo, hi] = G17P_POOL_WINDOW;
        let bytes = |blocks| queue::SksmPoolLayout::g17p_with_blocks(true, 0, blocks).total as u64;
        let (pool, pg) = (bytes(91), chip::PAGE_SIZE as u64);
        eqs!((lo.start, lo.end) => (0x70_4400_0000, 0x70_6000_0000),
             (hi.start, hi.end) => (0x70_e000_0000, 0x71_0000_0000),
             pool => 0x21_0000 + 91 * 0x10_0000);
        checks!(lo.start >= 0x70_4400_0000 && lo.end <= 0x70_6000_0000,
                hi.start >= 0x70_e000_0000 && hi.end <= 0x71_0000_0000);
        let (mut a, mut b) = (VaArena::new(lo.start, lo.end), VaArena::new(hi.start, hi.end));
        for i in 0..4 { assert_eq!(a.try_alloc(pool, pg), Ok(Some(lo.start + i * pool))); }
        assert_eq!(a.try_alloc(pool, pg), Ok(None));
        checks!(a.contains(lo.start + pool) && !a.contains(lo.end),
                bytes(509) <= G17P_POOL_MAX_BYTES && bytes(510) > G17P_POOL_MAX_BYTES);
        a.free(lo.start + pool);
        let a18 = ok!(chip::CHIPS.iter().find(|c| c.chip_id == 0x8140));
        eqs!(a.try_alloc(pool, pg) => Ok(Some(lo.start + pool)), a.alloc(pool, pg) => Err(ENOMEM),
             queue::g17p_pool_fits(509) => Ok(()), queue::g17p_pool_fits(510) => Err(E2BIG),
             queue::g17p_pool_fits(rt::G17P_MAX_BLOCKS) => Err(E2BIG),
             b.try_alloc(bytes(509), pg) => Ok(Some(hi.start)),
             queue::render_scs_pages(a18, 6, 1, [0x0130_0000_6001_0070; 2]) => Ok([989, 989]));
    }

    #[test]
    fn test_rt_classic_seeds_match_stock() {
        use rt::classic::*;
        let a = Seeds { needed: 52 * 512, pool: 87 * 512 };
        let b = Seeds { needed: 90 * 512, pool: 0 };
        eqs!(MAX_SCS_SEEDS => 126 * 512, window_bytes(MAX_SCS_SEEDS) => POOL_WINDOW,
             freelist_records(BASE_SEEDS) => 16384, freelist_records(BASE_SEEDS + 512) => 0x80000,
             freelist_bytes(BASE_SEEDS) => 0x2_0000, freelist_bytes(BASE_SEEDS + 512) => 0x40_0000,
             (row_words(BASE_SEEDS), row_words(95 * 512)) => (128, 760),
             required_seeds(20, &[989, 989]) => Ok(95 * 512), 95 * 512 * SEED_BYTES => 190 << 20,
             required_seeds(18, &[989]) => Ok(52 * 512), pool_seeds(18, [989, 0]) => Ok(87 * 512),
             pool_seeds(10, [989, 0]) => Ok(56 * 512), Seeds::compute(18, 989) => Ok(a),
             Seeds::compute(18, 0) => Ok(Seeds::default()),
             required_seeds(20, &[]) => Ok(BASE_SEEDS), required_seeds(20, &[0]) => Ok(BASE_SEEDS),
             required_seeds(20, &[0xffff]) => Err(E2BIG), Seeds::compute(20, 0xffff) => Err(E2BIG),
             required_seeds(0, &[1]) => Err(EINVAL), pool_seeds(20, [1400, 0]) => Ok(72 * 512),
             Seeds::default().fold(a).fold(b) => Seeds { needed: 90 * 512, pool: 90 * 512 });
    }

    #[test]
    fn test_classic_scs_units() {
        let seeds = 95 * 512;
        let r = vm::classic_scs_ranges(0, seeds);
        let r1 = vm::classic_scs_ranges(1, rt::classic::MAX_SCS_SEEDS);
        let (pool, q) = (r[0].0, |l, i| vm::classic_uma_qword(l, i, r[0].0, seeds));
        eqs!(r[0] => (0x70_6000_0000, 190 << 20), r[1] => (0x70_6000_0000 + (190 << 20), 0x40_0000),
             r[2] => (0x70_b802_0000, 0x4000), r[3] => (0x70_b803_0000, 0x4000),
             r[4] => (0x70_b808_0000, 0x4_0000), r[5] => (0x70_b804_0000, 0x4000),
             (r1[0].0, r1[2].0) => (0x70_7000_0000, 0x70_bc02_0000),
             r1[1].0 + r1[1].1 => 0x70_8000_0000,
             (q(false, 0), q(false, 1)) => (pool, pool + 0x1000),
             q(false, seeds as usize - 1) => pool + (u64::from(seeds) - 1) * 0x1000,
             q(false, seeds as usize) => 0, (q(true, 0), q(true, 1)) => ((1 << 61) | pool, 0),
             q(true, 8 * 94) => (1 << 61) | (pool + 94 * 0x20_0000), q(true, 8 * 95) => 0);
        for i in [0, 8191, 8192, 8, 15 * 8, 16 * 8] {
            let l = i % 8 == 0 && i < 16 * 8;
            eqs!(vm::classic_uma_seed_qword(l, i, pool) => vm::classic_uma_qword(l, i, pool, 8192));
        }
        let mut d = [0xffu8; 0xa0];
        vm::encode_classic_compute_uma_manager(
            &mut d, fw_va(0x40_0000), 2, r[1].0, r[2].0, fw_va(0x40_0100), seeds,
            rt::classic::freelist_records(seeds),
        );
        check_words!(rd64, &d; 0x00 => fw_va(0x40_0000), 0x14 => r[1].0,
                     0x30 => r[2].0, 0x4c => fw_va(0x40_0100), 0x54 => 0);
        check_words!(rd32, &d; 0x08 => 2, 0x10 => 2, 0x1c => 0x80000, 0x24 => seeds, 0x2c => seeds,
                     0x40 => 4, 0x48 => 760, 0x5c => 1, 0x84 => 1, 0x94 => 2);
    }

    #[test]
    fn test_classic_compute_ray_words() {
        let mut buf = kbuf!(0x1000);
        let base = cmd::ComputeEncodeParams {
            desc_low_va: 0x70_0000_0000, desc_fw_va: fw_va(0x10_0000), cdm_base_va: 0x10_0000_4000,
            cdm_end_va: 0x10_0000_8000, usc_exec_base: 0x10_0000_0000, preempt_va: fw_va(0x20_0000),
            stamp_va: fw_va(0x30_0000), context_id: 5, stamp_val: 0x100, event_slot: 15,
            uma_slot: 1, ..Default::default()
        };
        cmd::encode_classic_compute(&mut buf, None, &base);
        let plain = desc_regs_at(&buf, 0x20, 0x728);
        eqs!(plain.len() => 25, ok!(plain.first()).0 => 0x1a510,
             rt_reg(&plain, 0x017d9) => None, *ok!(buf.get(0x940)) => 0);
        check_rt_regs(&plain, &[
            (0x1a089, 0), (0x101d1, 0), (0x0d479, 0), (0x1a0e9, 8), (0x107a1, 0xff_0000),
        ]);
        let q = mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000);
        let ray = ok!(rt::ComputeRay::new(&q, rt::Tier::Classic));
        cmd::encode_classic_compute(&mut buf, None, &cmd::ComputeEncodeParams { ray, ..base });
        let (v, tables) = (desc_regs_at(&buf, 0x20, 0x728), ray.tables.gen1_words());
        check_rt_tbl(&v, [0x1a089, 0x1a091, 0x1a059, 0x1a061, 0x1a0b9, 0x1a0c1], tables);
        check_rt_regs(&v, &[
            (0x101d1, 0x403dd), (0x0d479, 0x2c), (0x1a0e9, 0x70), (0x107a1, 0x160_0000),
        ]);
        eqs!(v.len() => 27, *ok!(v.first()) => (0x017e1, 1), *ok!(v.last()) => (0x017d9, 1),
             ok!(v.get(25)).0 => 0x10071, tables[0] => 0x10_0040_0080, *ok!(buf.get(0x940)) => 1);
        let (mut t, mut aux) = (q, q);
        t.scs_layout = 0; aux.auxiliary = 8;
        let pt = cmd::ComputeEncodeParams {
            ray: ok!(rt::ComputeRay::new(&t, rt::Tier::Classic)), ..base
        };
        cmd::encode_classic_compute(&mut buf, None, &pt);
        let v = desc_regs_at(&buf, 0x20, 0x728);
        eqs!((v.len(), ok!(v.first()).0) => (25, 0x1a510), *ok!(buf.get(0x940)) => 0,
             rt_reg(&v, 0x1a089) => Some(0x10_0040_0080), rt_reg(&v, 0x0d479) => Some(0),
             rt::ComputeRay::new(&aux, rt::Tier::Classic).err() => Some(EINVAL));
        for s in crate::chip::CHIPS.iter().filter(|s| s.is_classic()) {
            assert_eq!(ring::rt_tier(s), rt::Tier::Classic);
        }
    }

    #[test]
    fn test_classic_16k_target() {
        let mut pkt = ring::DecodedCmd::zeroed().render;
        pkt.width_px = 16384;
        pkt.height_px = 16384;
        pkt.samples = 1;
        for (layers, uw, uh, clusters, entries) in [
            (1, 32, 32, 1, 0x4_0000),
            (1, 32, 16, 1, 0x8_0000),
            (1, 16, 16, 1, 0x10_0000),
            (2, 32, 32, 1, 0x8_0000),
            (1, 32, 32, 2, 0x4_0000),
        ] {
            pkt.layers = layers;
            pkt.utile_width_px = uw;
            pkt.utile_height_px = uh;
            let geo = cmd::ClassicGeometry::new(&pkt, 0, clusters, 16);
            eqs!(geo.tilemap_bytes => entries * 5,
                geo.tpc_bytes => entries * 8 * u64::from(clusters));
            let mut limit = None;
            let result = queue::check_classic_target(&geo, |b| limit = Some((b.need, b.avail)));
            if entries > 0x4_0000 {
                eqs!(result => Err(E2BIG), limit => Some((geo.tilemap_bytes, 0x14_0000)));
            } else if clusters > 1 {
                eqs!(result => Err(E2BIG), limit => Some((geo.tpc_bytes, 0x20_0000)));
            } else {
                eqs!(result => Ok(()), limit => None);
            }
        }
    }

    #[test]
    fn test_classic_g15s_vertex_clustering() {
        let mut pkt = ring::DecodedCmd::zeroed().render;
        pkt.width_px = 1920;
        pkt.height_px = 1080;
        pkt.layers = 1;
        pkt.samples = 1;
        pkt.utile_width_px = 32;
        pkt.utile_height_px = 32;
        let geo = cmd::ClassicGeometry::new(&pkt, 0x70_2001_0000, 2, 15);
        assert!(cmd::classic_cluster_eligible(&pkt, &geo, true, 2, 1));
        assert!(cmd::classic_cluster_eligible(&pkt, &geo, true, 4, 1));
        assert!(cmd::classic_cluster_eligible(&pkt, &geo, true, 8, 1));
        assert!(!cmd::classic_cluster_eligible(&pkt, &geo, true, 2, 0));
        assert!(!cmd::classic_cluster_eligible(&pkt, &geo, true, 1, 1));
        assert!(!cmd::classic_cluster_eligible(&pkt, &geo, false, 2, 1));

        let mut pkt_16 = pkt;
        pkt_16.utile_width_px = 16;
        let geo_16 = cmd::ClassicGeometry::new(&pkt_16, 0x70_2001_0000, 2, 15);
        assert!(!cmd::classic_cluster_eligible(&pkt_16, &geo_16, true, 2, 1));
        assert!(cmd::classic_cluster_eligible(&pkt_16, &geo_16, true, 2, 2));

        let mut pkt_msaa = pkt;
        pkt_msaa.samples = 4;
        let geo_msaa = cmd::ClassicGeometry::new(&pkt_msaa, 0x70_2001_0000, 2, 15);
        assert!(!cmd::classic_cluster_eligible(&pkt_msaa, &geo_msaa, true, 2, 2));
        assert!(cmd::classic_cluster_eligible(&pkt_msaa, &geo_msaa, true, 2, 3));

        let mut pkt_few = pkt;
        pkt_few.render_flags = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES;
        assert!(!cmd::classic_cluster_eligible(&pkt_few, &geo, true, 2, 3));

        let mut pkt_nocl = pkt;
        pkt_nocl.render_flags =
            uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_NO_VERTEX_CLUSTERING;
        assert!(!cmd::classic_cluster_eligible(&pkt_nocl, &geo, true, 2, 3));
        assert!(!cmd::classic_cluster_eligible(&pkt_nocl, &geo, true, 8, 3));

        let g15s = ok!(chip::lookup_by_id(0x6030));
        let g15c = ok!(chip::lookup_by_id(0x6031));
        let g15c_30 = ok!(chip::lookup_by_id(0x6034));
        let g15d = ok!(chip::lookup_by_id(0x6032));
        eqs!(
            g15s.classic_vertex_clustering_mode(-1) => 1,
            g15s.classic_vertex_clustering_mode(0) => 0,
            g15s.classic_vertex_clustering_mode(2) => 2,
            g15c.classic_vertex_clustering_mode(-1) => 0,
            g15c.classic_vertex_clustering_mode(1) => 1,
            g15c_30.classic_vertex_clustering_mode(-1) => 0,
            g15d.classic_vertex_clustering_mode(-1) => 0
        );
        assert!(cmd::classic_cluster_eligible(
            &pkt, &geo, true, 2, g15s.classic_vertex_clustering_mode(-1),
        ));
        assert!(!cmd::classic_cluster_eligible(
            &pkt, &geo, true, 4, g15c.classic_vertex_clustering_mode(-1),
        ));
        assert!(cmd::classic_cluster_eligible(
            &pkt, &geo, true, 4, g15c.classic_vertex_clustering_mode(1),
        ));

        let cl = ok!(cmd::ClassicClusterLayout::new_for(
            &geo,
            0x70_8000_0000,
            0x70_2006_0000,
            2,
            vm::PB_HEAP_BYTES as u64,
        )
        .ok_or(EINVAL));
        eqs!(
            cl.segment_control => 0x0020_0440,
            cl.segment_index => 4,
            cl.pb_pages => 0x3c,
            cl.m1 - cl.m4 => 0x1c00,
            vm::CLASSIC_CT_PTE => uat::PTE_GPU_SHARED_RW
        );
        assert!(cl.ct_bytes <= vm::CLASSIC_CT_BYTES as u64);
        assert!(cl.meta_bytes <= cmd::CLASSIC_CT_META_2C_BYTES as u64);
        // A 1080p pass needs 960 KiB. Four in flight must not depend on
        // one another just because they came from the same render pool.
        let mut ct = queue::ClassicTilemaps::new();
        assert_eq!(cl.ct_bytes, 0xf0000);
        for i in 0..4 {
            assert_eq!(ct.reserve(i, i, cl.ct_bytes), (i as u64 * cl.ct_bytes, None));
        }

        let cl4 = ok!(cmd::ClassicClusterLayout::new_for(
            &geo,
            0x70_8000_0000,
            0x70_2006_0000,
            4,
            vm::PB_HEAP_BYTES as u64,
        )
        .ok_or(EINVAL));
        eqs!(cl4.segment_control => 0x0028_0540, cl4.segment_index => 4, cl4.pb_pages => 0x5c);
        assert!(cl4.meta_bytes <= cmd::CLASSIC_CT_META_4C_BYTES as u64);

        let (mut w, mut q) = (kbuf!(0xca0), kbuf!(0x380));
        let (r, p) = (cmd::ClassicRenderRefs::default(), cmd::ClassicPassRefs::default());
        let none = rt::StageRay::default();
        cmd::encode_classic_ta_v26(&mut w, &mut q, true, &r, &p, &pkt, &geo, Some(&cl), 5, 0x100, &none);
        let v = desc_regs_at(&w, 0x40, 0x748);
        eqs!(
            rt_reg(&v, 0x1c041) => Some(cl.ct - cmd::COMPACT_USER_BASE),
            rt_reg(&v, 0x1c9d0) => Some(cl.ct - cmd::COMPACT_USER_BASE),
            rt_reg(&v, 0x1c948) => Some(cl.m2 - cmd::COMPACT_USER_BASE),
            rt_reg(&v, 0x1c888) => Some(cl.m3 - cmd::COMPACT_USER_BASE),
            rt_reg(&v, 0x1c890) => Some(0x0020_0440),
            rt_reg(&v, 0x1c918) => Some(4),
            rt_reg(&v, 0x16c41) => Some(cl.m4 - cmd::COMPACT_USER_BASE),
            rt_reg(&v, 0x1ca40) => Some(cl.m4 - cmd::COMPACT_USER_BASE),
            rt_reg(&v, 0x1c9a8) => Some(0x3c),
            rt_reg(&v, 0x1c920) => Some(cl.m1 - cmd::COMPACT_USER_BASE)
        );
    }

    #[test]
    fn test_classic_tilemap_reuse() {
        let mut ct = queue::ClassicTilemaps::new();
        let cap = vm::CLASSIC_CT_BYTES as u64;
        let last = vm::CLASSIC_RENDER_SLOTS - 1;
        assert_eq!(ct.reserve(last, 0, cap / 4), (0, None));
        assert_eq!(ct.reserve(0, 1, 0), (0, None));
        assert_eq!(ct.reserve(1, 2, cap / 4), (cap / 4, None));
        assert_eq!(ct.reserve(2, 3, cap / 2), (cap / 2, None));
        // Wrap, overlapping two writers but not the immediately preceding TA.
        assert_eq!(ct.reserve(3, 4, cap / 2), (0, Some(1)));
        // The older half is no longer live. A full-pool pass still needs slot 4.
        assert_eq!(ct.reserve(4, 1, cap / 2), (cap / 2, None));
        assert_eq!(ct.reserve(5, 2, cap), (0, Some(4)));
        assert_eq!(ct.reserve(6, 0, 32), (0, None));
        assert_eq!(ct.reserve(7, 1, 32), (crate::chip::PAGE_SIZE as u64, None));
    }

    #[test]
    fn test_classic_render_lazy_slots() {
        eqs!(
            vm::CLASSIC_RENDER_INITIAL_SLOTS => 4,
            vm::CLASSIC_RENDER_BASE_BYTES
                + vm::CLASSIC_RENDER_SLOTS * vm::CLASSIC_PASS_SLOT_BYTES
                => vm::CLASSIC_RENDER_POOL_BYTES
        );
        let init_bytes = vm::CLASSIC_RENDER_BASE_BYTES
            + vm::CLASSIC_RENDER_INITIAL_SLOTS * vm::CLASSIC_PASS_SLOT_BYTES;
        checks!(vm::CLASSIC_RENDER_POOL_BYTES - init_bytes >= 140 * 1024 * 1024);

        eqs!(
            vm::classic_render_target_slots(0, 0) => 4,
            vm::classic_render_target_slots(0, 1) => 4,
            vm::classic_render_target_slots(0, 4) => 4,
            vm::classic_render_target_slots(0, 5) => 8,
            vm::classic_render_target_slots(4, 4) => 4,
            vm::classic_render_target_slots(4, 5) => 8,
            vm::classic_render_target_slots(4, 9) => 16,
            vm::classic_render_target_slots(8, 16) => 16,
            vm::classic_render_target_slots(8, 17) => 32,
            vm::classic_render_target_slots(16, 33) => 48,
            vm::classic_render_target_slots(32, 64) => 48,
            vm::classic_render_target_slots(48, 1) => 48
        );

        /* Clustered tilemap tracking across a 4-slot wrap and subsequent growth jump (3 -> 4). */
        let mut ct = queue::ClassicTilemaps::new();
        let cap = vm::CLASSIC_CT_BYTES as u64;
        assert_eq!(ct.reserve(0, 0, cap / 4), (0, None));
        assert_eq!(ct.reserve(1, 1, cap / 4), (cap / 4, None));
        assert_eq!(ct.reserve(2, 2, cap / 4), (cap / 2, None));
        assert_eq!(ct.reserve(3, 3, cap / 4), (3 * (cap / 4), None));
        /* Wrap within 4 slots: slot 0 overlaps slot 1..3 only at [0, cap/4), owned by slot 0
         * itself (which stops before self-depending). */
        assert_eq!(ct.reserve(0, 4, cap / 2), (0, Some(1)));
        /* Pool grows from 4 -> 8 and jumps next_slot to 4: [cap/2, cap) overlaps slot 3 (newest
         * writer to the upper half), NOT slot 47. */
        assert_eq!(ct.reserve(4, 4, cap / 2), (cap / 2, Some(3)));
        assert_eq!(ct.reserve(5, 5, cap / 4), (0, Some(0)));
    }

    #[test]
    fn test_classic_render_ray_words() {
        let (mut w, mut q) = (kbuf!(0xca0), kbuf!(0x380));
        let (r, p, geo) = (cmd::ClassicRenderRefs::default(), cmd::ClassicPassRefs::default(),
                           cmd::ClassicGeometry::default());
        let pkt = ring::DecodedCmd::zeroed().render;
        let ray = ok!(rt::StageRay::new(
            &mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000), rt::Tier::Classic));
        let (none, tbl) = (rt::StageRay::default(), ray.tables.gen1_words());
        for g15s in [false, true] {
            let base_n = if g15s { 74 } else { 66 };
            cmd::encode_classic_ta_v26(&mut w, &mut q, g15s, &r, &p, &pkt, &geo, None, 5, 0x100, &none);
            let v = desc_regs_at(&w, 0x40, 0x748);
            eqs!(v.len() => base_n, rt_reg(&v, 0x017d9) => None, rd32(&q, 0x60) => 0);
            check_rt_regs(&v, &[(0x1a099, 0), (0x0d471, 0), (0x1a0f1, 8), (0x10799, 0xff_0000)]);
            cmd::encode_classic_ta_v26(&mut w, &mut q, g15s, &r, &p, &pkt, &geo, None, 5, 0x100, &ray);
            let v = desc_regs_at(&w, 0x40, 0x748);
            check_rt_tbl(&v, [0x1a099, 0x1a0a1, 0x1a069, 0x1a071, 0x1a0c9, 0x1a0d1], tbl);
            check_rt_regs(&v, &[
                (0x101c9, 0x403dd), (0x0d471, 0x2c), (0x1a0f1, 0x70), (0x10799, 0x160_0000),
            ]);
            eqs!(v.len() => base_n + 2, *ok!(v.first()) => (0x017e1, 1),
                 *ok!(v.last()) => (0x017d9, 1), rd32(&q, 0x60) => 1);
            cmd::encode_classic_fs_v26(&mut w, &mut q, g15s, &r, &p, &pkt, &geo, 5, 0x100, &none);
            let v = desc_regs_at(&w, 0x80, 0x788);
            eqs!(v.len() => 82, rd32(&q, 0x78) => 0);
            check_rt_regs(&v, &[(0x10791, 0xff_0200), (0x1a0f9, 8)]);
            cmd::encode_classic_fs_v26(&mut w, &mut q, g15s, &r, &p, &pkt, &geo, 5, 0x100, &ray);
            let v = desc_regs_at(&w, 0x80, 0x788);
            check_rt_tbl(&v, [0x1a0a9, 0x1a0b1, 0x1a079, 0x1a081, 0x1a0d9, 0x1a0e1], tbl);
            check_rt_regs(&v, &[
                (0x101c1, 0x403dd), (0x0d469, 0x2c), (0x1a0f9, 0x70), (0x10791, 0x160_0200),
            ]);
            eqs!(v.len() => 84, *ok!(v.first()) => (0x1739, 1), *ok!(v.get(1)) => (0x017e1, 1),
                 *ok!(v.last()) => (0x017d9, 1), rd32(&q, 0x78) => 1);
        }
    }

    /// Which segments of a split pass visit tiles without geometry on M3 and M4, for each
    /// combination of the two empty-tile flags. Nothing else in the fragment work changes with
    /// them, and `SPLIT_EMPTY_TILES` doesn't change the tiler's work.
    #[test]
    fn test_classic_render_segment_empty_tiles() {
        const EMPTY: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES;
        const SPLIT: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_SPLIT_EMPTY_TILES;
        const TILE_MODE_REG: u32 = 0x10039;
        let (r, p) = (cmd::ClassicRenderRefs::default(), cmd::ClassicPassRefs::default());
        let none = rt::StageRay::default();
        let check = |g15s: bool, layers: u16, samples: u16| {
            let (mut plain_w, mut plain_q) = (kbuf!(0xca0), kbuf!(0x380));
            let (mut plain_ta_w, mut plain_ta_q) = (kbuf!(0xca0), kbuf!(0x380));
            for (flags, unsplit, first, last) in [
                (0, false, false, false),
                (SPLIT, false, true, false),
                (EMPTY, true, true, true),
                (EMPTY | SPLIT, true, true, true),
            ] {
                let pkt = uapi::drm_aurora_pkt_render {
                    width_px: 256, height_px: 256, layers, samples, sample_size_bytes: 8,
                    utile_width_px: 32, utile_height_px: 32, render_flags: flags,
                    ..Default::default()
                };
                let geo = cmd::ClassicGeometry::new(&pkt, 0, 1, if g15s { 15 } else { 16 });
                let (mut w, mut q) = (kbuf!(0xca0, 0xa5u8), kbuf!(0x380));
                cmd::encode_classic_fs_v26(
                    &mut w, &mut q, g15s, &r, &p, &pkt, &geo, 5, 0x100, &none,
                );
                let mode = 0x280 | u64::from(layers > 1) | (u64::from(unsplit) << 16);
                let v = desc_regs_at(&w, 0x80, 0x788);
                eqs!(
                    // Pass that isn't split, and the copy the segments start from.
                    rt_reg(&v, TILE_MODE_REG) => Some(mode), rd64(&w, 0x9d8) => mode,
                    // First and last segment. The word before them is left at zero, its
                    // meaning is unknown.
                    rd32(&w, 0xba4) => 0, rd32(&w, 0xba8) => u32::from(first),
                    rd32(&w, 0xbac) => u32::from(last)
                );

                if flags == 0 {
                    plain_w.copy_from_slice(&w);
                    plain_q.copy_from_slice(&q);
                }
                // One bit each in the register list, its copy and the two words.
                let reg = ok!(v.iter().position(|x| x.0 == TILE_MODE_REG).ok_or(EINVAL));
                let mut want = KVec::new();
                for (on, at) in [
                    (unsplit, 0x80 + 12 * reg + 4 + 2), (unsplit, 0x9d8 + 2), (first, 0xba8),
                    (last, 0xbac),
                ] {
                    if on {
                        ok!(want.push((at, 1u8), GFP_KERNEL));
                    }
                }
                let mut diffs = KVec::new();
                for (at, (a, b)) in w.iter().zip(plain_w.iter()).enumerate() {
                    if a != b {
                        ok!(diffs.push((at, a ^ b), GFP_KERNEL));
                    }
                }
                checks!(diffs[..] == want[..], q[..] == plain_q[..]);

                let (mut ta_w, mut ta_q) = (kbuf!(0xca0), kbuf!(0x380));
                cmd::encode_classic_ta_v26(
                    &mut ta_w, &mut ta_q, g15s, &r, &p, &pkt, &geo, None, 5, 0x100, &none,
                );
                if flags & SPLIT == 0 {
                    plain_ta_w.copy_from_slice(&ta_w);
                    plain_ta_q.copy_from_slice(&ta_q);
                } else {
                    checks!(ta_w[..] == plain_ta_w[..], ta_q[..] == plain_ta_q[..]);
                }
            }
        };
        for g15s in [false, true] {
            for (layers, samples) in [(1, 1), (1, 4), (4, 1), (4, 4)] {
                check(g15s, layers, samples);
            }
        }
    }

    #[test]
    fn test_classic_render_scs() {
        use rt::classic::Seeds;
        let layout = 0x0130_0000_6001_0070;
        for spec in crate::chip::CHIPS.iter().filter(|s| s.is_classic()) {
            let supported = spec.classic_layout().supports_render_scs;
            eqs!(ring::render_ray(spec) => supported, ring::render_scs_reserved(spec) => supported);
            if supported {
                assert_eq!(
                    queue::render_scs_pages(spec, 18, 3, [layout, layout]),
                    Ok([989, 989])
                );
                assert_eq!(
                    queue::render_scs_pages(spec, 18, 3, [0x1460_0000_6000_0000, 0]).err(),
                    Some(E2BIG)
                );
            } else {
                assert_eq!(
                    queue::render_scs_pages(spec, 18, 3, [layout, layout]).err(),
                    Some(EOPNOTSUPP)
                );
            }
        }
        let r = vm::classic_scs_render_ranges(95 * 512);
        let max = vm::classic_scs_render_ranges(rt::classic::MAX_SCS_SEEDS);
        let wide_max = vm::classic_scs_render_ranges(rt::classic::MAX_WIDE_RENDER_SEEDS);
        let mk = |n: u32, p: u32| Ok(Seeds { needed: n * 512, pool: p * 512 });
        eqs!(Seeds::render(20, 2, [989, 989], [989, 989]) => mk(95, 95),
             Seeds::render(18, 2, [989, 0], [989, 989]) => mk(52, 87),
             Seeds::render(18, 2, [989, 989], [989, 0]) => Err(EINVAL),
             Seeds::render(18, 2, [1, 0], [0, 0]) => Err(EINVAL),
             Seeds::render(18, 2, [0, 0], [0, 0]) => Ok(Seeds::default()),
             /* Wide 512 MiB render SCS on >=4-cluster Classic GPUs (40-core G15C: 173 rows);
              * <=2-cluster parts and compute pools keep the 256 MiB (126-row) cap. */
             rt::classic::render_max_seeds(2) => rt::classic::MAX_SCS_SEEDS,
             rt::classic::render_max_seeds(4) => rt::classic::MAX_WIDE_RENDER_SEEDS,
             Seeds::render(40, 2, [989, 989], [989, 989]) => Err(E2BIG),
             Seeds::render(40, 4, [989, 989], [989, 989]) => mk(173, 173),
             Seeds::render(40, 4, [989, 0], [989, 989]) => mk(95, 173),
             Seeds::render(40, 4, [1525, 1525], [1525, 1525]) => Err(E2BIG),
             Seeds::compute(40, 1500) => Err(E2BIG),
             r[0] => (0x70_d000_0000, 190 << 20), r[1] => (0x70_d000_0000 + (190 << 20), 0x40_0000),
             r[2] => (0x70_1852_0000, 0x4000), r[3] => (0x70_1853_0000, 0x4000),
             max[1].0 + max[1].1 => 0x70_e000_0000,
             wide_max[1].0 + wide_max[1].1 => 0x70_f000_0000);
    }

    #[test]
    fn test_classic_rt_compute_rules() {
        use kernel::dma_fence::RawDmaFence;
        let (a, b) = (stamp_slot!(8), stamp_slot!(9));
        let ((plain, _), (traced, _)) = (ok!(a.push(true)), ok!(b.push(true)));
        let (mut active, mut active_rt) = (KVec::new(), KVec::new());
        ok!(active.push((1u32, plain.clone()), GFP_KERNEL));
        ok!(active.push((1u32, traced.clone()), GFP_KERNEL));
        ok!(active_rt.push((1u32, traced.clone()), GFP_KERNEL));
        let raw = |f: Option<kernel::dma_fence::Fence>| f.map(|f| f.raw());
        let only_rt = [(1u32, traced.clone())];
        eqs!(raw(fw::rt_compute_blocker(&active, &active_rt, 1, true)) => Some(plain.raw()),
             raw(fw::rt_compute_blocker(&active, &active_rt, 1, false)) => Some(traced.raw()),
             fw::classic_long_deadline_ms(0) => 0, fw::classic_long_deadline_ms(5000) => 10_000,
             fw::classic_long_deadline_ms(10_000) => 10_000,
             fw::classic_long_deadline_ms(30_000) => 30_000);
        checks!(fw::rt_compute_blocker(&active, &active_rt, 2, true).is_none(),
                fw::rt_compute_blocker(&only_rt, &active_rt, 1, true).is_none());
    }

    /// Which parts of a render visit tiles without geometry, as the words the encoders write:
    /// an unsplit render, and the first, middle and last segment of a split one.
    /// `SPLIT_EMPTY_TILES` reaches the first segment always, and only that one.
    /// `PROCESS_EMPTY_TILES` doesn't always reach it in the M5 and M6 formats.
    #[test]
    fn test_split_empty_tiles_flag() {
        const EMPTY: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES;
        const SPLIT: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_SPLIT_EMPTY_TILES;
        const TILE_MODE_REG: u32 = 0x10039;
        const VISIT: u64 = 1 << 16;
        const Z: u64 = 0x5a_ff00_0000;
        /* Mesa leaves it out if a multisampled render loads a colour. */
        const BG_BIT: u64 = 1 << 6;
        type Encode = fn(&mut [u8], &mut [u8], &cmd::SksmRenderArgs<'_>);
        const NO: [bool; 4] = [false; 4];
        const YES: [bool; 4] = [true; 4];
        const WITH_EMPTY: [bool; 4] = [false, false, true, true];
        const WITH_EITHER: [bool; 4] = [false, true, true, true];
        const WITH_SPLIT: [bool; 4] = [false, true, false, true];

        let hal200: [Encode; 2] = [
            |ta, fs, a| { cmd::encode_sksm_render_g17p(ta, fs, a); },
            |ta, fs, a| { cmd::encode_sksm_render_v25g83(ta, fs, a); },
        ];
        /* The second one is an A18 Pro with 27.2 firmware. */
        let hal300: [Encode; 2] = [
            |ta, fs, a| { cmd::encode_sksm_render_m5_for(ta, fs, a, false); },
            |ta, fs, a| {
                let a = cmd::SksmRenderArgs { g17p_regs: true, ..*a };
                cmd::encode_sksm_render_m5_for(ta, fs, &a, false);
            },
        ];
        let hal400: [Encode; 1] =
            [|ta, fs, a| { cmd::encode_sksm_render_m5_for(ta, fs, a, true); }];

        let check = |encode: Encode, layers: u16, samples: u16, depth_base: u64, bg_spec: u64,
                     segment_mode: u64, first: [bool; 4], last: [bool; 4]| {
            let mut plain_ta = None;
            for (i, render_flags) in [0, SPLIT, EMPTY, EMPTY | SPLIT].into_iter().enumerate() {
                let pkt = uapi::drm_aurora_pkt_render {
                    width_px: 256, height_px: 256, layers, samples, sample_size_bytes: 4,
                    utile_width_px: 32, utile_height_px: 32, render_flags, depth_base,
                    bg: uapi::drm_aurora_usc_stage { rsrc_spec: bg_spec, ..Default::default() },
                    ..Default::default()
                };
                let (mut ta, mut fs) = (kbuf!(0x1000), kbuf!(0x3000));
                encode(&mut ta, &mut fs, &render_args(&pkt));

                let base = 0x280 | u64::from(layers > 1);
                let visit = |on: bool| if on { VISIT } else { 0 };
                let empty = render_flags & EMPTY != 0;
                /* The M5 and M6 formats have more bits for an unsplit render. */
                let unsplit_mode = if segment_mode == 0 {
                    0
                } else {
                    (u64::from(!empty) << 17) | (u64::from(depth_base != 0) << 18)
                };
                for (at, count_at, want) in [
                    (0x0a0, 0x7a8, base | unsplit_mode | visit(empty)),
                    (0x7c0, 0xec8, base | segment_mode | visit(first[i])),
                    (0xee0, 0x15e8, base | segment_mode),
                    (0x1600, 0x1d08, base | segment_mode | visit(last[i])),
                ] {
                    let regs = desc_regs_at(&fs, at, count_at);
                    let mut modes = regs.iter().filter(|r| r.0 == TILE_MODE_REG).map(|r| r.1);
                    eqs!(modes.next() => Some(want), modes.next() => None);
                }
                /* The tiler's commands don't change with the new flag. */
                match render_flags {
                    0 => plain_ta = Some(ta),
                    SPLIT => { checks!(plain_ta.take() == Some(ta)); }
                    _ => (),
                }
            }
        };
        for layers in [1, 3] {
            for (samples, depth_base, bg_spec, first_m5) in [
                (1, 0, 0, WITH_EITHER),
                (1, Z, 0, YES),
                (4, 0, BG_BIT, WITH_EITHER),
                (4, 0, 0, WITH_SPLIT),
                (4, Z, 0, YES),
            ] {
                for encode in hal200 {
                    check(encode, layers, samples, depth_base, bg_spec, 0, WITH_EITHER, YES);
                }
                for encode in hal300 {
                    let last = if samples > 1 { WITH_EMPTY } else { NO };
                    check(encode, layers, samples, depth_base, bg_spec, 0x20_0000, first_m5, last);
                }
                for encode in hal400 {
                    let last = if samples > 1 { YES } else { WITH_EMPTY };
                    check(encode, layers, samples, depth_base, bg_spec, 0x20_0000, first_m5, last);
                }
            }
        }
    }

    #[test]
    fn test_g17p_render_ray_words_and_kick() {
        use cmd::SksmRenderArgs as RA;
        use kernel::dma_fence::{FenceChain, RawDmaFence};
        use kernel::drm::syncobj::SyncObj;
        use template::Path as TP;
        use CachedFamily::{Context as Ctx, Descriptor as Desc};
        let pkt = uapi::drm_aurora_pkt_render {
            vdm_ctrl_stream_base: 0x5a_fd00_0000, isp_scissor_base: 0x5a_fe00_0000,
            width_px: 256, height_px: 256, layers: 1, samples: 1, sample_size_bytes: 4,
            utile_width_px: 32, utile_height_px: 32, ..Default::default()
        };
        let stage = ok!(rt::StageRay::new(
            &mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000), rt::Tier::G17p));
        let (mut ta, mut fs, base) = (kbuf!(0x9c0), kbuf!(0x2240), render_args(&pkt));
        let (ta0, fs0) = cmd::encode_sksm_render_g17p(&mut ta, &mut fs, &base);
        let (ta_plain, fs_plain) = (desc_regs_at(&ta, 0x60, 0x768), desc_regs_at(&fs, 0xa0, 0x7a8));
        let (ta1, fs1) = cmd::encode_sksm_render_g17p(
            &mut ta, &mut fs, &RA { ray: [stage, stage], ..base });
        let (ta_rq, fs_rq) = (desc_regs_at(&ta, 0x60, 0x768), desc_regs_at(&fs, 0xa0, 0x7a8));
        eqs!((ta_plain.len(), fs_plain.len()) => (73, 89),
             (ta0[0], fs0[0]) => (Some((0x060, 71)), Some((0x0a0, 86))),
             (ta_rq.len(), fs_rq.len()) => (74, 90),
             (ta1[0], fs1[0]) => (Some((0x060, 72)), Some((0x0a0, 87))),
             [0x38, 0x3a, 0x3c].map(|o| rd16(&ta, o)) => [72, 74, 74],
             [0x80, 0x82, 0x84, 0x88].map(|o| rd16(&fs, o)) => [87, 88, 88, 90],
             ta_rq.get(1).copied() => Some((0x017d9, 1)),
             fs_rq.get(1).copied() => Some((0x017d9, 1)), rd32(&ta, 0x8c2) => 1);
        cmd::encode_sksm_render_g17p(&mut ta, &mut fs, &RA { ta_notify: false, ..base });
        assert_eq!(rd32(&ta, 0x8c2), 0);
        for (a, b, c, d, e, w) in [
            (0, 0, 1, 0, 32, true), (5, 0, 1, 0, 32, true), (5, 15, 1, 0, 32, false),
            (8, 16, 16, 0, 32, false), (8, 16, 17, 0, 32, true),
            (9, 16, 17, 0, 32, false), (9, 31, 17, 0, 32, true),
        ] { assert_eq!(cmd::ta_notify_for_depth(a, b, c, d, e), w); }
        let mut tpl = ok!(template::TemplateSlot::new_for(false));
        let (ts, fsz) = (template::G17P_TA_BYTES, template::FRAGMENT_BYTES);
        let (mut s0t, mut s0f) = (kbuf!(ts, 0xa5), kbuf!(fsz, 0x5a));
        let (mut s1t, mut s1f) = (kbuf!(ts, 0x3c), kbuf!(fsz, 0xc3));
        let (mut ft, mut ff) = (kbuf!(ts), kbuf!(fsz));
        let mut p1 = uapi::drm_aurora_pkt_render {
            vdm_ctrl_stream_base: 0x2200_0000, isp_scissor_base: 0x2201_0000,
            isp_dbias_base: 0x2202_0000, isp_oclqry_base: 0x2203_0000,
            depth_clear_value: 0x3f80_0000, isp_bgobjvals: 0x1234_5678,
            sampler_heap: 0x2300_0000, sampler_count: 7, ..pkt
        };
        p1.bg.usc_offset = 0x100; p1.eot.usc_offset = 0x200;
        p1.partial_bg.usc_offset = 0x300; p1.partial_eot.usc_offset = 0x400;
        let a0 = RA { ordinal: 0, ta_notify: true, ..base };
        let a1 = RA {
            pkt: &p1, ordinal: 1, ta_notify: false, fragment_busy: true, ta_kick_ts: 0x101,
            fs_kick_ts: 0x101, pass_seq: 1, stamp_val: 0x101, work_state_word: 0x41,
            ta_ids: 0x6_0000_0009, fs_ids: 0x6_0000_0008,
            ta_desc_low_va: 0x71_0008_8000, fs_desc_low_va: 0x71_0008_c000, ..base
        };
        let a2 = RA {
            pkt: &p1, ordinal: 2, ta_notify: false, fragment_busy: false, ta_kick_ts: 0x102,
            fs_kick_ts: 0x102, pass_seq: 2, stamp_val: 0x102, work_state_word: 0x42,
            ta_ids: 0x7_0000_000b, fs_ids: 0x7_0000_000a, ..base
        };
        let a3 = RA { ordinal: 3, ray: [stage, stage], ..a2 };
        let a4 = RA { ordinal: 4, ta_notify: true, ..a3 };
        let mut enc = |tb: &mut KVec<u8>, fb: &mut KVec<u8>, slot, args: &RA<'_>| {
            Some(template::encode_g17p(
                tb.as_mut_slice().try_into().ok()?, fb.as_mut_slice().try_into().ok()?,
                slot, args, &mut tpl,
            ))
        };
        let ((_, p0), (_, p1p), (rce2, p2)) = (
            ok!(enc(&mut s0t, &mut s0f, 0, &a0)), ok!(enc(&mut s1t, &mut s1f, 1, &a1)),
            ok!(enc(&mut s0t, &mut s0f, 0, &a2)),
        );
        let full_rce2 = cmd::encode_sksm_render_g17p(&mut ft, &mut ff, &a2);
        eqs!(p0 => TP::Full, p1p => TP::Verified, p2 => TP::Patched, rce2 => full_rce2,
             s0t.as_slice() => ft.as_slice(), s0f.as_slice() => ff.as_slice(),
             ok!(enc(&mut s0t, &mut s0f, 0, &a3)).1 => TP::Full,
             ok!(enc(&mut s1t, &mut s1f, 1, &a4)).1 => TP::Verified);
        let feed = |fd: &fw::FeedDetector, id, n, dur, dt, dn, t: &mut u64, now: &mut u64| {
            for _ in 0..n { fd.note(id, *t, *t + dur, *now); *t += dt; *now += dn; }
        };
        let d = fw::FeedDetector::new_gated(fence::COMMAND_TIMESTAMP_HZ);
        let (mut t, mut now) = (24_000, 1_000_000_000);
        feed(&d, 1, 12, 1_200, 240_000, 10_000_000, &mut t, &mut now);
        checks!(!d.wanted(now), !d.bound(now), !d.take_pending());
        feed(&d, 1, 10, 1_200, 3_600, 150_000, &mut t, &mut now);
        checks!(!d.wanted(now));
        feed(&d, 1, 50, 1_200, 3_600, 150_000, &mut t, &mut now);
        checks!(d.wanted(now), d.take_pending(), !d.take_pending());
        let d2 = fw::FeedDetector::new_gated(fence::COMMAND_TIMESTAMP_HZ);
        let (mut t2, mut now2) = (24_000, 2_000_000_000);
        feed(&d2, 2, 10, 240_000, 240_240, 10_010_000, &mut t2, &mut now2);
        checks!(!d2.wanted(now2), d2.gpu_bound(now2));
        d2.begin_shutdown();
        checks!(!d2.bound(now2));
        let exp = |f: &kernel::dma_fence::Fence, qid, ts, gen| {
            fence::export_source(f, fw_src(qid, ts, false, 7, gen, false))
        };
        let arm = |fs: &[*mut _], e| shim::OutFence::new().map(|o| o.arm(fs, e));
        let reject_adopt = |f: &kernel::dma_fence::Fence| {
            let mut w = queue::FwWaits::new();
            checks!(!w.adopt(f, 7, false), !w.has_pending());
        };
        let settle1 = |f: kernel::dma_fence::Fence, own, gen| {
            let (mut ins, mut ws) = (KVec::new(), KVec::new());
            let (mut fail, mut fw) = (false, queue::FwWaits::new());
            checks!(ins.push(f, GFP_KERNEL).is_ok());
            ok!(queue::settle_inputs_max(
                &mut ins, &mut ws, &mut fail, 1, own, false, &mut fw, 7, gen));
            checks!(ins.is_empty(), !fw.has_pending(), !fail);
            assert_eq!(ws.len(), 1);
        };
        let (s1, s2) = (stamp_slot!(10), stamp_slot!(11));
        let ((f1, _), (f2, _)) = (ok!(s1.push(true)), ok!(s2.push(true)));
        exp(&f1, 10, 1, 0); exp(&f2, 11, 2, 0);
        checks!(queue::g17p_fw_wait_representable(0, true),
                queue::g17p_fw_wait_representable(1, false),
                !queue::g17p_fw_wait_representable(2, false),
                !queue::g17p_fw_wait_representable(1, true));
        let mut fw_m = queue::FwWaits::new();
        checks!(fw_m.adopt(&f1, 7, false)); assert_eq!(fw_m.live_count(), 1);
        checks!(fw_m.adopt(&f2, 7, false)); assert_eq!(fw_m.live_count(), 2);
        checks!(!queue::g17p_fw_wait_representable(fw_m.live_count(), false));
        let agg_live = ok!(arm(&[f1.raw(), f2.raw()], None));
        settle1(agg_live.clone(), None, 0);
        reject_adopt(&ok!(arm(&[f1.raw()], Some(EIO))));
        let (anchor, user_tl) = (ok!(SyncObj::new_kunit()), ok!(SyncObj::new_kunit()));
        let (sa, mut latest_f) = (stamp_slot!(12), None);
        for pt in 1..=6u64 {
            let (cf, _) = ok!(sa.push(true));
            exp(&cf, 12, 0x200 + pt, 0);
            let prev = anchor.fence_get();
            anchor.add_point(ok!(FenceChain::new()), &cf, pt);
            let ex = match prev {
                Some(p) => ok!(arm(&[p.raw(), cf.raw()], None)),
                None => cf.clone(),
            };
            user_tl.add_point(ok!(FenceChain::new()), &ex, pt);
            latest_f = Some(cf);
        }
        let pt6 = ok!(ok!(ok!(user_tl.fence_get()).chain_find_seqno(6)));
        let (mut lbuf, mut fw_sc) = ([const { None }; 8], queue::FwWaits::new());
        eqs!(shim::fence_leaves(&pt6, &mut lbuf) => Some(1),
             lbuf[0].as_ref().map(|f| f.raw()) => latest_f.as_ref().map(|f| f.raw()));
        checks!(fw_sc.adopt(&pt6, 7, false)); assert_eq!(fw_sc.live_foreign_count(None), 1);
        let (s_err, tl_err) = (stamp_slot!(13), ok!(SyncObj::new_kunit()));
        let (fe, _) = ok!(s_err.push(true));
        tl_err.add_point(ok!(FenceChain::new()), &fe, 1);
        let scope_err = ok!(arm(&[ok!(tl_err.fence_get()).raw(), f1.raw()], None));
        s_err.abort_all(ENODATA);
        reject_adopt(&scope_err);
        sa.abort_all(EIO);
        let (s_own, s_old, s_cons) = (stamp_slot!(20), stamp_slot!(20), stamp_slot!(20));
        let ((f_own, _), (f_f1, _), (f_f2, _)) =
            (ok!(s_own.push(true)), ok!(s1.push(true)), ok!(s2.push(true)));
        exp(&f_own, 20, 5, 3); exp(&f_f1, 10, 6, 3); exp(&f_f2, 11, 7, 3);
        let (mut fw_own1, mut deps) = (queue::FwWaits::new(), [(0u32, 0u64, 0u64); 4]);
        checks!(fw_own1.adopt(&f_own, 7, false), fw_own1.adopt(&f_f1, 7, false),
                fw_own1.settled(true, 0, 3),
                queue::g17p_fw_wait_representable(fw_own1.live_foreign_count(Some(20)), false));
        eqs!(fw_own1.live_foreign_count(Some(20)) => 1,
             fw_own1.own_fence(20).map(|f| f.raw()) => Some(f_own.raw()),
             fw_own1.first_foreign_fence(Some(20)).map(|f| f.raw()) => Some(f_f1.raw()),
             fw_own1.take_for_qid(true, 0, Some(20), &mut deps) => 1, deps[0].0 => 10);
        settle1(ok!(arm(&[f_own.raw(), f_f1.raw(), f_f2.raw()], None)), Some(20), 3);
        let (f_old, _) = ok!(s_old.push(true));
        exp(&f_old, 20, 1, 2);
        let (mut fw_old, mut fw_oe) = (queue::FwWaits::new(), queue::FwWaits::new());
        checks!(fw_old.adopt(&f_old, 7, false), !fw_old.settled(true, 0, 3));
        let (f_cons, st_cons) = ok!(s_cons.push(true));
        s_cons.set_producer(st_cons, &f_f1); s_cons.set_producer(st_cons, &f_own);
        checks!(fw_oe.adopt(&f_own, 7, false));
        s_own.abort_all(ENODATA);
        checks!(!fw_oe.settled(true, 0, 3));
        eqs!(s_cons.retire_hardirq(st_cons, 1) => 1,
             shim::fence_error(f_cons.raw()) => ECANCELED.to_errno());
        s_old.abort_all(EIO);
        let mut fw_err = queue::FwWaits::new();
        checks!(fw_err.adopt(&f1, 7, false), fw_err.adopt(&f2, 7, false));
        s2.abort_all(ENODATA);
        checks!(!fw_err.settled(true, 0, 0), fw_err.has_pending());
        reject_adopt(&agg_live);
        s1.abort_all(EIO);
        let mut b = fw::FwCachedBudget::default();
        for _ in 0..fw::FW_CACHED_CTX_MAX {
            checks!(b.can_reserve(Ctx, 0xc000)); b.commit_reserve(Ctx, 0xc000);
        }
        checks!(!b.can_reserve(Ctx, 0xc000));
        let (chunk, mut dn) = (512 * 1024, 0usize);
        while b.can_reserve(Desc, chunk) { b.commit_reserve(Desc, chunk); dn += 1; }
        checks!(dn > 0, b.desc_bytes <= fw::FW_CACHED_DESC_MAX_BYTES,
                b.total_objs <= fw::FW_CACHED_MAX_OBJS, !b.can_reserve(Desc, chunk));
        b.rollback_reserve(Desc, chunk); checks!(b.can_reserve(Desc, chunk));
        b.mark_released();
        checks!(b.is_released(), !b.can_reserve(Ctx, 0xc000), !b.can_reserve(Desc, chunk));
        b.reset(); checks!(!b.is_released(), b.can_reserve(Ctx, 0xc000));
        let (mut cdesc, mut ke) = (kbuf!(0x1000), [0u8; 0x200]);
        let mcnt = ok!(cmd::write_sksm_compute_mcache_g17p(
            &mut cdesc, 6, &[(0x10_0000_0000, 0x10_0400_0000)]));
        let mva = 0x71_0008_0000u64 + cmd::G17P_MCACHE_OFFSET as u64;
        cmd::set_sksm_kick_entry_mcache(&mut ke, mva, mcnt);
        eqs!(mcnt => 1, rd64(&ke, 0) & (1u64 << 58) => 1u64 << 58, rd64(&ke, 8) => (mva >> 5) << 6,
             rd64(&cdesc, cmd::G17P_MCACHE_OFFSET)
                 => (0x10_0000_0000u64 / 0x80) | (6u64 << 41) | (0x118u64 << 47),
             rd64(&cdesc, cmd::G17P_MCACHE_OFFSET + 8)
                 => (0x10_0400_0000u64 / 0x80) | (1u64 << 41) | (1u64 << 43));
        let tbl = stage.tables.gen1_words();
        check_rt_tbl(&ta_rq, [0x1a099, 0x1a0a1, 0x1a069, 0x1a071, 0x1a0c9, 0x1a0d1], tbl);
        check_rt_regs(&ta_rq, &[
            (0x101c9, 0x403dd), (0x0d471, 8), (0x1a0f1, 0x70), (0x10799, 0x160_0000),
        ]);
        check_rt_tbl(&fs_rq, [0x1a0a9, 0x1a0b1, 0x1a079, 0x1a081, 0x1a0d9, 0x1a0e1], tbl);
        check_rt_regs(&fs_rq, &[
            (0x101c1, 0x403dd), (0x0d469, 8), (0x1a0f9, 0x70), (0x10791, 0x160_0200),
        ]);
        let others = |v: &[(u32, u64)]| v.iter().filter(|&&(r, _)| r != 0x017d9).count();
        eqs!(rt_reg(&fs_plain, 0x10791) => Some(0xff_0200),
             (others(&ta_rq), others(&fs_rq)) => (73, 89));
        checks!(ta_rq.iter().filter(|&&(r, _)| r != 0x017d9).zip(ta_plain.iter())
                .all(|(&(a, _), &(b, _))| a == b));
        let mut ke = [0u8; 0x200];
        for scs in [false, true] {
            cmd::encode_sksm_render_kick_entry(
                &mut ke, false, true, 7, 2, 1, 0, &[], 0, 0x70_6400_0000,
                0, 32, fs1, false, None, scs,
            );
            assert_eq!(rd64(&ke, 0) >> 61 & 1, u64::from(scs));
        }
    }

    #[test]
    fn test_classic_priv_cluster_layout() {
        use core::ptr::null_mut as nm;
        let spec = ok!(chip::lookup_by_id(0x8132));
        let (prof, opp) = (abi::select_profile(spec, None), chip::OppTable::load(nm(), false, 720));
        let e = initdata::FwBuf::empty;
        let mk = |v: &mut KVVec<u8>, gpu_va| initdata::FwBuf {
            cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va, size: v.len(),
        };
        let vb = |gpu_va| initdata::FwBuf { gpu_va, ..e() };
        let (mut root, mut bundle) = (wire_buf(prof.initdata_root_size), wire_buf(0x8000));
        let mut priv_c = wire_buf(initdata::CLASSIC_PRIV_CLUSTER_SIZE);
        let (mut hwdata_b, mut policy) = (wire_buf(0x8000), wire_buf(0x4000));
        let (bva, pva) = (fw_va(0x12_c000), fw_va(0x13_8000));
        let log_buf = initdata::FwBuf {
            gpu_va: fw_va(0x11_8000), size: initdata::CLASSIC_LOG_BUF_SIZE, ..e()
        };
        let mut data = initdata::InitData {
            profile: prof, root: mk(&mut root, fw_va(0x10_0000)),
            region_a: vb(fw_va(0x10_8000)), fwctl: vb(fw_va(0x11_0000)), log_buf,
            bundle: mk(&mut bundle, bva), priv_cluster: mk(&mut priv_c, pva),
            hwdata_b: mk(&mut hwdata_b, fw_va(0x23_c000)),
            policy: mk(&mut policy, fw_va(0x24_8000)),
            qos: e(), zero_page: e(), pb_desc: e(), page_pool_desc: e(), comp_ring0: e(),
            comp_ring1: e(), lower_uma: vb(fw_va(0x25_0000)), lower_param: vb(fw_va(0x25_c000)),
            pri_ctrl_state: nm(), sec_ctrl_state: nm(), pri_devctl_ring: nm(),
            sec_devctl_ring: nm(), event_state: nm(), event_ring: nm(), sec_event_state: nm(),
            sec_event_ring: nm(), work_states: [nm(); 12], work_rings: [nm(); 12],
            ready_ctrl_word: nm(), pri_devctl_prod: 0,
        };
        initdata::populate_classic_bundle(spec, 0, None, &opp, 10, &mut data);
        let off = |va: u64| { assert!(va >= pva); (va - pva) as usize };
        let bo = |o: usize| off(rd64(&bundle, 0x3000 + o));
        /* Classic ABI places KTRACE state/ring at +0x1e0/+0x1e8 and STATISTICS
         * state/ring at +0x1f0/+0x1f8, matching fw.rs stats_state_ptr (+0x00c0)
         * and CLASSIC_STATS_RING_FROM_STATE (0x0a000 - 0x000c0). */
        eqs!(
            bo(0x1e0) => 0x00100, bo(0x1e8) => 0xf4000,
            bo(0x1f0) => 0x000c0, bo(0x1f8) => 0x0a000,
        );
        let regions = [
            (bo(0x1a0), 0x30), (bo(0x1c0), 0x30),
            (off(rd64(&root, core::mem::offset_of!(abi::FwRoot, status_a_va))), 0x20),
            (bo(0x1e0), 0x30), (bo(0x1f0), 0x30), (off(rd64(&hwdata_b, 0x3b98)), 0x4),
            (bo(0x1d0), 0x1b0), (bo(0x20), 12 * 0x40), (bo(0x1b8), 0x4000), (bo(0x1c8), 0x4800),
            (bo(0x1e8), 0x9000),
            (off(rd64(&root, core::mem::offset_of!(abi::FwRoot, status_b_va))), 0xedd0),
            (bo(0x2c8), 0x4000), (bo(0x254), 0xc18), (bo(0x25c), 0x1248), (bo(0x264), 0xe10),
            (bo(0x26c), 0x60), (bo(0x38), 12 * 0x2000), (bo(0x1d8), 0x28800),
            (bo(0x200), 0x79800), (bo(0x1f8), 0x4800),
        ];
        for (i, &(sa, la)) in regions.iter().enumerate() {
            let ea = sa + la;
            assert!(ea <= initdata::CLASSIC_PRIV_CLUSTER_SIZE);
            for &(sb, lb) in &regions[i + 1..] { assert!(ea <= sb || sb + lb <= sa); }
        }
    }

    #[test]
    fn test_t8122_g15g_initdata_and_mmio_invariants() {
        use core::ptr::null_mut as nm;
        let g15g = ok!(chip::lookup_by_id(0x8122));
        let g15s = ok!(chip::lookup_by_id(0x6030));
        let g15c = ok!(chip::lookup_by_id(0x6031));
        let g16g = ok!(chip::lookup_by_id(0x8132));

        /* G15G ClassicHandoff contract matches g16/hw.rs::t8122 (apple,m3-handoff-version v2)
         * and validates 27.2.x structural segment layout (ascending 16 KiB-aligned kernel-half VAs). */
        let h = ok!(g15g.classic_layout().handoff.as_ref());
        let valid_vas = [
            0xffff_fc00_0000_0000,
            0xffff_fc00_0006_4000,
            0xffff_fc00_0011_8000,
        ];
        eqs!(h.property => c"apple,m3-handoff-version",
            g15g.classic_layout().main_core_slots => None,
            g15g.classic_layout().supports_render_scs => true,
            g15g.classic_fs_uma_ptc() => 0x9f_0040_0020);
        checks!(
            abi::validate_classic_handoff(h, 2, [27, 2, 0], valid_vas, [0x1, 0x10, 0x0]),
            abi::validate_classic_handoff(
                h,
                2,
                [27, 2, 1],
                [0xffff_fc00_0000_4000, 0xffff_fc00_0008_0000, 0xffff_fc00_0020_0000],
                h.seg_flags,
            ),
            !abi::validate_classic_handoff(h, 2, [14, 8, 3], valid_vas, h.seg_flags),
            !abi::validate_classic_handoff(h, 1, [27, 2, 0], valid_vas, h.seg_flags),
            !abi::validate_classic_handoff(
                h,
                2,
                [27, 2, 0],
                [valid_vas[0] + 0x1000, valid_vas[1], valid_vas[2]],
                h.seg_flags,
            ),
            !abi::validate_classic_handoff(
                h,
                2,
                [27, 2, 0],
                [valid_vas[1], valid_vas[0], valid_vas[2]],
                h.seg_flags,
            ),
            !abi::validate_classic_handoff(
                h,
                2,
                [27, 2, 0],
                [0x1_0000_0000, valid_vas[1], valid_vas[2]],
                h.seg_flags,
            ),
            !abi::validate_classic_handoff(h, 2, [27, 2, 0], valid_vas, [0x1, 0x20, 0x0]),
        );

        /* MMIO_PROFILE_G15G: 16 windows, zero overlap with empty_rw_mask, exact regmap entries. */
        eqs!(g15g.mmio.windows.len() => 16, g15g.mmio.max_slots => 60);
        let mut seen = 0u64;
        for w in g15g.mmio.windows {
            checks!(w.slot < g15g.mmio.max_slots);
            let bit = 1u64 << w.slot;
            eqs!(seen & bit => 0, g15g.mmio.empty_rw_mask & bit => 0);
            seen |= bit;
        }
        let esz = core::mem::size_of::<abi::FwRegmapEntry>();
        let mut hw = kbuf!(0x2000);
        initdata::populate_mmio_regmap(g15g, g15g.default_sgx_phys, None, &mut hw);
        let s = |slot: usize| 0x640 + slot * esz;
        check_words!(rd64, &hw;
            s(0) => 0x2_d101_4000, s(3) => 0x2_201c_4000, s(12) => 0x3_1145_c000,
            s(17) => 0x2_9000_0000, s(33) => 0x2_90d5_0000, s(40) => 0x2_90e0_0000,
            s(45) => 0x2_90e1_c000,
        );
        check_words!(rd32, &hw;
            s(3) + 0x10 => 0x30000, s(3) + 0x14 => 0x18000,
            s(10) + 0x20 => 0, s(14) + 0x20 => 0, s(33) + 0x20 => 2,
            s(2) + 0x20 => 2, s(5) + 0x20 => 2, s(35) + 0x20 => 2,
            s(38) + 0x20 => 2, s(42) + 0x20 => 2, s(46) + 0x20 => 2, s(48) + 0x20 => 2,
        );

        let build = |spec: &'static chip::ChipSpec| {
            let (prof, opp) =
                (abi::select_profile(spec, None), chip::OppTable::load(nm(), false, 720));
            let e = initdata::FwBuf::empty;
            let mk = |v: &mut KVVec<u8>, gpu_va| initdata::FwBuf {
                cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va,
                size: v.len(),
            };
            let vb = |gpu_va| initdata::FwBuf { gpu_va, ..e() };
            let (mut root, mut bundle) = (wire_buf(prof.initdata_root_size), wire_buf(0x8000));
            let mut priv_c = wire_buf(initdata::CLASSIC_PRIV_CLUSTER_SIZE);
            let (mut hwdata_b, mut policy) =
                (wire_buf(spec.classic_layout().power_alloc_bytes), wire_buf(0x4000));
            let (bva, pva) = (fw_va(0x12_c000), fw_va(0x13_8000));
            let log_buf = initdata::FwBuf {
                gpu_va: fw_va(0x11_8000), size: initdata::CLASSIC_LOG_BUF_SIZE, ..e()
            };
            let mut data = initdata::InitData {
                profile: prof, root: mk(&mut root, fw_va(0x10_0000)),
                region_a: vb(fw_va(0x10_8000)), fwctl: vb(fw_va(0x11_0000)), log_buf,
                bundle: mk(&mut bundle, bva), priv_cluster: mk(&mut priv_c, pva),
                hwdata_b: mk(&mut hwdata_b, fw_va(0x23_c000)),
                policy: mk(&mut policy, fw_va(0x24_8000)),
                qos: e(), zero_page: e(), pb_desc: e(), page_pool_desc: e(), comp_ring0: e(),
                comp_ring1: e(), lower_uma: vb(fw_va(0x25_0000)),
                lower_param: vb(fw_va(0x25_c000)),
                pri_ctrl_state: nm(), sec_ctrl_state: nm(), pri_devctl_ring: nm(),
                sec_devctl_ring: nm(), event_state: nm(), event_ring: nm(),
                sec_event_state: nm(), sec_event_ring: nm(), work_states: [nm(); 12],
                work_rings: [nm(); 12], ready_ctrl_word: nm(), pri_devctl_prod: 0,
            };
            initdata::populate_classic_bundle(spec, 0, None, &opp, 10, &mut data);
            (root, bundle, policy, hwdata_b, pva, opp.count as u32)
        };

        /* G15G: G15 root version + globals +5 + G15G power words, StateBlock TX + Standard13. */
        let (root, bundle, glob, pwr, pva, opp_cnt) = build(g15g);
        eqs!(rd64(&root, 0) => abi::ROOT_VER_CLASSIC_G15_27_2);
        let rt = 0x3000usize;
        check_words!(rd64, &bundle;
            rt + 0x008 => 0, rt + 0x018 => initdata::FW_SCRATCH_VA_42BIT,
            rt + 0x020 => pva + 0x400, rt + 0x028 => pva + 0x410,
            rt + 0x030 => pva + 0x420, rt + 0x038 => pva + 0x31000,
            rt + 0x1a0 => pva, rt + 0x1a8 => pva + 0x10,
            rt + 0x1b0 => pva + 0x20, rt + 0x1b8 => pva + 0x1000,
        );
        check_words!(rd32, &bundle; 0x277e => 1, 0x275c => 0, 0x2786 => 0, 0x278a => 0);
        /* G15 globals +5 shift at 0xe28 => 0xe2d = 3; no G15S 0xe31 policy word. Idle power-off:
         * core off after 40 ms, then Fender after 2 ms (stock `set_runtime_idle_delays`). */
        check_words!(rd32, &glob; 0x0e2d => 3, 0x0e31 => 0, 0x09bc => 40, 0x09c0 => 2);
        check_words!(rd32, &pwr; 0x2f34 => 1, 0x6ac8 => 1, 0x62b4 => opp_cnt);
        eqs!(cmd::classic_cluster_meta_capacity(1) => 0);

        /* G15S regression check: RingHeader TX + split scratch + G15S policy, no G15G words. */
        let (root_s, bundle_s, glob_s, pwr_s, pva_s, _) = build(g15s);
        eqs!(rd64(&root_s, 0) => abi::ROOT_VER_CLASSIC_G15_27_2);
        check_words!(rd64, &bundle_s;
            rt + 0x018 => initdata::FW_SCRATCH_VA_42BIT + 0x12068,
            rt + 0x028 => pva_s + 0x408, rt + 0x030 => pva_s + 0x31000,
            rt + 0x038 => pva_s + 0x31008, rt + 0x1a8 => pva_s + 0x08,
        );
        checks!(rd64(&bundle_s, rt + 0x008) != 0);
        check_words!(rd32, &bundle_s; 0x275c => 1, 0x2786 => 1, 0x278a => 1);
        check_words!(rd32, &glob_s; 0x0e2d => 3, 0x0e31 => 1, 0x09bc => 40, 0x09c0 => 2);
        check_words!(rd32, &pwr_s; 0x2f34 => 0, 0x6ac8 => 0, 0x62b4 => 0);

        /* G15C regression check: G15C root version + RingHeader TX + +0x408 shift, no G15G words. */
        let (root_c, bundle_c, glob_c, pwr_c, pva_c, _) = build(g15c);
        eqs!(rd64(&root_c, 0) => abi::ROOT_VER_CLASSIC_G15C_27_2);
        checks!(g15c.has_classic_ring_header_tx());
        check_words!(rd64, &bundle_c; rt + 0x028 => pva_c + 0x408, rt + 0x1a8 => pva_c + 0x08);
        check_words!(rd32, &glob_c; 0x0e2d + 0x408 => 3, 0x0e31 + 0x408 => 1);
        check_words!(rd32, &pwr_c; 0x2f34 => 0, 0x6ac8 => 0, 0x62b4 => 0);

        /* G16G regression check: G16G root version + globals +4, no G15G words. */
        let (root_4, _, glob_4, pwr_4, _, _) = build(g16g);
        eqs!(rd64(&root_4, 0) => abi::ROOT_VER_CLASSIC_G16G_27_2);
        check_words!(rd32, &glob_4; 0x0e2c => 3, 0x0e31 => 0, 0x09bc => 40, 0x09c0 => 2);
        check_words!(rd32, &pwr_4; 0x2f34 => 0, 0x6ac8 => 0, 0x62b4 => 0);
    }

    #[test]
    fn test_abandoned_vm_eviction_policy() {
        for (classic, rel, quar, qs, want) in [
            (false, true, true, 0, true), (false, false, true, 0, false),
            (false, true, false, 0, false), (false, true, true, 1, false),
            (true, true, true, 0, false), (true, false, true, 0, false),
            (true, true, false, 0, false),
        ] { assert_eq!(vm::should_evict_abandoned_vm(classic, rel, quar, qs), want); }
    }

    #[test]
    fn test_stage_a_eligibility() {
        use sleep::{FabricSnapshot, StageAController, StageAQuiescence};
        let quiet = StageAQuiescence { healthy: true, ..Default::default() };
        let (classic, neo) = (ok!(chip::lookup_by_id(0x8132)), ok!(chip::lookup_by_id(0x8140)));
        let mut ctl = StageAController::new();
        assert_eq!(ctl.arm(ctl.can_restart(classic), quiet, 0), Err(EOPNOTSUPP));
        checks!(ctl.arm(ctl.can_restart(neo), quiet, 0).is_ok()); ok!(ctl.cancel());
        checks!(ctl.arm(ctl.can_restart(ok!(chip::lookup_by_id(0x8122))), quiet, 0).is_ok());
        ok!(ctl.cancel());
        assert_eq!(
            ctl.arm(ctl.can_restart(ok!(chip::lookup_by_id(0x6031))), quiet, 0), Err(EOPNOTSUPP)
        );
        ctl.fabric = FabricSnapshot::capture(classic, 0x0100_1000, |_| 1);
        checks!(ctl.arm(ctl.can_restart(classic), quiet, 0).is_ok()); ok!(ctl.cancel());
        checks!(ctl.arm(ctl.can_restart(ok!(chip::lookup_by_id(0x6040))), quiet, 0).is_ok());
        ok!(ctl.cancel());
        assert_eq!(
            ctl.arm(ctl.can_restart(ok!(chip::lookup_by_id(0x6041))), quiet, 0), Err(EOPNOTSUPP)
        );
        for spec in chip::CHIPS
            .iter()
            .filter(|s| s.is_m5_family() && !s.has_flag(chip::CHIP_F_PSD_POWER))
        {
            checks!(ctl.arm(ctl.can_restart(spec), quiet, 0).is_ok());
            ok!(ctl.cancel());
        }
        assert_eq!(
            ctl.arm(ctl.can_restart(ok!(chip::lookup_by_id(0x8152))), quiet, 0),
            Err(EOPNOTSUPP)
        );
    }

    /// The GPU is held powered across a sleep that saves the SGX SRAM when its firmware may power
    /// it off while idle, wherever the firmware is stopped, and across no other sleep.
    #[test]
    fn test_sram_save_holds_gpu() {
        let mut saving = 0;
        for spec in chip::CHIPS.iter().filter(|s| s.is_classic()) {
            let saves = spec.sleep_sram.is_some();
            for stop in [chip::SleepStop::Prepare, chip::SleepStop::Commit] {
                let mut held_on = *spec;
                held_on.sleep_stop = stop;
                held_on.flags &= !chip::CHIP_F_IDLE_POWER_OFF;
                let mut idle_off = held_on;
                idle_off.flags |= chip::CHIP_F_IDLE_POWER_OFF;
                eqs!(sleep::stop_holds_gpu(&held_on) => false,
                    sleep::stop_holds_gpu(&idle_off) => saves);
            }
            saving += u32::from(saves);
        }
        assert!(saving > 0);
    }

    /// A deep sleep that prepare is sure to refuse is vetoed first, and no other one is.
    #[test]
    fn test_deep_veto_matches_prepare() {
        let live = sleep::StageAQuiescence { open_files: 2, healthy: true, ..Default::default() };
        let mut vetoed = 0;
        for spec in &chip::CHIPS {
            let mut ctl = sleep::StageAController::new();
            let can_stop = sleep::live_clients_supported(spec);
            let veto = ctl.vetoes_deep(can_stop);
            assert_eq!(veto, !can_stop);
            vetoed += u32::from(veto);
            /* The s2idle it goes to instead is one prepare lets through. */
            assert!(ctl.begin_prepare_live(false, live, 0, can_stop).is_ok());
            assert_eq!(veto, ctl.begin_prepare_live(true, live, 0, can_stop).is_err());
            /* Quiesced for a deep sleep: nothing to veto any more. */
            assert!(veto || !ctl.vetoes_deep(false));
        }
        assert!(vetoed > 0);
        for id in [0x8152, 0x6041] {
            let spec = ok!(chip::lookup_by_id(id));
            assert!(sleep::StageAController::new()
                .vetoes_deep(sleep::live_clients_supported(spec)));
        }
    }

    /// Prepare refuses every deep sleep of a crashed or halted GPU, so each is vetoed first.
    #[test]
    fn test_crashed_gpu_vetoes_deep() {
        let mut can_sleep = 0;
        for spec in &chip::CHIPS {
            let supported = sleep::live_clients_supported(spec);
            for (healthy, stopped) in [(true, false), (false, false), (false, true), (true, true)] {
                let q = sleep::StageAQuiescence {
                    open_files: 2, healthy, stopped, ..Default::default()
                };
                let mut ctl = sleep::StageAController::new();
                let can_stop = sleep::can_stop_for_deep(supported, healthy, stopped);
                let veto = ctl.vetoes_deep(can_stop);
                /* The s2idle it goes to instead is one prepare lets through. */
                assert!(ctl.begin_prepare_live(false, q, 0, supported).is_ok());
                assert_eq!(veto, ctl.begin_prepare_live(true, q, 0, supported).is_err());
                can_sleep += u32::from(!veto);
            }
        }
        assert!(can_sleep > 0);
    }

    #[test]
    fn test_tier3_sleep_policy() {
        let asc = (regs::ASC_CPU_STATUS + 4) as u64;
        let mut seen = false;
        for spec in &chip::CHIPS {
            if !spec.is_tier3() {
                assert_eq!(sleep::policy_flags(spec) & sleep::SLEEP_F_IDLE_OFF, 0);
                continue;
            }
            seen = true;
            assert!(sleep::supported(spec));
            assert!(sleep::StageAController::new().can_restart(spec));
            assert_eq!(sleep::policy_flags(spec), sleep::SLEEP_F_CLASSIC | sleep::SLEEP_F_IDLE_OFF);
            assert!(sleep::mmio_supported(spec, asc, 0));
            assert!(!sleep::mmio_supported(spec, asc - 1, 0));
            let mut dual = *spec;
            dual.flags |= chip::CHIP_F_DUAL_ASC;
            assert!(!sleep::supported(&dual));
        }
        assert!(seen);
    }

    #[test]
    fn test_stage_b_capabilities() {
        use chip::{CHIP_F_AXI2AF, CHIP_F_DUAL_ASC, CHIP_F_FABRIC_BRIDGE, CHIP_F_M5_FW_PREP};
        let mut classic = *ok!(chip::lookup_by_id(0x8132));
        let mut dual = *ok!(chip::lookup_by_id(0x8140));
        classic.chip_id = 0; dual.chip_id = 0;
        let (t8122, t6030, t6031) = (
            ok!(chip::lookup_by_id(0x8122)), ok!(chip::lookup_by_id(0x6030)),
            ok!(chip::lookup_by_id(0x6031)),
        );
        let (t6040, t6041) = (ok!(chip::lookup_by_id(0x6040)), ok!(chip::lookup_by_id(0x6041)));
        checks!(sleep::supported(&classic), sleep::supported(&dual),
                sleep::supported(t8122), !sleep::supported(t6031),
                sleep::supported(t6040), !sleep::supported(t6041),
                sleep::supported(t6030));
        let mut t6040_dual = *t6040;
        t6040_dual.flags |= CHIP_F_DUAL_ASC;
        checks!(!sleep::supported(&t6040_dual));
        let mut t6030_no_sram = *t6030;
        t6030_no_sram.sleep_sram = None;
        checks!(!sleep::supported(&t6030_no_sram));
        classic.flags |= CHIP_F_DUAL_ASC; checks!(!sleep::supported(&classic));
        classic.flags &= !(CHIP_F_DUAL_ASC | CHIP_F_AXI2AF); checks!(!sleep::supported(&classic));
        for flag in [CHIP_F_DUAL_ASC, CHIP_F_FABRIC_BRIDGE] {
            let mut m = dual; m.flags &= !flag; checks!(!sleep::supported(&m));
        }
        dual.hal_gen = 300; checks!(!sleep::supported(&dual));
        for spec in chip::CHIPS
            .iter()
            .filter(|s| s.hal_gen >= 300 && !s.has_flag(chip::CHIP_F_PSD_POWER))
        {
            checks!(sleep::supported(spec));
            let mut b = *spec; b.flags |= CHIP_F_FABRIC_BRIDGE | CHIP_F_DUAL_ASC;
            checks!(!sleep::supported(&b));
            let mut no_prep = *spec; no_prep.flags &= !CHIP_F_M5_FW_PREP;
            checks!(!sleep::supported(&no_prep));
        }
        checks!(!sleep::supported(ok!(chip::lookup_by_id(0x8152))));
        eqs!(
            sleep::policy_flags(t8122) => sleep::SLEEP_F_CLASSIC | sleep::SLEEP_F_STRICT_RAISE_POLL,
            sleep::policy_flags(t6030) => sleep::SLEEP_F_CLASSIC | sleep::SLEEP_F_STRICT_RAISE_POLL,
            sleep::policy_flags(ok!(chip::lookup_by_id(0x8132))) =>
                sleep::SLEEP_F_CLASSIC | sleep::SLEEP_F_STRICT_RAISE_POLL
                    | sleep::SLEEP_F_BUSY_TOLERANT_LOWER,
            sleep::policy_flags(ok!(chip::lookup_by_id(0x8140))) =>
                sleep::SLEEP_F_DUAL_ASC | sleep::SLEEP_F_FABRIC_BRIDGE,
            sleep::policy_flags(ok!(chip::lookup_by_id(0x6050))) =>
                sleep::SLEEP_F_DUAL_ASC | sleep::SLEEP_F_COMMIT_RAISES,
            sleep::policy_flags(ok!(chip::select_t8142_for_opp_count(13))) =>
                sleep::SLEEP_F_DUAL_ASC | sleep::SLEEP_F_COMMIT_RAISES,
            sleep::policy_flags(ok!(chip::select_t8142_for_opp_count(14))) =>
                sleep::SLEEP_F_DUAL_ASC | sleep::SLEEP_F_COMMIT_RAISES,
            sleep::policy_flags(t6040) => sleep::SLEEP_F_PREPARE_DISABLE_AUTO,
            sleep::policy_flags(t6041) => sleep::SLEEP_F_PREPARE_DISABLE_AUTO,
        );
    }

    #[test]
    fn test_v26b123_status_b_recovery_offsets() {
        let t6040 = ok!(chip::lookup_by_id(0x6040));
        let t6041 = ok!(chip::lookup_by_id(0x6041));
        let neo = ok!(chip::lookup_by_id(0x8140));
        let m5 = ok!(chip::lookup_by_id(0x6050));
        eqs!(
            t6040_v26b123::STATUS_B_RECOVERY_INFO_OFF => 0x4298,
            t6040_v26b123::STATUS_B_FWCTL_STATE_OFF => 0x4ac0,
            t6040_v26b123::STATUS_B_FWCTL_RING_OFF => 0x4ac8,
            t6040_v26b123::STATUS_B_RECOVERY_EPOCH_OFF => 0x4ad0,
            t6040_v26b123::STATUS_B_RECOVERY_PHASE_OFF => 0x4ae0,
            fw::sksm_recovery_phase_off(t6040) => t6040_v26b123::STATUS_B_OFF + 0x4ae0,
            fw::sksm_recovery_phase_off(t6041) => t6040_v26b123::STATUS_B_OFF + 0x4ae0,
            fw::sksm_recovery_phase_off(neo) => 0x340 + 0x4900,
            fw::sksm_recovery_phase_off(m5) => 0x340 + 0x4ae0,
        );
    }

    #[test]
    fn test_stage_b_mmio_bounds() {
        let (classic, dual) = (ok!(chip::lookup_by_id(0x8132)), ok!(chip::lookup_by_id(0x8140)));
        let t8122 = ok!(chip::lookup_by_id(0x8122));
        let (m5, t8142) = (ok!(chip::lookup_by_id(0x6050)), ok!(chip::lookup_by_id(0x8142)));
        let (t6040, t6041) = (ok!(chip::lookup_by_id(0x6040)), ok!(chip::lookup_by_id(0x6041)));
        let (asc, fab) = ((regs::ASC_CPU_STATUS + 4) as u64, 0x0100_1000);
        let br = (regs::SGX_G17_BRIDGE_CTRL_1 + 4) as u64;
        let gate = (regs::SGX_G17_GATING_CTRL + 4) as u64;
        checks!(sleep::mmio_supported(classic, asc, fab),
                !sleep::mmio_supported(classic, asc - 1, fab),
                !sleep::mmio_supported(classic, asc, fab - 1), sleep::mmio_supported(dual, 0, br),
                !sleep::mmio_supported(dual, 0, br - 1), !sleep::mmio_supported(dual, asc, 0),
                sleep::mmio_supported(m5, 0, gate), !sleep::mmio_supported(m5, 0, gate - 1),
                sleep::mmio_supported(t8142, 0, gate), !sleep::mmio_supported(t8142, 0, gate - 1),
                sleep::mmio_supported(t6040, 0, gate), !sleep::mmio_supported(t6040, 0, gate - 1),
                sleep::mmio_supported(t6041, 0, gate), !sleep::mmio_supported(t6041, 0, gate - 1),
                sleep::mmio_supported(t8122, asc, 0), !sleep::mmio_supported(t8122, asc - 1, fab));
    }

    #[test]
    fn test_stage_a_dual_asc_order_and_failures() {
        use sleep::Asc::{Gfx, Gfx1};
        use sleep::WakeStep::*;
        use sleep::{CompleteAction as CA, StageAController as Ctl};
        use sleep::{StageAQuiescence as Q, StageAState as St};
        let quiet = Q { healthy: true, ..Default::default() };
        let mut ctl = Ctl::new();
        let generation = ok!(ctl.arm(ctl.can_restart(ok!(chip::lookup_by_id(0x8140))), quiet, 9));
        ok!(ctl.begin_prepare(true, quiet, 9));
        assert_eq!(sleep::STOP_ORDER, [Gfx, Gfx1]);
        let mut abort = ctl;
        abort.abort_prepare_before_commit();
        checks!(matches!(abort.state(), St::Armed { .. }));
        ok!(abort.begin_prepare(true, quiet, 9));
        assert_eq!(abort.on_complete(false, false, false, 9, false), CA::AbortedBeforeStop);
        checks!(abort.allows_open());
        for (ran, ok) in [(false, false), (true, false)] {
            let mut f = ctl;
            let act = f.on_complete(ran, ok, true, 10, false);
            checks!(matches!(act, CA::PinFailed { .. }), !f.allows_open());
        }
        assert_eq!(ctl.on_complete(true, true, true, 10, false), CA::WarmRestart { generation });
        let g17p = ok!(chip::lookup_by_id(0x8140));
        let expected = [
            Raise, Bridge, Auto, Pmp, Gating, Rings, Restart(Gfx1), Restart(Gfx),
            PowerOnDone(Gfx), PowerOnDone(Gfx1),
        ];
        for fail in 0..=expected.len() {
            let (mut attempt, mut seen, mut count) = (ctl, [None; 10], 0);
            let res = sleep::wake_sksm(g17p, |step| {
                if let Some(slot) = seen.get_mut(count) { *slot = Some(step); }
                count += 1;
                if count == fail + 1 { Err(EIO) } else { Ok(()) }
            });
            let n = (fail + 1).min(expected.len());
            eqs!(count => n, &seen[..n] => &expected.map(Some)[..n]);
            attempt.finish_restart(res.is_ok());
            if fail == expected.len() {
                eqs!(attempt.state() => St::Running, attempt.epoch() => 1);
            } else {
                checks!(matches!(attempt.state(), St::FailedPinned { .. }), !attempt.allows_open());
                assert_eq!(attempt.epoch(), 0);
            }
        }
        let m5_expected = [
            Raise, Auto, Pmp, Gating, Restart(Gfx1), Restart(Gfx),
            PowerOnDone(Gfx), PowerOnDone(Gfx1),
        ];
        for spec in [ok!(chip::lookup_by_id(0x6050)), ok!(chip::lookup_by_id(0x8142))] {
            let (mut m5_seen, mut m5_count) = ([None; 10], 0);
            ok!(sleep::wake_sksm(spec, |step| {
                if let Some(slot) = m5_seen.get_mut(m5_count) { *slot = Some(step); }
                m5_count += 1;
                Ok(())
            }));
            eqs!(m5_count => m5_expected.len(), &m5_seen[..m5_count] => &m5_expected.map(Some)[..]);
        }
        let v26_expected = [Raise, Auto, Pmp, Gating, Restart(Gfx)];
        for id in [0x6040, 0x6041] {
            let (mut v26_seen, mut v26_count) = ([None; 10], 0);
            ok!(sleep::wake_sksm(ok!(chip::lookup_by_id(id)), |step| {
                if let Some(slot) = v26_seen.get_mut(v26_count) { *slot = Some(step); }
                v26_count += 1;
                Ok(())
            }));
            eqs!(v26_count => v26_expected.len(),
                 &v26_seen[..v26_count] => &v26_expected.map(Some)[..]);
        }
    }

    #[test]
    fn test_stage_a_cached_pool_restart() {
        use CachedFamily::{Context, Descriptor, Qrec};
        let mut pool = fw::FwPoolInner::default();
        let (sizes, mut prev) = ([0xc000, 0xc000, fw::SKSM_RENDER_QUEUE_SIZE], [0; 3]);
        for cycle in 0..4 {
            for (i, fam) in [Context, Descriptor, Qrec].into_iter().enumerate() {
                checks!(pool.reserve_cached(fam, sizes[i]));
                pool.stats.allocated(fam, true);
                let va = ok!(pool.alloc_va(sizes[i]));
                if cycle != 0 { assert_eq!(va, prev[i]); }
                prev[i] = va;
                pool.retain(fw::RetainedFwObj::kunit_entry(fam, 17, true));
            }
            eqs!(pool.cached.total_objs => 3, pool.stats.qrec_retained => 1);
            let retained = pool.release_cached();
            eqs!(retained.len() => 3, pool.cached.total_objs => 0, pool.cached.qrec_count => 0,
                 pool.cached.ctx_count => 0, pool.cached.desc_bytes => 0,
                 pool.stats.qrec_fresh => 0, pool.stats.qrec_retained => 0,
                 pool.stats.ctx_retained => 0, pool.stats.desc_retained => 0);
            checks!(pool.cached.is_released(), !pool.reserve_cached(Qrec, sizes[2]));
            for (va, sz) in prev.into_iter().zip(sizes) { pool.return_va(va, sz); }
            pool.cached.reset();
            checks!(pool.take_qrec(u64::MAX, u64::MAX).is_none(),
                    pool.take_ctx(u64::MAX).is_none());
        }
    }

    #[test]
    fn test_stage_a_fabric_restore() {
        use core::cell::Cell;
        use sleep::FabricSnapshot;
        const BASE: usize = 0x0100_0000;
        const SIZE: u64 = 0x0100_1000;
        let spec = ok!(chip::lookup_by_id(0x8132));
        let (boot, mut captured) = (|off: usize| 0x8000_0000 | off as u32, 0);
        let snap = FabricSnapshot::capture(spec, SIZE, |off| { captured += 1; boot(off) });
        assert_eq!(captured, 29);
        let run = |is_lost: &dyn Fn(usize) -> bool| {
            let (mut w, mut n, mut r, last) = ([(0, 0); 5], 0, 0, Cell::new(None));
            snap.restore(
                spec, SIZE,
                |o| { r += 1; last.set(Some(o)); if is_lost(o) { 0 } else { boot(o) } },
                |o, v| { last.set(None); if let Some(s) = w.get_mut(n) { *s = (o, v); } n += 1; },
            );
            (r, n, w, last.get())
        };
        let lost = [BASE + 0x24c, BASE + 0x104, BASE + 0x600, BASE + 0xc00, BASE];
        let (r1, n1, w1, l1) = run(&|o| lost.contains(&o));
        let (r2, n2, w2, l2) = run(&|o| o == BASE + 0x600);
        let (r3, n3, _, _) = run(&|_| false);
        eqs!(n1 => lost.len(), w1 => lost.map(|o| (o, boot(o))), r1 => 30, l1 => Some(BASE),
             n2 => 1, w2[0] => (BASE + 0x600, boot(BASE + 0x600)), r2 => 30, l2 => Some(BASE),
             r3 => 29, n3 => 0);
    }

    #[test]
    fn test_stage_a_fabric_restore_guards() {
        use sleep::FabricSnapshot;
        let classic = ok!(chip::lookup_by_id(0x8132));
        let (g15s, g17p) = (ok!(chip::lookup_by_id(0x6030)), ok!(chip::lookup_by_id(0x8140)));
        let (size, mut reads, mut writes) = (0x0100_1000, 0, 0);
        let valid = FabricSnapshot::capture(classic, size, |_| 1);
        let (mut read, mut write) = (|_| { reads += 1; 0 }, |_, _| writes += 1);
        FabricSnapshot::EMPTY.restore(classic, size, &mut read, &mut write);
        for (spec, len) in [(classic, size - 1), (g15s, 0x0100_0000), (g17p, size)] {
            let inv = FabricSnapshot::capture(spec, len, &mut read);
            inv.restore(classic, size, &mut read, &mut write);
            valid.restore(spec, len, &mut read, &mut write);
        }
        eqs!(reads => 0, writes => 0);
    }

    #[test]
    fn test_stage_a_s2r_state_machine_and_aborts() {
        use sleep::{CompleteAction as CA, PrepareAction as PA, StageAController as Ctl};
        use sleep::{StageAQuiescence as Q, StageAState as St};
        let (quiet, mut ctl) = (Q { healthy: true, ..Q::default() }, Ctl::new());
        checks!(ctl.allows_open());
        eqs!(ctl.arm(false, quiet, 0) => Err(EOPNOTSUPP), ctl.state() => St::Running);
        for busy in [
            Q { open_files: 1, ..quiet }, Q { live_vms: 1, ..quiet },
            Q { active_kicks: 1, ..quiet }, Q { quarantined_classic_comp: 1, ..quiet },
            Q { quarantined_classic_render: 1, ..quiet }, Q { quarantined_sksm_comp: 1, ..quiet },
            Q { quarantined_sksm_render: 1, ..quiet }, Q { held_kills: 1, ..quiet },
            Q { address_space_leaked: true, ..quiet }, Q { recovery_active: true, ..quiet },
            Q { healthy: false, ..quiet }, Q { stopped: true, ..quiet },
        ] {
            eqs!(ctl.arm(true, busy, 0) => Err(EBUSY), ctl.state() => St::Running);
            checks!(ctl.allows_open());
        }
        eqs!(ctl.begin_prepare(true, quiet, 0) => Err(EBUSY),
             ctl.begin_prepare(false, quiet, 0) => Ok(PA::SkipNonFirmware));
        checks!(ctl.holds_genpd_noirq(false));
        let gen1 = ok!(ctl.arm(true, quiet, 5));
        let st1 = ctl.state();
        checks!(!ctl.allows_open(),
                matches!(st1, St::Armed { generation: g, pre_resume_count: 5 } if g == gen1));
        eqs!(ctl.begin_prepare(false, quiet, 5) => Err(EBUSY),
             ctl.cancel() => Ok(()), ctl.state() => St::Running);
        checks!(ctl.allows_open());
        let gen2 = ok!(ctl.arm(true, quiet, 5));
        eqs!(ctl.begin_prepare(true, quiet, 5) => Ok(PA::ArmCommitStop { generation: gen2 }));
        checks!(ctl.holds_genpd_noirq(true));
        eqs!(ctl.cancel() => Err(EBUSY),
             ctl.on_complete(false, false, false, 5, false) => CA::AbortedBeforeStop,
             ctl.state() => St::Running, ctl.restart_count() => 0);
        checks!(ctl.allows_open());
        let _ = ok!(ctl.arm(true, quiet, 5));
        checks!(ctl.begin_prepare(true, quiet, 5).is_ok());
        ctl.abort_prepare_before_commit();
        checks!(matches!(ctl.state(), St::Armed { .. }));
        assert_eq!(ctl.cancel(), Ok(()));
        let gen3 = ok!(ctl.arm(true, quiet, 5));
        eqs!(ctl.begin_prepare(true, quiet, 5) => Ok(PA::ArmCommitStop { generation: gen3 }),
             ctl.on_complete(true, true, true, 6, false) => CA::WarmRestart { generation: gen3 });
        checks!(!ctl.allows_open());
        ctl.finish_restart(true);
        eqs!(ctl.state() => St::Running, ctl.restart_count() => 1, ctl.epoch() => 1);
        checks!(ctl.allows_open());
        let gen4 = ok!(ctl.arm(true, quiet, 6));
        checks!(ctl.begin_prepare(true, quiet, 6).is_ok());
        assert_eq!(ctl.on_complete(true, true, true, 7, true), CA::DeferDarkWake);
        checks!(matches!(ctl.state(), St::Stopped { .. }));
        assert_eq!(ctl.begin_prepare(true, quiet, 7), Ok(PA::KeepParked));
        let (mut failed, mut aborted, parked) = (ctl, ctl, ctl);
        failed.park_failed();
        checks!(matches!(failed.state(), St::FailedPinned { .. }));
        eqs!(failed.cancel() => Err(EBUSY),
             aborted.on_complete(false, false, false, 7, false)
                 => CA::WarmRestart { generation: gen4 },
             ctl.on_complete(false, false, true, 8, false) => CA::WarmRestart { generation: gen4 });
        aborted.finish_restart(true);
        eqs!(aborted.state() => St::Running, aborted.restart_count() => 2);
        checks!(aborted.allows_open());
        for (via_fw, post) in [(true, 6), (false, 6), (false, 5)] {
            let mut stale = parked;
            eqs!(stale.on_complete(false, false, via_fw, post, false)
                     => CA::PinFailed { reason: "no_physical_wake" });
            checks!(!stale.allows_open());
        }
        ctl.finish_restart(true);
        assert_eq!(ctl.restart_count(), 2);
        let mut multi = Ctl::new();
        let gen_m = ok!(multi.arm(true, quiet, 0));
        eqs!(multi.begin_prepare(true, quiet, 0) => Ok(PA::ArmCommitStop { generation: gen_m }),
             multi.on_complete(true, true, true, 1, true) => CA::DeferDarkWake,
             multi.begin_prepare(true, quiet, 1) => Ok(PA::KeepParked),
             multi.on_complete(false, false, true, 2, true) => CA::DeferDarkWake,
             multi.begin_prepare(true, quiet, 2) => Ok(PA::KeepParked),
             multi.on_complete(false, false, false, 2, false)
                 => CA::WarmRestart { generation: gen_m });
        multi.finish_restart(true);
        eqs!(multi.state() => St::Running, multi.restart_count() => 1);
        let armed_prep = |c| {
            let mut x = Ctl::new();
            checks!(x.arm(true, quiet, c).is_ok(), x.begin_prepare(true, quiet, c).is_ok());
            x
        };
        for dark in [false, true] {
            for (via_fw, post) in [(true, 10), (false, 11), (false, 10)] {
                let mut ctl_ab = armed_prep(10);
                eqs!(ctl_ab.on_complete(true, true, via_fw, post, dark)
                         => CA::PinFailed { reason: "no_physical_wake" },
                     ctl_ab.cancel() => Err(EBUSY), ctl_ab.arm(true, quiet, 11) => Err(EBUSY));
                checks!(!ctl_ab.allows_open());
            }
        }
        for dark in [false, true] {
            let mut ce = armed_prep(10);
            eqs!(ce.on_complete(true, false, true, 11, dark)
                     => CA::PinFailed { reason: "commit_stop_failed" },
                 ce.begin_prepare(true, quiet, 11) => Err(EBUSY));
            checks!(!ce.allows_open());
        }
        // Parked by a dark wake, and the sleep after it failed before `.prepare`: restarted once
        // the suspend is over, although that attempt saw no firmware resume of its own.
        let mut dw = armed_prep(10);
        checks!(!dw.is_parked());
        eqs!(dw.on_complete(true, true, true, 11, true) => CA::DeferDarkWake);
        checks!(dw.is_parked(), matches!(dw.on_complete(false, false, false, 11, false),
                                         CA::WarmRestart { .. }), !dw.is_parked());
        dw.finish_restart(true);
        eqs!(dw.state() => St::Running);
        let mut wf = armed_prep(10);
        checks!(matches!(wf.on_complete(true, true, true, 11, false), CA::WarmRestart { .. }));
        wf.finish_restart(false);
        checks!(matches!(wf.state(), St::FailedPinned { reason: "warm_restart_failed" }),
                !wf.allows_open());
        // The GPU is lost, but the Mac still sleeps lightly instead of not at all.
        checks!(wf.vetoes_deep(sleep::can_stop_for_deep(true, false, true)));
        eqs!(wf.begin_prepare(false, quiet, 11) => Ok(PA::SkipNonFirmware),
             wf.begin_prepare(true, quiet, 11) => Err(EBUSY),
             wf.on_complete(false, false, false, 11, false) => CA::Noop);
        checks!(matches!(wf.state(), St::FailedPinned { .. }), !wf.allows_open());
    }

    #[test]
    fn test_stage_c_classic_live_client_s2r() {
        use sleep::{CompleteAction as CA, PrepareAction as PA, StageAController as Ctl};
        use sleep::{StageAQuiescence as Q, StageAState as St};
        let t6030 = ok!(chip::lookup_by_id(0x6030));
        checks!(sleep::live_clients_supported(ok!(chip::lookup_by_id(0x8132))),
                sleep::live_clients_supported(ok!(chip::lookup_by_id(0x8140))),
                sleep::live_clients_supported(ok!(chip::lookup_by_id(0x8122))),
                !sleep::live_clients_supported(ok!(chip::lookup_by_id(0x6031))),
                sleep::live_clients_supported(t6030),
                sleep::mmio_supported(t6030, (regs::ASC_CPU_STATUS + 4) as u64, 0x100_0000),
                !sleep::mmio_supported(t6030, (regs::ASC_CPU_STATUS + 4) as u64, 0xd7_fff8));
        /* Prepare-stop S2R: SRAM save/partial-restore, genpd not held, a real wake restarts. */
        let sram = ok!(t6030.sleep_sram);
        let mut mem = [0u64; 4];
        let small = chip::SleepSram { offset: 0x10, save_len: 32, restore_len: 16 };
        let snap = ok!(sleep::SramSnapshot::save(0x40, small, |off| (off as u64) + 1));
        ok!(snap.restore(0x40, small, |off, val| mem[(off - 0x10) / 8] = val));
        eqs!(mem => [0x11, 0x19, 0, 0]);
        checks!(sram.is_valid(0x100_0000), !sram.is_valid(0xd7_fff8));
        let mut pctl = Ctl::new();
        let live_q = Q { open_files: 2, live_vms: 1, healthy: true, ..Default::default() };
        eqs!(pctl.begin_prepare_live(true, live_q, 9, true)
                 => Ok(PA::ArmCommitStop { generation: 1 }));
        checks!(!pctl.holds_genpd_noirq_for(true, true), pctl.holds_genpd_noirq_for(false, true));
        assert_eq!(pctl.on_complete_for(true, true, true, 10, false, true),
                   CA::WarmRestart { generation: 1 });
        pctl.finish_restart(true);
        eqs!(pctl.state() => St::Running, pctl.restart_count() => 1);
        for s in chip::CHIPS.iter().filter(|s| s.is_m5_family()) {
            eqs!(sleep::live_clients_supported(s) => sleep::supported(s));
        }
        checks!(sleep::live_clients_supported(ok!(chip::lookup_by_id(0x6050))),
                sleep::live_clients_supported(ok!(chip::select_t8142_for_opp_count(13))),
                sleep::live_clients_supported(ok!(chip::select_t8142_for_opp_count(14))),
                sleep::live_clients_supported(ok!(chip::lookup_by_id(0x6040))),
                !sleep::live_clients_supported(ok!(chip::lookup_by_id(0x6041))));
        let live = Q { open_files: 6, live_vms: 2, healthy: true, ..Default::default() };
        checks!(!live.is_quiescent(), live.is_quiescent_live());
        let mut ctl = Ctl::new();
        let prep1 = ctl.begin_prepare_live(true, live, 4, true);
        let st1 = ctl.state();
        eqs!(prep1 => Ok(PA::ArmCommitStop { generation: 1 }));
        checks!(matches!(st1, St::Quiesced { generation: 1, pre_resume_count: 4, auto_live: true }),
                !ctl.allows_open(), ctl.holds_genpd_noirq(true));
        assert_eq!(ctl.on_complete(true, true, true, 5, false), CA::WarmRestart { generation: 1 });
        ctl.finish_restart(true);
        eqs!(ctl.state() => St::Running, ctl.restart_count() => 1, ctl.epoch() => 1);
        checks!(ctl.allows_open());
        for busy in [
            Q { active_kicks: 1, ..live }, Q { quarantined_classic_render: 1, ..live },
            Q { address_space_leaked: true, ..live }, Q { recovery_active: true, ..live },
        ] {
            checks!(!busy.is_quiescent_live());
            eqs!(ctl.begin_prepare_live(true, busy, 5, true) => Err(EBUSY),
                 ctl.state() => St::Running, ctl.last_outcome() => "refused_busy");
        }
        /* Firmware killed two of three contexts. The third graph still refuses the sleep. */
        let some = Q {
            quarantined_sksm_comp: 2, quarantined_sksm_render: 1, settled_sksm: 2, ..live
        };
        let settled = Q { settled_sksm: 3, ..some };
        eqs!(some.quarantined_total() => 3, some.unsettled_total() => 1,
             ctl.begin_prepare_live(true, some, 5, true) => Err(EBUSY),
             settled.quarantined_total() => 3, settled.unsettled_total() => 0);
        checks!(!Q { held_kills: 1, ..settled }.is_quiescent_live(),
                !Q { quarantined_classic_comp: 1, ..settled }.is_quiescent_live(),
                settled.is_quiescent_live(),
                !Q { open_files: 0, live_vms: 0, ..settled }.is_quiescent());
        checks!(ctl.begin_prepare_live(true, settled, 5, true).is_ok());
        ctl.abort_prepare_before_commit();
        assert_eq!(ctl.state(), St::Running);
        checks!(ctl.allows_open(), ctl.begin_prepare_live(true, live, 5, true).is_ok());
        eqs!(ctl.on_complete(false, false, false, 5, false) => CA::AbortedBeforeStop,
             ctl.state() => St::Running);
        checks!(ctl.allows_open(), ctl.begin_prepare_live(true, live, 5, true).is_ok(),
                ctl.is_auto_live());
        assert_eq!(ctl.on_complete(true, true, true, 6, true), CA::DeferDarkWake);
        checks!(ctl.is_auto_live());
        assert_eq!(ctl.begin_prepare_live(true, live, 6, true), Ok(PA::KeepParked));
        checks!(
            ctl.is_auto_live(),
            matches!(ctl.on_complete(false, false, true, 7, false), CA::WarmRestart { .. })
        );
        ctl.finish_restart(true);
        checks!(!ctl.is_auto_live());
        eqs!(ctl.state() => St::Running,
             ctl.begin_prepare_live(false, live, 7, true) => Ok(PA::SkipNonFirmware),
             ctl.begin_prepare_live(true, live, 7, false) => Err(EBUSY),
             ctl.last_outcome() => "refused_unarmed",
             ctl.begin_prepare_live(true, live, 7, true) => Ok(PA::ArmCommitStop { generation: 5 }),
             ctl.on_complete(true, true, true, 8, true) => CA::DeferDarkWake,
             ctl.begin_prepare_live(true, live, 8, true) => Ok(PA::KeepParked));
        ctl.park_failed();
        checks!(matches!(ctl.state(), St::FailedPinned { reason: "park_failed" }),
                !ctl.allows_open());
        eqs!(ctl.begin_prepare_live(true, live, 8, true) => Err(EBUSY));
    }

    /// Firmware stopped in `.prepare` comes back only from a real wake (T6030). A refused sleep has
    /// none, so the GPU stays parked until a later sleep brings one.
    #[test]
    fn test_refused_sleep_parks_prepare_stop() {
        use sleep::{CompleteAction as CA, PrepareAction as PA, StageAController as Ctl};
        use sleep::{StageAQuiescence as Q, StageAState as St};
        let live = Q { open_files: 2, live_vms: 1, healthy: true, ..Default::default() };
        let stopped = || {
            let mut c = Ctl::new();
            checks!(c.begin_prepare_live(true, live, 9, true).is_ok());
            c
        };
        let refused = || {
            let mut c = stopped();
            eqs!(c.on_complete_for(true, true, false, 9, false, true) => CA::ParkRefused);
            c
        };

        let mut ctl = refused();
        checks!(matches!(ctl.state(), St::Stopped { refused: true, pre_resume_count: 9, .. }),
                !ctl.allows_open(), !ctl.holds_genpd_noirq_for(true, true));
        eqs!(ctl.last_outcome() => "sleep_refused", ctl.restart_count() => 0);
        /* The end of this suspend is no reason to restart, unlike after a dark wake. */
        checks!(!ctl.is_parked());
        /* Neither s2idle nor hibernation restarts the firmware: `.prepare` refuses both. */
        eqs!(ctl.begin_prepare_live(false, live, 9, false) => Err(EBUSY),
             ctl.arm(true, Q { healthy: true, ..Default::default() }, 9) => Err(EBUSY),
             ctl.cancel() => Err(EBUSY));
        checks!(!ctl.vetoes_deep(false));

        /* Refused again, also with a stale dark-wake flag: still no wake. */
        for dark in [false, true] {
            eqs!(ctl.begin_prepare_live(true, live, 9, true) => Ok(PA::KeepParked),
                 ctl.on_complete_for(false, false, false, 9, dark, true) => CA::ParkRefused);
            checks!(!ctl.is_parked());
        }

        /* A real wake restarts, at once or later. The count reads 0 without the boot mailbox. */
        for post in [10, 0] {
            let (mut first, mut later) = (stopped(), ctl);
            eqs!(first.on_complete_for(true, true, true, post, false, true)
                     => CA::WarmRestart { generation: 1 },
                 later.begin_prepare_live(true, live, 9, true) => Ok(PA::KeepParked),
                 later.on_complete_for(false, false, true, post, false, true)
                     => CA::WarmRestart { generation: 1 });
            later.finish_restart(true);
            eqs!(later.state() => St::Running, later.restart_count() => 1);
            checks!(later.allows_open());
        }

        /*
         * A dark wake is a real one. If the sleep after it is refused, before or after `.prepare`,
         * the firmware restarts.
         */
        eqs!(ctl.begin_prepare_live(true, live, 9, true) => Ok(PA::KeepParked),
             ctl.on_complete_for(false, false, true, 10, true, true) => CA::DeferDarkWake);
        checks!(ctl.is_parked());
        for (prepared, post) in [(false, 10), (true, 10), (true, 0)] {
            let mut dark = ctl;
            if prepared {
                eqs!(dark.begin_prepare_live(true, live, 10, true) => Ok(PA::KeepParked));
            }
            eqs!(dark.on_complete_for(false, false, false, post, false, true)
                     => CA::WarmRestart { generation: 1 });
        }

        /* Not parked: a stop that failed, and a domain that does not come back. */
        let (mut bad_stop, mut bad_power) = (stopped(), refused());
        eqs!(bad_stop.on_complete_for(true, false, false, 9, false, true)
                 => CA::PinFailed { reason: "commit_stop_failed" });
        bad_power.park_failed();
        eqs!(bad_power.state() => St::FailedPinned { reason: "park_failed" });

        /* A stop at the commit is past every refusal, so no wake after it is still an error. */
        for (via_fw, post) in [(false, 9), (true, 9), (false, 10)] {
            let mut commit = stopped();
            eqs!(commit.on_complete_for(true, true, via_fw, post, false, false)
                     => CA::PinFailed { reason: "no_physical_wake" });
        }
    }

    #[test]
    fn test_kick_gate_during_sleep() {
        use fw::{kick_gate_sleep_step as s, AtSleep as A, KickGateStep as K};
        for drained in [false, true] {
            for refused in [false, true] {
                eqs!(s(false, drained, refused, A::Leave) => K::Enter,
                     s(false, drained, refused, A::Wait) => K::Enter,
                     s(false, drained, refused, A::ServeDrain) => K::Enter);
            }
            eqs!(s(true, drained, false, A::Leave) => K::Keep,
                 s(true, drained, false, A::Wait) => K::Wait);
            // Parked by a refused sleep: work fails, instead of waiting for a sleep.
            eqs!(s(true, drained, true, A::Leave) => K::Refuse,
                 s(true, drained, true, A::Wait) => K::Refuse,
                 s(true, drained, true, A::ServeDrain) => K::Refuse);
        }
        // The drain waits for a render that waits for its tiler memory reply.
        eqs!(s(true, false, false, A::ServeDrain) => K::Enter,
             s(true, true, false, A::ServeDrain) => K::Keep);
    }

    /// The first release times out while a recovery starts: no second one may follow it.
    #[test]
    fn test_pool_owner_pass_stops_for_a_recovery() {
        use core::cell::Cell;
        let recovering = Cell::new(false);
        let mut owners = kbuf!(25);
        let mut releases = 0;
        queue::for_each_pool_owner(&mut owners, || recovering.get(), |_, _| {
            releases += 1;
            recovering.set(true);
            true
        });
        eqs!(releases => 1, owners.len() => 25);

        /* Without one, every entry is visited once, also when entries go. */
        recovering.set(false);
        let mut owners = kbuf!(0);
        for n in 0u8..5 { ok!(owners.push(n, GFP_KERNEL)); }
        let mut seen = 0u32;
        queue::for_each_pool_owner(&mut owners, || recovering.get(), |owners, i| {
            let n = owners[i];
            seen += 1u32 << (4 * n);
            if n % 2 == 0 { let _ = owners.swap_remove(i); }
            n % 2 != 0
        });
        eqs!(seen => 0x11111, owners.len() => 2);
    }

    #[test]
    fn test_sleep_drain_waits_while_jobs_finish() {
        use crate::sleep::DrainWait;
        // `jobs` of `job_ms` each, one after the other: how long the sleep waits, and whether
        // the GPU is done by then.
        let run = |jobs: usize, job_ms: u32| {
            let (mut w, mut t) = (DrainWait::new(), 0);
            loop {
                let left = jobs.saturating_sub((t / job_ms) as usize);
                if left == 0 { return (t, true); }
                if !w.keep_waiting(left, 5) { return (w.waited_ms(), false); }
                t += 5;
            }
        };
        eqs!(run(1, 120) => (120, true), run(25, 120) => (3_000, true),
             run(64, 120) => (7_680, true), run(1, 2_900) => (2_900, true));
        checks!(!run(1, 60_000).1, run(1, 60_000).0 <= DrainWait::STALL_MS + 5,
                run(64, 1_000) == (DrainWait::LIMIT_MS, false));
    }

    #[test]
    fn test_hibernation_lifecycle_and_fail_safe_containment() {
        use sleep::{
            hib_freeze_action, hib_holds_genpd_noirq, hib_restore_action, hib_thaw_action,
            HibFreezeAction as FA, HibRestoreAction as RA, HibState as HS,
        };
        eqs!(
            HS::from_u8(0) => HS::Running,
            HS::from_u8(1) => HS::Frozen,
            HS::from_u8(2) => HS::Contained,
            HS::from_u8(99) => HS::Running,
            hib_freeze_action(HS::Running, true) => FA::Quiesce,
            hib_freeze_action(HS::Running, false) => FA::Noop,
            hib_freeze_action(HS::Frozen, true) => FA::Noop,
            hib_freeze_action(HS::Contained, true) => FA::Noop,
            hib_freeze_action(HS::Contained, false) => FA::Noop,
            hib_thaw_action(HS::Frozen, true) => RA::ThawInPlace,
            hib_thaw_action(HS::Frozen, false) => RA::Noop,
            hib_thaw_action(HS::Contained, true) => RA::Noop,
            hib_thaw_action(HS::Running, true) => RA::Noop,
            /* Only restored_cold == 0 thaws in-place; >0 and -ENODATA fail safe as cold. */
            hib_restore_action(HS::Frozen, 0, true) => RA::ThawInPlace,
            hib_restore_action(HS::Frozen, 0, false) => RA::Noop,
            hib_restore_action(HS::Frozen, 1, true) => RA::ContainCold,
            hib_restore_action(HS::Frozen, -(kernel::bindings::ENODATA as i32), true)
                => RA::ContainCold,
            hib_restore_action(HS::Running, 1, true) => RA::ContainCold,
            hib_restore_action(HS::Contained, 0, true) => RA::ContainCold,
            hib_restore_action(HS::Contained, 1, false) => RA::ContainCold,
        );
        checks!(
            hib_holds_genpd_noirq(HS::Frozen, true),
            !hib_holds_genpd_noirq(HS::Frozen, false),
            !hib_holds_genpd_noirq(HS::Running, true),
            !hib_holds_genpd_noirq(HS::Contained, true),
            !hib_holds_genpd_noirq(HS::Contained, false),
        );
    }

    #[test]
    fn test_t6031_g15c_initdata_and_regmap() {
        let spec = ok!(chip::lookup_by_id(0x6031));
        assert_eq!(spec.gpu_gen, 15);
        assert_eq!(spec.gpu_variant, 'C' as u32);
        assert!(spec.is_classic());
        assert!(spec.is_classic_g15());
        assert!(spec.is_multicluster_host_block());
        assert_eq!(spec.max_tile_buffer_bytes, 32768);
        assert_eq!(spec.max_mesh_workgroups, 0);
        assert!(!ring::render_ray(spec));
        assert_eq!(spec.classic_compute_seeds(), 32768);
        assert_eq!(spec.classic_compute_ctx_bytes(), 0x80000);
        let prof = abi::select_profile(spec, None);
        assert_eq!(abi::root_version_word(spec, prof), 0x0c8a_836f_0496_04b8);
        assert_eq!(spec.classic_layout().power_alloc_bytes, 0xc000);

        let mut opp = chip::OppTable::load(core::ptr::null_mut(), false, 720);
        opp.count = 9;
        opp.tables = 4;
        for i in 0..9 {
            opp.freq_mhz[i] = if i == 0 { 0 } else { 300 + (i as u32) * 120 };
            opp.main_aux_freq_mhz[i] = opp.freq_mhz[i];
            for t in 0..4 {
                opp.cluster_volt_mv[t][i] = 600 + (i as u32) * 20 + (t as u32) * 5;
                opp.cluster_sram_mv[t][i] = 720 + (i as u32) * 15 + (t as u32) * 3;
            }
            opp.volt_mv[i] = opp.cluster_volt_mv[0][i];
            opp.sram_mv[i] = opp.cluster_sram_mv[0][i];
        }
        opp.cs_dies = 1;
        opp.cs_count = 4;
        opp.cs_sram_floor_mv[0] = 750;
        for i in 0..4 {
            opp.cs_freq_mhz[i] = 400 + (i as u32) * 200;
            opp.cs_volt_mv[0][i] = 650 + (i as u32) * 50;
        }
        opp.afr_dies = 1;
        opp.afr_count = 3;
        opp.afr_sram_floor_mv[0] = 760;
        for i in 0..3 {
            opp.afr_freq_mhz[i] = 500 + (i as u32) * 250;
            opp.afr_volt_mv[0][i] = 700 + (i as u32) * 60;
        }
        opp.memory_controllers = 8;
        /* Non-default machine power-sampling period (10 ms @ 24 MHz, 200 ms TC -> 20 samples). */
        opp.power_sample_clks = 240_000;
        opp.avg_power_filter_tc_ms = 200;

        /* Fabric validation accepts full 4-cluster + CS/AFR + 8-MCC + power sampling ADT and
         * rejects missing/invalid tables, row overflows, or absent/too-short power sampling. */
        assert!(initdata::validate_classic_fabric(spec, &opp, 40));
        let mut check_bad = |mutate: fn(&mut chip::OppTable), restore: fn(&mut chip::OppTable)| {
            mutate(&mut opp);
            assert!(!initdata::validate_classic_fabric(spec, &opp, 40));
            restore(&mut opp);
        };
        check_bad(|o| o.tables = 1, |o| o.tables = 4);
        check_bad(|o| o.count = 12, |o| o.count = 9);
        check_bad(|o| o.cs_count = 0, |o| o.cs_count = 4);
        check_bad(|o| o.memory_controllers = 6, |o| o.memory_controllers = 8);
        check_bad(|o| o.power_sample_clks = 0, |o| o.power_sample_clks = 240_000);
        check_bad(|o| o.avg_power_filter_tc_ms = 0, |o| o.avg_power_filter_tc_ms = 200);
        check_bad(|o| o.avg_power_filter_tc_ms = 10, |o| o.avg_power_filter_tc_ms = 200);

        let rd32 = |b: &[u8], off: usize| -> u32 {
            u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
        };
        let rd64 = |b: &[u8], off: usize| -> u64 {
            u64::from_le_bytes([
                b[off],
                b[off + 1],
                b[off + 2],
                b[off + 3],
                b[off + 4],
                b[off + 5],
                b[off + 6],
                b[off + 7],
            ])
        };
        let mk_buf = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(),
            gpu_va,
            size: v.len(),
            pages_ptr: core::ptr::null(),
            nr_pages: 0,
        };

        let mut root: KVVec<u8> = ok!(KVVec::with_capacity(prof.initdata_root_size, GFP_KERNEL));
        ok!(root.resize(prof.initdata_root_size, 0, GFP_KERNEL));
        let mut bundle: KVVec<u8> = ok!(KVVec::with_capacity(0x8000, GFP_KERNEL));
        ok!(bundle.resize(0x8000, 0, GFP_KERNEL));
        let mut priv_c: KVVec<u8> = ok!(KVVec::with_capacity(
            initdata::CLASSIC_PRIV_CLUSTER_SIZE,
            GFP_KERNEL
        ));
        ok!(priv_c.resize(initdata::CLASSIC_PRIV_CLUSTER_SIZE, 0, GFP_KERNEL));
        let mut hwdata_b: KVVec<u8> = ok!(KVVec::with_capacity(
            spec.classic_layout().power_alloc_bytes,
            GFP_KERNEL
        ));
        ok!(hwdata_b.resize(spec.classic_layout().power_alloc_bytes, 0, GFP_KERNEL));
        let mut policy: KVVec<u8> = ok!(KVVec::with_capacity(0x4000, GFP_KERNEL));
        ok!(policy.resize(0x4000, 0, GFP_KERNEL));

        let bva = 0xffff_fc20_0012_c000u64;
        let pva = 0xffff_fc20_0013_8000u64;
        let mut data = initdata::InitData {
            profile: prof,
            root: mk_buf(&mut root, 0xffff_fc20_0010_0000),
            region_a: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0010_8000,
                ..initdata::FwBuf::empty()
            },
            fwctl: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0011_0000,
                ..initdata::FwBuf::empty()
            },
            log_buf: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0011_8000,
                size: initdata::CLASSIC_LOG_BUF_SIZE,
                ..initdata::FwBuf::empty()
            },
            bundle: mk_buf(&mut bundle, bva),
            priv_cluster: mk_buf(&mut priv_c, pva),
            hwdata_b: mk_buf(&mut hwdata_b, 0xffff_fc20_0023_c000),
            policy: mk_buf(&mut policy, 0xffff_fc20_0024_8000),
            qos: initdata::FwBuf::empty(),
            zero_page: initdata::FwBuf::empty(),
            pb_desc: initdata::FwBuf::empty(),
            page_pool_desc: initdata::FwBuf::empty(),
            comp_ring0: initdata::FwBuf::empty(),
            comp_ring1: initdata::FwBuf::empty(),
            lower_uma: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0025_0000,
                ..initdata::FwBuf::empty()
            },
            lower_param: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0025_c000,
                ..initdata::FwBuf::empty()
            },
            pri_ctrl_state: core::ptr::null_mut(),
            sec_ctrl_state: core::ptr::null_mut(),
            pri_devctl_ring: core::ptr::null_mut(),
            sec_devctl_ring: core::ptr::null_mut(),
            event_state: core::ptr::null_mut(),
            event_ring: core::ptr::null_mut(),
            sec_event_state: core::ptr::null_mut(),
            sec_event_ring: core::ptr::null_mut(),
            work_states: [core::ptr::null_mut(); 12],
            work_rings: [core::ptr::null_mut(); 12],
            ready_ctrl_word: core::ptr::null_mut(),
            pri_devctl_prod: 0,
        };

        // SAFETY: `bundle` is exclusively owned by this test.
        initdata::populate_mmio_regmap(spec, 0x04_0800_0000, None, unsafe {
            data.bundle.as_mut_slice()
        });
        initdata::populate_classic_bundle(spec, 0x04_0800_0000, None, &opp, 40, &mut data);

        /* Verify ROOT version word. */
        assert_eq!(rd64(&root, 0x00), 0x0c8a_836f_0496_04b8);

        /* Verify MMIO regmap: slot 3 (8 MCC banks = 0xc0000 / 0x18000), slot 18 (AFR), slot 45 (0xe1c000),
         * and empty RW slots 20 and 48. */
        let esz = core::mem::size_of::<abi::FwRegmapEntry>();
        assert_eq!(rd64(&bundle, 0x640 + 3 * esz), 0x2_201c_4000);
        assert_eq!(rd32(&bundle, 0x640 + 3 * esz + 0x10), 8 * 0x18000);
        assert_eq!(rd32(&bundle, 0x640 + 3 * esz + 0x14), 0x18000);
        assert_eq!(rd64(&bundle, 0x640 + 18 * esz), 0x04_08eb_4000);
        assert_eq!(rd64(&bundle, 0x640 + 22 * esz), 0x04_0900_0000);
        assert_eq!(rd64(&bundle, 0x640 + 45 * esz), 0x04_08e1_c000);
        assert_eq!(rd32(&bundle, 0x640 + 20 * esz + 0x20), 2);
        assert_eq!(rd32(&bundle, 0x640 + 48 * esz + 0x20), 2);

        /* Verify MAIN: 40 core slots at 0x0fc0+0x11c, power-up topology at 0x0f88+0x11c = 0x10a4,
         * 4-lane voltages (lanes 0..3 distinct, lane 4 falls back to lane 0), CS @ 0x1b64, AFR @ 0x1cac. */
        assert_eq!(rd32(&bundle, 0x0fc0 + 0x11c), 40);
        assert_eq!(rd32(&bundle, 0x10a4), 40);
        assert_eq!(rd64(&bundle, 0x10a8), 0xff);
        for lane in 0..4usize {
            assert_eq!(
                rd32(&bundle, 0x1008 + 0x11c + (2 * 16 + lane) * 4),
                opp.cluster_volt_mv[lane][2]
            );
            assert_eq!(
                rd32(&bundle, 0x1408 + 0x11c + (2 * 16 + lane) * 4),
                opp.cluster_sram_mv[lane][2]
            );
        }
        assert_eq!(
            rd32(&bundle, 0x1008 + 0x11c + (2 * 16 + 4) * 4),
            opp.cluster_volt_mv[0][2]
        );
        /* CS table at 0x1b64: top = 3, state 0 = 400 MHz, 650 mV, SRAM max(650, 750) = 750 mV. */
        assert_eq!(rd32(&bundle, 0x1b64), 3);
        assert_eq!(rd32(&bundle, 0x1b64 + 4), 3);
        assert_eq!(rd32(&bundle, 0x1b64 + 0x08), 400);
        assert_eq!(rd32(&bundle, 0x1b64 + 0x48), 650);
        assert_eq!(rd32(&bundle, 0x1b64 + 0xc8), 750);
        /* AFR table at 0x1cac: top = 2, state 2 = 1000 MHz, 820 mV, SRAM max(820, 760) = 820 mV. */
        assert_eq!(rd32(&bundle, 0x1cac), 2);
        assert_eq!(rd32(&bundle, 0x1cac + 0x08 + 2 * 4), 1000);
        assert_eq!(rd32(&bundle, 0x1cac + 0x48 + 2 * 8), 820);
        assert_eq!(rd32(&bundle, 0x1cac + 0xc8 + 2 * 8), 820);

        /* Verify GLOBALS tail shifted by +0x408 (0xe28+5+0x408 = 0x1235; policy 0xe31+0x408 = 0x1239). */
        assert_eq!(rd32(&policy, 0x0e28 + 5 + 0x408), 3);
        assert_eq!(rd32(&policy, 0x0e31 + 0x408), 1);
        assert_eq!(rd32(&policy, 0x0e31), 0);

        /* Verify POWER_PERFORMANCE: temp pointer at 0x3b50+0x48+0x1018 = 0x4bb0, ceiling behind
         * sensor mask (0x22b0+0x18), controller ceiling (0x2870+0x10+0x408, 0x2c88+0x28+0x408),
         * sampling words shifted by +0x408, and 0x279e untouched. */
        assert_eq!(rd64(&hwdata_b, 0x4bb0), pva + 0x140);
        assert_eq!(rd64(&hwdata_b, 0x3b98), 0);
        assert_eq!(rd32(&hwdata_b, 0x22b0 + 0x18), 800);
        assert_eq!(rd32(&hwdata_b, 0x2870 + 0x10 + 0x408), 800);
        assert_eq!(rd32(&hwdata_b, 0x2c88 + 0x28 + 0x408), 800);
        assert_eq!(rd32(&hwdata_b, 0x279e + 0x10), 0);
        assert_eq!(rd32(&hwdata_b, 0x04), 240_000);
        assert_eq!(rd32(&hwdata_b, 0x08), 240_000);
        assert_eq!(rd32(&hwdata_b, 0x2b48 + 0x408), 10_000);
        assert_eq!(rd32(&hwdata_b, 0x2c10 + 0x408), 10_000);
        assert_eq!(rd32(&hwdata_b, 0x2bbc + 0x408), initdata::f32_bits(10_000, 1));
        assert_eq!(rd32(&hwdata_b, 0x29e4 + 0x408), 20 * 4);
        assert_eq!(rd32(&hwdata_b, 0x29f0 + 0x408), initdata::f32_bits(19, 20));
        assert_eq!(rd32(&hwdata_b, 0x29f8 + 0x408), initdata::f32_bits(1, 20));
    }

    #[test]
    fn test_t6031_g15c_commands_and_handoff() {
        let spec = ok!(chip::lookup_by_id(0x6031));
        let cl = spec.classic_layout();

        /* Handoff contract accepts 27.2.x G15C with ascending 16 KiB-aligned kernel-half VAs
         * and rejects pre-27.2, wrong version, misaligned/non-ascending/low VAs, or wrong flags. */
        let h = ok!(cl.handoff.as_ref());
        let valid_vas = [
            0xffff_fc00_0000_0000,
            0xffff_fc00_0006_0000,
            0xffff_fc00_0018_c000,
        ];
        assert_eq!(h.property, c"apple,g16-handoff-version");
        assert!(abi::validate_classic_handoff(h, 2, [27, 2, 0], valid_vas, [0x1, 0x10, 0x0]));
        assert!(abi::validate_classic_handoff(
            h,
            2,
            [27, 2, 1],
            [0xffff_fc00_0000_4000, 0xffff_fc00_0008_0000, 0xffff_fc00_0020_0000],
            h.seg_flags
        ));
        assert!(!abi::validate_classic_handoff(h, 2, [14, 8, 3], valid_vas, h.seg_flags));
        assert!(!abi::validate_classic_handoff(h, 1, [27, 2, 0], valid_vas, h.seg_flags));
        assert!(!abi::validate_classic_handoff(
            h,
            2,
            [27, 2, 0],
            [valid_vas[0] + 0x1000, valid_vas[1], valid_vas[2]],
            h.seg_flags
        ));
        assert!(!abi::validate_classic_handoff(
            h,
            2,
            [27, 2, 0],
            [valid_vas[1], valid_vas[0], valid_vas[2]],
            h.seg_flags
        ));
        assert!(!abi::validate_classic_handoff(
            h,
            2,
            [27, 2, 0],
            [0x1_0000_0000, valid_vas[1], valid_vas[2]],
            h.seg_flags
        ));
        assert!(!abi::validate_classic_handoff(h, 2, [27, 2, 0], valid_vas, [0x1, 0x20, 0x0]));

        /* Compute command encoding uses G15C preempt tail (0x2980), 512 KiB context-store offsets,
         * PTC (0x60_0040_0020), and DUPM (0x3c0_0000_0140). */
        let mut buf = ok!(KVVec::with_capacity(0x1000, GFP_KERNEL));
        ok!(buf.resize(0x1000, 0, GFP_KERNEL));
        let p = cmd::ComputeEncodeParams {
            desc_low_va: 0x70_0100_0000,
            desc_fw_va: 0xffff_fc20_0050_0000,
            preempt_va: 0x70_0603_0000,
            context_store_gva: 0x70_0608_0000,
            is_g15s: true,
            classic: spec.classic,
            ..Default::default()
        };
        cmd::encode_classic_compute(&mut buf, None, &p);
        let reg_val = |reg: u32| -> Option<u64> {
            let count = u16::from_le_bytes([buf[0x728], buf[0x729]]) as usize;
            for i in 0..count {
                let off = 0x020 + i * 12;
                let r = u32::from_le_bytes([buf[off], buf[off + 1], buf[off + 2], buf[off + 3]]);
                if r == reg {
                    return Some(u64::from_le_bytes([
                        buf[off + 4],
                        buf[off + 5],
                        buf[off + 6],
                        buf[off + 7],
                        buf[off + 8],
                        buf[off + 9],
                        buf[off + 10],
                        buf[off + 11],
                    ]));
                }
            }
            None
        };
        assert_eq!(reg_val(0x1a4d0), Some(p.preempt_va + 0x2980));
        assert_eq!(reg_val(0x0a599), Some(0x60_0040_0020));
        assert_eq!(reg_val(0x0d411), Some(0x3c0_0000_0140));
        /* Context-store four offsets at StartCompute (seq @ 0x900) +0x188..+0x1a0. */
        let rd64 = |off: usize| -> u64 {
            u64::from_le_bytes([
                buf[off],
                buf[off + 1],
                buf[off + 2],
                buf[off + 3],
                buf[off + 4],
                buf[off + 5],
                buf[off + 6],
                buf[off + 7],
            ])
        };
        assert_eq!(rd64(0x900 + 0x188), p.context_store_gva);
        assert_eq!(rd64(0x900 + 0x190), p.context_store_gva + 0x3c400);
        assert_eq!(rd64(0x900 + 0x198), p.context_store_gva + 0x78800);
        assert_eq!(rd64(0x900 + 0x1a0), p.context_store_gva + 0x7a800);

        /* Base compute VA ranges carry 128 MiB pool + 4 MiB freelist + 512 KiB context store
         * below R_POOL_GVA (0x70_1000_0000); SCS context store carries 512 KiB. */
        let cr = vm::classic_compute_client_ranges(
            spec.classic_compute_seeds(),
            spec.classic_compute_preempt_bytes(),
            spec.classic_compute_ctx_bytes(),
        );
        assert_eq!(cr[0], (0x70_0400_0000, 0x0800_0000));
        assert_eq!(cr[1], (0x70_0c00_0000, 0x0040_0000));
        assert_eq!(cr[4].1, 0x8_0000);
        assert!(cr[4].0 + cr[4].1 <= 0x70_1000_0000);
        let r = vm::classic_scs_ranges_with_ctx(0, 8192, spec.classic_compute_ctx_bytes());
        assert_eq!(r[4], (0x70_b808_0000, 0x8_0000));
        assert_eq!(spec.classic_fs_uma_ptc(), 0x60_0040_0020);
        assert_eq!(
            ok!(chip::lookup_by_id(0x6030)).classic_fs_uma_ptc(),
            0x9f_0040_0020
        );
    }

    #[test]
    fn test_t6034_g15c_six_mcc_initdata() {
        let spec = ok!(chip::lookup_by_id(0x6034));
        assert_eq!(spec.gpu_gen, 15);
        assert_eq!(spec.gpu_variant, 'C' as u32);
        assert!(spec.is_classic());
        assert!(spec.is_classic_g15());
        assert!(spec.is_multicluster_host_block());
        assert_eq!(spec.max_tile_buffer_bytes, 32768);
        assert_eq!(spec.max_mesh_workgroups, 0);
        assert_eq!(spec.classic_compute_seeds(), 32768);
        assert_eq!(spec.classic_compute_ctx_bytes(), 0x80000);
        let prof = abi::select_profile(spec, None);
        assert_eq!(abi::root_version_word(spec, prof), 0x0c8a_836f_0496_04b8);
        let h = ok!(spec.classic_layout().handoff.as_ref());
        assert_eq!(h.property, c"apple,g16-handoff-version");
        assert_eq!(h.compat, Some([27, 2]));

        let mut opp = chip::OppTable::load(core::ptr::null_mut(), false, 720);
        opp.count = 9;
        opp.tables = 4;
        for i in 0..9 {
            opp.freq_mhz[i] = if i == 0 { 0 } else { 300 + (i as u32) * 120 };
            opp.main_aux_freq_mhz[i] = opp.freq_mhz[i];
            for t in 0..4 {
                opp.cluster_volt_mv[t][i] = 600 + (i as u32) * 20 + (t as u32) * 5;
                opp.cluster_sram_mv[t][i] = 720 + (i as u32) * 15 + (t as u32) * 3;
            }
            opp.volt_mv[i] = opp.cluster_volt_mv[0][i];
            opp.sram_mv[i] = opp.cluster_sram_mv[0][i];
        }
        opp.cs_dies = 1;
        opp.cs_count = 4;
        opp.cs_sram_floor_mv[0] = 750;
        for i in 0..4 {
            opp.cs_freq_mhz[i] = 400 + (i as u32) * 200;
            opp.cs_volt_mv[0][i] = 650 + (i as u32) * 50;
        }
        opp.afr_dies = 1;
        opp.afr_count = 3;
        opp.afr_sram_floor_mv[0] = 760;
        for i in 0..3 {
            opp.afr_freq_mhz[i] = 500 + (i as u32) * 250;
            opp.afr_volt_mv[0][i] = 700 + (i as u32) * 60;
        }
        opp.memory_controllers = 6;
        opp.power_sample_clks = 240_000;
        opp.avg_power_filter_tc_ms = 200;

        /* Six-channel G15C accepts 6 MCCs and refuses T6031's 8 MCCs. */
        assert!(initdata::validate_classic_fabric(spec, &opp, 30));
        let saved_mccs = opp.memory_controllers;
        opp.memory_controllers = 8;
        assert!(!initdata::validate_classic_fabric(spec, &opp, 30));
        opp.memory_controllers = 0;
        assert!(!initdata::validate_classic_fabric(spec, &opp, 30));
        opp.memory_controllers = saved_mccs;

        let rd32 = |b: &[u8], off: usize| -> u32 {
            u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
        };
        let rd64 = |b: &[u8], off: usize| -> u64 {
            u64::from_le_bytes([
                b[off],
                b[off + 1],
                b[off + 2],
                b[off + 3],
                b[off + 4],
                b[off + 5],
                b[off + 6],
                b[off + 7],
            ])
        };
        let mk_buf = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(),
            gpu_va,
            size: v.len(),
            pages_ptr: core::ptr::null(),
            nr_pages: 0,
        };

        let mut root: KVVec<u8> = ok!(KVVec::with_capacity(prof.initdata_root_size, GFP_KERNEL));
        ok!(root.resize(prof.initdata_root_size, 0, GFP_KERNEL));
        let mut bundle: KVVec<u8> = ok!(KVVec::with_capacity(0x8000, GFP_KERNEL));
        ok!(bundle.resize(0x8000, 0, GFP_KERNEL));
        let mut priv_c: KVVec<u8> = ok!(KVVec::with_capacity(
            initdata::CLASSIC_PRIV_CLUSTER_SIZE,
            GFP_KERNEL
        ));
        ok!(priv_c.resize(initdata::CLASSIC_PRIV_CLUSTER_SIZE, 0, GFP_KERNEL));
        let mut hwdata_b: KVVec<u8> = ok!(KVVec::with_capacity(
            spec.classic_layout().power_alloc_bytes,
            GFP_KERNEL
        ));
        ok!(hwdata_b.resize(spec.classic_layout().power_alloc_bytes, 0, GFP_KERNEL));
        let mut policy: KVVec<u8> = ok!(KVVec::with_capacity(0x4000, GFP_KERNEL));
        ok!(policy.resize(0x4000, 0, GFP_KERNEL));

        let mut data = initdata::InitData {
            profile: prof,
            root: mk_buf(&mut root, 0xffff_fc20_0010_0000),
            region_a: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0010_8000,
                ..initdata::FwBuf::empty()
            },
            fwctl: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0011_0000,
                ..initdata::FwBuf::empty()
            },
            log_buf: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0011_8000,
                size: initdata::CLASSIC_LOG_BUF_SIZE,
                ..initdata::FwBuf::empty()
            },
            bundle: mk_buf(&mut bundle, 0xffff_fc20_0012_c000),
            priv_cluster: mk_buf(&mut priv_c, 0xffff_fc20_0013_8000),
            hwdata_b: mk_buf(&mut hwdata_b, 0xffff_fc20_0023_c000),
            policy: mk_buf(&mut policy, 0xffff_fc20_0024_8000),
            qos: initdata::FwBuf::empty(),
            zero_page: initdata::FwBuf::empty(),
            pb_desc: initdata::FwBuf::empty(),
            page_pool_desc: initdata::FwBuf::empty(),
            comp_ring0: initdata::FwBuf::empty(),
            comp_ring1: initdata::FwBuf::empty(),
            lower_uma: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0025_0000,
                ..initdata::FwBuf::empty()
            },
            lower_param: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0025_c000,
                ..initdata::FwBuf::empty()
            },
            pri_ctrl_state: core::ptr::null_mut(),
            sec_ctrl_state: core::ptr::null_mut(),
            pri_devctl_ring: core::ptr::null_mut(),
            sec_devctl_ring: core::ptr::null_mut(),
            event_state: core::ptr::null_mut(),
            event_ring: core::ptr::null_mut(),
            sec_event_state: core::ptr::null_mut(),
            sec_event_ring: core::ptr::null_mut(),
            work_states: [core::ptr::null_mut(); 12],
            work_rings: [core::ptr::null_mut(); 12],
            ready_ctrl_word: core::ptr::null_mut(),
            pri_devctl_prod: 0,
        };

        // SAFETY: `bundle` is exclusively owned by this test.
        initdata::populate_mmio_regmap(spec, 0x04_0800_0000, None, unsafe {
            data.bundle.as_mut_slice()
        });
        initdata::populate_classic_bundle(spec, 0x04_0800_0000, None, &opp, 30, &mut data);

        /* Slot 3 maps 6 contiguous MCC banks (6 * 0x18000 = 0x90000); MAIN keeps 40 physical
         * core slots while power-up topology carries 30 enabled cores and 0x3f active MCC mask. */
        let esz = core::mem::size_of::<abi::FwRegmapEntry>();
        assert_eq!(rd64(&bundle, 0x640 + 3 * esz), 0x2_201c_4000);
        assert_eq!(rd32(&bundle, 0x640 + 3 * esz + 0x10), 6 * 0x18000);
        assert_eq!(rd32(&bundle, 0x640 + 3 * esz + 0x14), 0x18000);
        assert_eq!(rd32(&bundle, 0x0fc0 + 0x11c), 40);
        assert_eq!(rd32(&bundle, 0x10a4), 30);
        assert_eq!(rd64(&bundle, 0x10a8), 0x3f);
    }

    #[test]
    fn test_t6032_g15d_dual_die_initdata_and_commands() {
        let spec = ok!(chip::lookup_by_id(0x6032));
        assert_eq!(spec.gpu_gen, 15);
        assert_eq!(spec.gpu_variant, 'D' as u32);
        assert!(spec.is_classic());
        assert!(spec.is_classic_g15());
        assert!(spec.is_multicluster_host_block());
        assert_eq!(spec.max_tile_buffer_bytes, 32768);
        assert_eq!(spec.max_mesh_workgroups, 0);
        assert!(!ring::render_ray(spec));
        assert_eq!(spec.classic_compute_seeds(), 32768);
        assert_eq!(spec.classic_compute_preempt_bytes(), 0x8000);
        assert_eq!(spec.classic_compute_ctx_bytes(), 0x10_0000);
        let prof = abi::select_profile(spec, None);
        assert_eq!(abi::root_version_word(spec, prof), 0x0c8a_836f_0496_04b8);

        /* G15D shares the Classic handoff contract even when the segment sizes differ. */
        let h = ok!(spec.classic_layout().handoff.as_ref());
        assert_eq!(h.property, c"apple,g16-handoff-version");
        let base = 0xffff_fc00_0000_0000;
        let vas = [base, base + 0x64000, base + 0x18c000];
        let flags = [0x1, 0x10, 0x0];
        assert!(abi::validate_classic_handoff(h, 2, [27, 2, 0], vas, flags));
        assert!(abi::validate_classic_handoff(
            h,
            2,
            [27, 2, 1],
            [base, base + 0x60000, vas[2]],
            flags
        ));
        assert!(!abi::validate_classic_handoff(
            h,
            2,
            [27, 2, 0],
            [base, vas[1], vas[1]],
            flags
        ));
        assert!(!abi::validate_classic_handoff(h, 2, [27, 1, 0], vas, flags));

        let mut opp = chip::OppTable::load(core::ptr::null_mut(), false, 720);
        opp.count = 9;
        opp.tables = 8;
        for i in 0..9 {
            opp.freq_mhz[i] = if i == 0 { 0 } else { 300 + (i as u32) * 120 };
            opp.main_aux_freq_mhz[i] = opp.freq_mhz[i];
            for t in 0..8 {
                opp.cluster_volt_mv[t][i] = 600 + (i as u32) * 20 + (t as u32) * 4;
                opp.cluster_sram_mv[t][i] = 720 + (i as u32) * 15 + (t as u32) * 3;
            }
            opp.volt_mv[i] = opp.cluster_volt_mv[0][i];
            opp.sram_mv[i] = opp.cluster_sram_mv[0][i];
        }
        opp.cs_dies = 2;
        opp.cs_count = 4;
        opp.cs_sram_floor_mv = [750, 770];
        for i in 0..4 {
            opp.cs_freq_mhz[i] = 400 + (i as u32) * 200;
            opp.cs_volt_mv[0][i] = 650 + (i as u32) * 50;
            opp.cs_volt_mv[1][i] = 665 + (i as u32) * 50;
        }
        opp.afr_dies = 2;
        opp.afr_count = 3;
        opp.afr_sram_floor_mv = [760, 785];
        for i in 0..3 {
            opp.afr_freq_mhz[i] = 500 + (i as u32) * 250;
            opp.afr_volt_mv[0][i] = 700 + (i as u32) * 60;
            opp.afr_volt_mv[1][i] = 715 + (i as u32) * 60;
        }
        opp.memory_controllers = 16;
        opp.power_sample_clks = 240_000;
        opp.avg_power_filter_tc_ms = 200;

        /* Dual-die fabric requires 8 voltage tables, 2-die CS/AFR tables, and 16 MCCs. */
        assert!(initdata::validate_classic_fabric(spec, &opp, 80));
        assert!(initdata::validate_classic_fabric(spec, &opp, 60));
        let mut check_bad = |mutate: fn(&mut chip::OppTable), restore: fn(&mut chip::OppTable)| {
            mutate(&mut opp);
            assert!(!initdata::validate_classic_fabric(spec, &opp, 80));
            restore(&mut opp);
        };
        check_bad(|o| o.tables = 4, |o| o.tables = 8);
        check_bad(|o| o.cs_dies = 1, |o| o.cs_dies = 2);
        check_bad(|o| o.afr_dies = 1, |o| o.afr_dies = 2);
        check_bad(|o| o.memory_controllers = 8, |o| o.memory_controllers = 16);

        /* Verify dual-die MMIO instances on slots 1, 3, 13, and 18. */
        let find_win = |slot: u8| {
            spec.mmio
                .windows
                .iter()
                .find(|w| w.slot == slot)
                .copied()
        };
        let w1 = ok!(find_win(1));
        assert_eq!(w1.count(), 2);
        assert!(!w1.rw);
        assert_eq!(w1.instance(0), 0x2_9044_4000);
        assert_eq!(w1.instance(1), 0x22_9044_4000);
        let w3 = ok!(find_win(3));
        assert_eq!(w3.count(), 16);
        assert_eq!(w3.instance(0), 0x2_201c_4000);
        assert_eq!(w3.instance(7), 0x2_2e1c_4000);
        assert_eq!(w3.instance(8), 0x22_201c_4000);
        assert_eq!(w3.instance(15), 0x22_2e1c_4000);
        let w13 = ok!(find_win(13));
        assert_eq!(w13.count(), 1);
        assert!(w13.rw);
        assert_eq!(w13.instance(0), 0x23_c945_c000);
        let w18 = ok!(find_win(18));
        assert_eq!(w18.count(), 2);
        assert!(w18.sgx_rel);
        assert_eq!(w18.instance(0), 0x00eb_4000);
        assert_eq!(w18.instance(1), 0x20_00eb_4000);

        let rd32 = |b: &[u8], off: usize| -> u32 {
            u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
        };
        let rd64 = |b: &[u8], off: usize| -> u64 {
            u64::from_le_bytes([
                b[off],
                b[off + 1],
                b[off + 2],
                b[off + 3],
                b[off + 4],
                b[off + 5],
                b[off + 6],
                b[off + 7],
            ])
        };
        let mk_buf = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(),
            gpu_va,
            size: v.len(),
            pages_ptr: core::ptr::null(),
            nr_pages: 0,
        };

        let mut root: KVVec<u8> = ok!(KVVec::with_capacity(prof.initdata_root_size, GFP_KERNEL));
        ok!(root.resize(prof.initdata_root_size, 0, GFP_KERNEL));
        let mut bundle: KVVec<u8> = ok!(KVVec::with_capacity(0x8000, GFP_KERNEL));
        ok!(bundle.resize(0x8000, 0, GFP_KERNEL));
        let mut priv_c: KVVec<u8> = ok!(KVVec::with_capacity(
            initdata::CLASSIC_PRIV_CLUSTER_SIZE,
            GFP_KERNEL
        ));
        ok!(priv_c.resize(initdata::CLASSIC_PRIV_CLUSTER_SIZE, 0, GFP_KERNEL));
        let mut hwdata_b: KVVec<u8> = ok!(KVVec::with_capacity(
            spec.classic_layout().power_alloc_bytes,
            GFP_KERNEL
        ));
        ok!(hwdata_b.resize(spec.classic_layout().power_alloc_bytes, 0, GFP_KERNEL));
        let mut policy: KVVec<u8> = ok!(KVVec::with_capacity(0x4000, GFP_KERNEL));
        ok!(policy.resize(0x4000, 0, GFP_KERNEL));

        let mut data = initdata::InitData {
            profile: prof,
            root: mk_buf(&mut root, 0xffff_fc20_0010_0000),
            region_a: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0010_8000,
                ..initdata::FwBuf::empty()
            },
            fwctl: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0011_0000,
                ..initdata::FwBuf::empty()
            },
            log_buf: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0011_8000,
                size: initdata::CLASSIC_LOG_BUF_SIZE,
                ..initdata::FwBuf::empty()
            },
            bundle: mk_buf(&mut bundle, 0xffff_fc20_0012_c000),
            priv_cluster: mk_buf(&mut priv_c, 0xffff_fc20_0013_8000),
            hwdata_b: mk_buf(&mut hwdata_b, 0xffff_fc20_0023_c000),
            policy: mk_buf(&mut policy, 0xffff_fc20_0024_8000),
            qos: initdata::FwBuf::empty(),
            zero_page: initdata::FwBuf::empty(),
            pb_desc: initdata::FwBuf::empty(),
            page_pool_desc: initdata::FwBuf::empty(),
            comp_ring0: initdata::FwBuf::empty(),
            comp_ring1: initdata::FwBuf::empty(),
            lower_uma: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0025_0000,
                ..initdata::FwBuf::empty()
            },
            lower_param: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0025_c000,
                ..initdata::FwBuf::empty()
            },
            pri_ctrl_state: core::ptr::null_mut(),
            sec_ctrl_state: core::ptr::null_mut(),
            pri_devctl_ring: core::ptr::null_mut(),
            sec_devctl_ring: core::ptr::null_mut(),
            event_state: core::ptr::null_mut(),
            event_ring: core::ptr::null_mut(),
            sec_event_state: core::ptr::null_mut(),
            sec_event_ring: core::ptr::null_mut(),
            work_states: [core::ptr::null_mut(); 12],
            work_rings: [core::ptr::null_mut(); 12],
            ready_ctrl_word: core::ptr::null_mut(),
            pri_devctl_prod: 0,
        };

        // SAFETY: `bundle` is exclusively owned by this test.
        initdata::populate_mmio_regmap(spec, 0x04_0800_0000, None, unsafe {
            data.bundle.as_mut_slice()
        });
        initdata::populate_classic_bundle(spec, 0x04_0800_0000, None, &opp, 80, &mut data);

        /* Verify regmap entries for slots 1, 3, 13, 18. */
        let esz = core::mem::size_of::<abi::FwRegmapEntry>();
        assert_eq!(rd64(&bundle, 0x640 + 1 * esz), 0x2_9044_4000);
        assert_eq!(rd32(&bundle, 0x640 + 1 * esz + 0x10), 2 * 0x4000);
        assert_eq!(rd32(&bundle, 0x640 + 1 * esz + 0x14), 0x4000);
        assert_eq!(rd64(&bundle, 0x640 + 3 * esz), 0x2_201c_4000);
        assert_eq!(rd32(&bundle, 0x640 + 3 * esz + 0x10), 16 * 0x18000);
        assert_eq!(rd32(&bundle, 0x640 + 3 * esz + 0x14), 0x18000);
        assert_eq!(rd64(&bundle, 0x640 + 13 * esz), 0x23_c945_c000);
        assert_eq!(rd32(&bundle, 0x640 + 13 * esz + 0x10), 0x4000);
        assert_eq!(rd64(&bundle, 0x640 + 18 * esz), 0x04_08eb_4000);
        assert_eq!(rd32(&bundle, 0x640 + 18 * esz + 0x10), 2 * 0x4000);

        /* Verify MAIN: 80 core slots, topology 80 / 0xffff, 8 voltage lanes + lane 8 fallback,
         * and dual-die CS/AFR lanes 0 & 1. */
        assert_eq!(rd32(&bundle, 0x0fc0 + 0x11c), 80);
        assert_eq!(rd32(&bundle, 0x10a4), 80);
        assert_eq!(rd64(&bundle, 0x10a8), 0xffff);
        for lane in 0..8usize {
            assert_eq!(
                rd32(&bundle, 0x1008 + 0x11c + (2 * 16 + lane) * 4),
                opp.cluster_volt_mv[lane][2]
            );
            assert_eq!(
                rd32(&bundle, 0x1408 + 0x11c + (2 * 16 + lane) * 4),
                opp.cluster_sram_mv[lane][2]
            );
        }
        assert_eq!(
            rd32(&bundle, 0x1008 + 0x11c + (2 * 16 + 8) * 4),
            opp.cluster_volt_mv[0][2]
        );
        /* CS @ 0x1b64: state 0 (650/750, 665/770), state 3 (800/800, 815/815). */
        assert_eq!(rd32(&bundle, 0x1b64 + 0x48), 650);
        assert_eq!(rd32(&bundle, 0x1b64 + 0x4c), 665);
        assert_eq!(rd32(&bundle, 0x1b64 + 0xc8), 750);
        assert_eq!(rd32(&bundle, 0x1b64 + 0xcc), 770);
        assert_eq!(rd32(&bundle, 0x1b64 + 0x48 + 3 * 8), 800);
        assert_eq!(rd32(&bundle, 0x1b64 + 0x4c + 3 * 8), 815);
        assert_eq!(rd32(&bundle, 0x1b64 + 0xc8 + 3 * 8), 800);
        assert_eq!(rd32(&bundle, 0x1b64 + 0xcc + 3 * 8), 815);
        /* AFR @ 0x1cac: state 0 (700/760, 715/785), state 2 (820/820, 835/835). */
        assert_eq!(rd32(&bundle, 0x1cac + 0x48), 700);
        assert_eq!(rd32(&bundle, 0x1cac + 0x4c), 715);
        assert_eq!(rd32(&bundle, 0x1cac + 0xc8), 760);
        assert_eq!(rd32(&bundle, 0x1cac + 0xcc), 785);
        assert_eq!(rd32(&bundle, 0x1cac + 0x48 + 2 * 8), 820);
        assert_eq!(rd32(&bundle, 0x1cac + 0x4c + 2 * 8), 835);
        assert_eq!(rd32(&bundle, 0x1cac + 0xc8 + 2 * 8), 820);
        assert_eq!(rd32(&bundle, 0x1cac + 0xcc + 2 * 8), 835);

        /* Compute command encoding uses G15D preempt tail (0x4580), 1 MiB context-store offsets,
         * and 32 KiB preempt + 1 MiB context-store VM ranges below R_POOL_GVA. */
        let mut buf = ok!(KVVec::with_capacity(0x1000, GFP_KERNEL));
        ok!(buf.resize(0x1000, 0, GFP_KERNEL));
        let p = cmd::ComputeEncodeParams {
            desc_low_va: 0x70_0100_0000,
            desc_fw_va: 0xffff_fc20_0050_0000,
            preempt_va: 0x70_0603_0000,
            context_store_gva: 0x70_0608_0000,
            is_g15s: true,
            classic: spec.classic,
            ..Default::default()
        };
        cmd::encode_classic_compute(&mut buf, None, &p);
        let reg_val = |reg: u32| -> Option<u64> {
            let count = u16::from_le_bytes([buf[0x728], buf[0x729]]) as usize;
            for i in 0..count {
                let off = 0x020 + i * 12;
                let r = u32::from_le_bytes([buf[off], buf[off + 1], buf[off + 2], buf[off + 3]]);
                if r == reg {
                    return Some(u64::from_le_bytes([
                        buf[off + 4],
                        buf[off + 5],
                        buf[off + 6],
                        buf[off + 7],
                        buf[off + 8],
                        buf[off + 9],
                        buf[off + 10],
                        buf[off + 11],
                    ]));
                }
            }
            None
        };
        assert_eq!(reg_val(0x1a4d0), Some(p.preempt_va + 0x4580));
        assert_eq!(rd64(&buf, 0x900 + 0x188), p.context_store_gva);
        assert_eq!(rd64(&buf, 0x900 + 0x190), p.context_store_gva + 0x78400);
        assert_eq!(rd64(&buf, 0x900 + 0x198), p.context_store_gva + 0xf0800);
        assert_eq!(rd64(&buf, 0x900 + 0x1a0), p.context_store_gva + 0xf4800);

        let cr = vm::classic_compute_client_ranges(
            spec.classic_compute_seeds(),
            spec.classic_compute_preempt_bytes(),
            spec.classic_compute_ctx_bytes(),
        );
        assert_eq!(cr[3].1, 0x8000);
        assert!(cr[3].0 + cr[3].1 <= cr[5].0);
        assert_eq!(cr[4].1, 0x10_0000);
        assert!(cr[4].0 + cr[4].1 <= 0x70_1000_0000);
        let sr = vm::classic_scs_ranges_with_sizes(
            0,
            8192,
            spec.classic_compute_preempt_bytes(),
            spec.classic_compute_ctx_bytes(),
        );
        assert_eq!(sr[3], (0x70_b803_0000, 0x8000));
        assert_eq!(sr[4], (0x70_b808_0000, 0x10_0000));
    }

    /* Expand each wire offset separately so KUnit reports the failing field. */
    macro_rules! check_words {
        ($read:ident, $buf:expr; $($offset:expr => $value:expr),+ $(,)?) => {
            $(assert_eq!($read($buf, $offset), $value);)+
        };
    }

    fn register_off(slot: usize) -> usize {
        v::V26B123_REGISTER_MAP_OFF + slot * v::V26B123_REGISTER_MAP_ENTRY_SIZE
    }

    #[test]
    fn test_v26b123_register_table_and_remap() {
        let (mut hw, wins) = (wire_buf(v::V26B123_HWDATA_ALLOC_SIZE), &v::T6040_REGISTER_WINDOWS);
        let (mut mapped, mut saw41) = (0usize, false);
        ok!(v::populate_v26b123_register_table(&mut hw, wins, 0, |va, phys, span, _| {
            mapped += 1;
            saw41 |= (phys, va, span) == (0x2_88e1_c000, 0xffff_fc21_8046_8000, 0x8000);
            Ok(())
        }));
        assert_eq!(mapped, 31); checks!(saw41);
        for slot in [2, 5, 6, 7, 8, 25, 26, 27, 32, 35, 43, 47, 52, 53, 54, 55, 58] {
            let off = register_off(slot);
            eqs!(rd64(&hw, off) => 0, rd32(&hw, off + 0x20) => 2);
        }
        let (gptbat, last) = (register_off(37), register_off(48));
        check_words!(rd64, &hw; register_off(4) => 0x5_0244_c000, gptbat => v::GPTBAT_PHYS,
                     gptbat + 8 => 0xffff_fc21_8041_0000, gptbat + 0x18 => 0xd6_0000,
                     last => 0x2_88e6_0000, last + 0x18 => 0xe6_0000);
        check_words!(rd32, &hw; register_off(4) + 0x20 => 0, gptbat + 0x10 => 0x2_0000,
                     gptbat + 0x14 => 0x2_0000, gptbat + 0x20 => 2, last + 0x10 => 0x58);
        let e = v::populate_v26b123_register_table(&mut hw, &wins[..24], 0, |_, _, _, _| Ok(()));
        checks!(e.is_err());
        eqs!(v::v26b123_register_slot(25) => None, v::v26b123_register_slot(43) => Some(48));
    }

    #[test]
    fn test_v26b123_hwdata_and_power_config() {
        let pm = |m: &[u32; 16]| ok!(v::v26b123_parse_perf_map(m));
        let states_a = pm(&[0, 1, 2, 3, 4, 6, 8, 10, 12, 14, 15, 0, 0, 0, 0, 0]);
        let states_b = pm(&[0, 1, 2, 3, 4, 6, 7, 9, 11, 13, 15, 0, 0, 0, 0, 0]);
        let mut leakage = [0u32; 56];
        for (i, val) in [
            (0, 0x4120_0000), (1, 0x4130_0000), (32, 0x4080_0000),
            (33, 0x40a0_0000), (52, 0x4000_0000), (54, 0x3f80_0000),
        ] { leakage[i] = val; }
        let cal = v::T6040Calibration {
            states_a, states_b, relative_a: [0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100],
            relative_b: [0, 0, 7, 14, 21, 35, 50, 64, 78, 92, 100], sram_min_mv: 810, leakage,
            max_power_mw: 70_000, active_mcc_mask: None, aon_table: None, clusters: 2,
            core_mask: 0xfffff, base_pstate: 1,
        };
        let mut opps = ok!(KVVec::from_elem(v::V26b123Opp::default(), 16, GFP_KERNEL));
        for (i, o) in opps.iter_mut().enumerate() {
            o.cells = 2; o.freq_hz = i as u64 * 100_000_000;
            if i != 0 {
                o.volt_uv[0] = 600_000 + i as u32 * 25_000;
                o.volt_uv[1] = 605_000 + i as u32 * 25_000;
            }
        }
        checks!(cal.check_opps(&opps).is_ok(), cal.check_cores(&[0x3ff, 0x3ff]).is_ok(),
                cal.check_cores(&[0x3ff, 0x1ff]).is_err());
        let mut aux_opps = ok!(KVVec::from_elem(v::V26b123Opp::default(), 4, GFP_KERNEL));
        for (i, o) in aux_opps.iter_mut().enumerate() {
            o.cells = 1; o.freq_hz = (i as u64 + 1) * 300_000_000;
            o.volt_uv[0] = 700_000 + i as u32 * 50_000;
        }
        let mut hw = wire_buf(v::V26B123_HWDATA_ALLOC_SIZE);
        let w = &v::T6040_REGISTER_WINDOWS;
        ok!(v::populate_v26b123_register_table(&mut hw, w, 0, |_, _, _, _| Ok(())));
        ok!(v::populate_v26b123_hwdata(&mut hw, &v::V26b123HwDataArgs {
            chip_id: 0x6040, active_cores: 20, opps: &opps, cs_opps: Some(&aux_opps),
            afr_opps: &aux_opps, cal: &cal, perf_a_replicate_lanes: false,
            gptbat_va: 0xffff_fc21_8041_0000, gptbat_size: v::GPTBAT_SIZE,
            completion_low: [0x70_03f0_0000, 0x70_03f2_8000],
            completion_high: [fw_va(0x48_0000), fw_va(0x70_0000)],
            qos_va: fw_va(0x80_0000), auxiliary_va: fw_va(0x90_0000),
            relative_words: None, legacy_hw_overlay: &[], overrides: &v::T6040_HWDATA_OVERRIDES,
        }));
        check_words!(rd64, &hw; register_off(37) => v::GPTBAT_PHYS,
                     0x0fa0 => 0xffff_fc21_8041_0000, 0x2740 => 0x70_03f0_0000,
                     0x2788 => fw_va(0x70_0000), 0x27d8 => fw_va(0x80_0000),
                     0x27e0 => fw_va(0x90_0000));
        check_words!(rd32, &hw; 0x0fa8 => v::GPTBAT_SIZE, 0x0fb0 => 0x6040, 0x1044 => 12,
                     0x10a4 => 20, 0x10d4 => 19, 0x10dc => 20, 0x19e4 => 0,
                     0x19e4 + 10 * 4 => 0x42c8_0000, 0x1a24 + 10 * 4 => 0x42c8_0000, 0x268c => 20,
                     0x271c => 150, 0x2734 => 1, 0x2844 => 0x10000, 0x2848 => 0x10000);
        let mut pwr = wire_buf(v::V26B123_POWER_CONFIG_ALLOC_SIZE);
        ok!(v::populate_v26b123_power_config(&mut pwr, &v::V26b123PowerConfigArgs {
            config_va: fw_va(0x100_0000), aon_va: fw_va(0xc050_0000), startup_word: 0xdead_beef,
            max_power_mw: 70_000, leakage: &leakage, legacy_power_overlay: &[],
        }));
        check_words!(rd32, &pwr; 0x0004 => 200_000, 0x009c => 1, 0x00d0 => 0x3f82_8f5c,
                     0x09f0 => v::u32_to_f32_bits(70_000),
                     0x09fc => v::neg_1000_div_u32_f32_bits(70_000), 0x0a14 => 70_000, 0x0ac8 => 0,
                     0x0acc => 70_000, 0x0ae0 => 0x5dc00, 0x2a2c => v::u32_to_f32_bits(70_000),
                     0x6348 => u32::from_be_bytes(*b"g0TR"), 0x6a7c => 0xdead_beef, 0x6ac8 => 1,
                     0x6ad4 => 0x4120_0000, 0x6ad4 + 54 * 4 => 0x3f80_0000);
        check_words!(rd64, &pwr; 0x3b98 => fw_va(0x100_0080), 0x6340 => fw_va(0xc050_0000));
    }

    #[test]
    fn test_v26b123_power_state_region_c_aon_main_root_initbm() {
        let mut ps = wire_buf(v::V26B123_POWER_STATE_ALLOC_SIZE);
        ok!(v::populate_v26b123_power_state(&mut ps, 70_000, &v::T6040_POWER_STATE_OVERRIDES));
        check_words!(rd32, &ps; 0x010 => 31, 0x014 => 0x3d25_bea1, 0x018 => 0x3f4f_2e49,
                     0x0d8 => 0x4214_0000, 0x0dc => 0x414e_eeee, 0x12c => 70_000,
                     0x130 => 0x3ecf_2e49, 0x134 => 0x3e3b_d7b3, 0x640 => 900);
        let mut rc = wire_buf(v::V26B123_REGION_C_SIZE);
        ok!(v::populate_v26b123_region_c(&mut rc, &v::T6040_REGION_C, 70_000));
        check_words!(rd32, &rc; 0x0024 => 0xbb8, 0x0030 => 1, 0x0038 => 1, 0x0040 => 0x78,
                     0x0088 => 70_000, 0x07c8 => 1500, 0x09dc => 50, 0x09e4 => 1,
                     0x09e8 => 0x0102_0200, 0x0e0c => 250, 0x0e21 => 1, 0x0e3d => 3, 0x0e41 => 1);
        assert_eq!(*ok!(rc.get(0x006e)), 1);
        let mut aon = [0u8; v::V26B123_AON_TABLE_SIZE];
        ok!(v::populate_v26b123_aon_table(&mut aon, &v::T6040_AON_SENSORS));
        check_words!(rd32, &aon; 0 => u32::from_be_bytes(*b"g0TR"), 4 => 0x006b_0001,
                     8 => 0x0000_1401, 24 => u32::from_be_bytes(*b"r0TR"),
                     28 => 0x00c1_0001, 36 => 0);
        let mut mc = wire_buf(v::MAIN_CONFIG_SIZE);
        let (bva, pva) = (fw_va(0x50_0000), fw_va(0x100_0000));
        ok!(v::populate_v26b123_main_config(&mut mc, &v::V26b123MainConfigArgs {
            hw_data_va: fw_va(0x91_0000), main_config_va: bva + v::MAIN_CONFIG_OFF as u64,
            state_grid_va: pva, status_a_va: pva + v::STATUS_A_OFF as u64,
            work_rings_va: bva + v::WORK_RINGS_OFF as u64, view_va: [1, 2, 3, 4, 5],
            firmware_area_va: [fw_va(0x41_0000); 2], zero_page_va: fw_va(0x54_0000),
            pb_descriptors_low_va: 0x70_0183_8000, pb_descriptors_va: fw_va(0x60_0000),
            page_pool_descriptors_low_va: 0x70_0184_0000,
            page_pool_descriptors_va: fw_va(0x60_4000), power_config_va: fw_va(0x92_0000),
        }));
        check_words!(rd64, &mc; 0x000 => fw_va(0x91_0000),
                     0x1a0 + 0x18 => bva + v::DEVCTL_RING_OFF as u64,
                     0x471 => 0, 0x481 => fw_va(0x92_0000));
        check_words!(rd32, &mc; 0x300 => 4, 0x32c => 0, 0x344 => 0, 0x3e0 => 0xff);
        let mut root = [0u8; v::V26B123_MERGED_ROOT_SIZE];
        ok!(v::populate_v26b123_merged_root(&mut root, &v::V26b123MergedRootArgs {
            region_a_va: fw_va(0x10_0000), main_config_va: bva + v::MAIN_CONFIG_OFF as u64,
            region_c_va: fw_va(0x20_0000), status_a_va: pva + v::STATUS_A_OFF as u64,
            status_b_va: pva + v::STATUS_B_OFF as u64, power_state_va: fw_va(0x17_0000),
            config_va: pva + v::CONFIG_OFF as u64, uat_ias: 42, uat_oas: 42,
        }));
        check_words!(rd64, &root; 0x00 => v::ROOT_VER_V26B123_HAL200,
                     0xa8 => pva + v::STATUS_A_OFF as u64, 0xb0 => pva + v::STATUS_B_OFF as u64,
                     0xb8 => fw_va(0x17_0000), 0xc0 => pva + v::CONFIG_OFF as u64);
        check_words!(rd32, &root; 0x28 => 0, 0x2c => 1);
        let mut bm = [0u8; v::SKSM_INIT_BUFFER_MANAGER_SIZE];
        ok!(v::encode_sksm_init_buffer_manager(&mut bm, 7, 3, fw_va(0x123_4000), 0x400));
        check_words!(rd32, &bm; 0x00 => 5, 0x04 => 7, 0x08 => 3, 0x14 => 0x400);
        assert_eq!(rd64(&bm, 0x0c), fw_va(0x123_4000));
    }

    #[test]
    fn test_t6040_v26b123_protocol_and_layout() {
        let spec = ok!(chip::lookup_by_id(0x6040));
        let prof = abi::select_profile(spec, None);
        checks!(spec.is_sksm_v26b123(), spec.has_sksm_gtp_slices(), !spec.is_m5_family(),
                !spec.is_classic(), spec.has_flag(chip::CHIP_F_CLEAN_TABLES),
                spec.has_flag(chip::CHIP_F_PAGE_TLBI),
                spec.has_flag(chip::CHIP_F_NATIVE_GPU_PERMS));
        let rw = uat::to_native_gpu_pte(uat::PTE_GPU_SHARED_RW);
        let ro = uat::to_native_gpu_pte(uat::PTE_GPU_SHARED_RO);
        eqs!(spec.max_tile_buffer_bytes => 49152, spec.max_mesh_workgroups => 256,
             abi::root_version_word(spec, prof) => abi::ROOT_VER_SKSM_26B123,
             rw & (3u64 << 6) => 0, ro & (3u64 << 6) => 0, ro & (1u64 << 54) => 0,
             uat::to_native_gpu_pte(uat::PTE_FW_SHARED_RW) => uat::PTE_FW_SHARED_RW,
             cmd::sksm_pointer_prod_off(true) => 0x50, cmd::sksm_pointer_prod_off(false) => 0x40);
        checks!(rw & (1u64 << 53) != 0, rw & (1u64 << 54) != 0, ro & (1u64 << 53) != 0,
                (uat::PTE_GPU_FW_SHARED_RW | uat::PTE_NG) & uat::PTE_NG != 0);
        let mut pb = [0xffu8; 0x80];
        cmd::encode_sksm_pointer_block_v25g83(&mut pb);
        check_words!(rd32, &pb; 0x40 => 0, 0x50 => 0, 0x60 => cmd::SKSM_ITEM_RING_ENTRIES);
        let clay = queue::SksmComputeLayout::new_for(false, true, 32);
        let ((op_va, op_sz), (cpool_va, _)) =
            (clay.range(queue::CompObj::Operand), clay.range(queue::CompObj::Pool));
        let rlay = queue::SksmRenderLayout::new_for(cmd::PbLayout::new(false, 24 << 30), true, 0);
        let ((tr_v, tr_s), (tp_v, tp_s), (tv_v, tv_s)) = (
            rlay.range(queue::RendObj::TargetRec), rlay.range(queue::RendObj::Tpc),
            rlay.range(queue::RendObj::Tvb),
        );
        let rend_end =
            queue::SKSM_RENDER_COMPACT_BASE + queue::sksm_render_compact_slice(false, false);
        eqs!(op_sz => 0x44000, tp_s => 0x004c_0000);
        checks!(op_va + op_sz <= cpool_va, tr_v + tr_s <= tp_v,
                tp_v + tp_s <= tv_v, tv_v + tv_s <= rend_end);
        let (mut cdesc, mut ke) = (kbuf!(0x1000), [0u8; 0x200]);
        cmd::encode_sksm_compute_v25f84(&mut cdesc, &cmd::SksmComputeArgs {
            preempt_gva: 0x70_0418_0000, operand_gva: 0x70_041a_0000, usage_gva: 0x70_0419_0000,
            usage_fw_va: fw_va(0x2100_0000), cdm_base_va: 0x10_1000_0000,
            cdm_end_va: 0x10_1000_1000, sampler_heap_va: 0x10_1000_2000, sampler_count: 1,
            usc_exec_base: 0x10_0000_0000, work_state_va: fw_va(0x2200_4000), work_state_word: 1,
            free_list_slot: 33, free_list_control_va: fw_va(0x2400_0000),
            stamp_va: fw_va(0x1000_0300), aux_stamp_va: fw_va(0x1000_0308),
            status_va: [fw_va(0x2000_0000), fw_va(0x2000_4000)],
            ts_start_va: fw_va(0x2300_1000), ts_end_va: fw_va(0x2300_1008),
            context_id: 5, ..compute_args()
        });
        check_words!(rd16, &cdesc; 0x018 => 34, 0x01a => 35, 0x01c => 35, 0x01e => 36);
        check_words!(rd32, &cdesc; 0x748 => ((36 * 12) << 16) | 36,
                     0x0fba => 0x6c00_0001, 0x0fbe => 6);
        cmd::encode_sksm_kick_entry_v25f84(
            &mut ke, 32, 2, 1, 0, &[], fw_va(0x3000_0000), 0x70_0404_0000,
            fw_va(0x3100_0000), 0, 5, false,
        );
        eqs!(cdesc[0x0fc5] => 0x5f, cdesc[0x0fc6] => 4, rd64(&ke, 0x150) >> 43 => 34);
        let (mut ta_desc, mut fs_desc) = (kbuf!(0x1000), kbuf!(0x3000));
        let rpkt = uapi::drm_aurora_pkt_render {
            width_px: 1920, height_px: 1080, layers: 1, samples: 1,
            utile_width_px: 32, utile_height_px: 32, sample_size_bytes: 16, ..Default::default()
        };
        let gtp_va = target::TpcGeometry::default_for(true).gtp_va(0x10_02c0_0000, true);
        let rargs = cmd::SksmRenderArgs {
            usc_exec_base: 0x10_0000_0000, context_id: 5, ta_desc_low_va: 0x70_6008_0000,
            fs_desc_low_va: 0x70_6008_4000, ta_stamp_va: fw_va(0x4000_0300),
            ta_aux_stamp_va: fw_va(0x4000_0308), fs_stamp_va: fw_va(0x4001_0300),
            fs_aux_stamp_va: fw_va(0x4001_0308), ta_kick_ts: 1, fs_kick_ts: 1, pass_seq: 1,
            pb_va: fw_va(0x4100_0000), scene_va: fw_va(0x4103_8000),
            scene_end_va: fw_va(0x4103_9c00), pm_scratch: 0x10_0204_0000,
            pm_metric: 0x10_0202_0000, fl_ctrl_va: fw_va(0x4200_0000),
            kick_record_va: fw_va(0x4300_4000), tilemap_va: 0x10_0280_0000,
            heapmeta_va: 0x10_0280_0400, layermeta_va: 0x10_0280_0200, tpc_va: 0x10_02c0_0000,
            tpc_size: 0x20000, gtp_va, ta_usage_fw_va: fw_va(0x4400_4000),
            fs_status_fw_va: fw_va(0x4400_8000), fs_usage_fw_va: fw_va(0x4400_8000),
            timestamp_va: fw_va(0x4500_1000), sgx_2104: 0x100, sgx_210c: 0x200, num_clusters: 2,
            fragment_busy: true, ta_notify: false, work_state_word: 1, ta_ids: 1, fs_ids: 2,
            ..render_args(&rpkt)
        };
        let (ta_rce, fs_rce) = cmd::encode_sksm_render_v25g83(&mut ta_desc, &mut fs_desc, &rargs);
        eqs!(ta_rce[0] => Some((0x060, 81)), fs_rce[0] => Some((0x0a0, 87)),
             rd32(&ta_desc, 0x060 + 0x708) => ((83 * 12) << 16) | 83,
             rd32(&fs_desc, 0x0a0 + 0x708) => ((91 * 12) << 16) | 91,
             rd32(&ta_desc, 0x0892) => 0, ta_desc[0x0932] => 79, fs_desc[0x21cc] => 84);
    }

    #[test]
    fn test_review10_hardening_helpers() {
        use core::sync::atomic::AtomicU32;
        let ctr = AtomicU32::new(u32::MAX);
        eqs!(file::alloc_nonzero_id(&ctr) => u32::MAX, file::alloc_nonzero_id(&ctr) => 1,
             file::alloc_nonzero_id(&ctr) => 2, fw::rtkit_shmem_aligned_size(0) => None,
             fw::rtkit_shmem_aligned_size(1) => Some(chip::PAGE_SIZE),
             fw::rtkit_shmem_aligned_size(chip::PAGE_SIZE) => Some(chip::PAGE_SIZE),
             fw::rtkit_shmem_aligned_size(usize::MAX) => None,
             fw::rtkit_shmem_aligned_size((64 << 20) + 1) => None,
             fw::rtkit_shmem_aligned_size(64 << 20) => Some(64 << 20));
        let quota = ok!(file::FileQuota::new(ok!(chip::lookup_by_id(0x8132))));
        checks!(file::QuotaKind::VmObject.kept(), quota.pool(file::QuotaKind::VmObject) > 0);
        let claim = ok!(quota.claim(file::QuotaKind::VmObject));
        assert_eq!(quota.held(file::QuotaKind::VmObject), 1);
        drop(claim);
        assert_eq!(quota.held(file::QuotaKind::VmObject), 0);
    }

    #[test]
    fn test_classic_governor_fresh_window_after_long_idle() {
        let mut g = power::Governor::new(8);
        let t0 = 1_000_000_000u64;
        assert_eq!(g.govern(t0, 8, false), power::FLOOR);
        /* Idle for 200 ms after window close, then 20 x 200 us bursts over 5 ms (RAMP_WINDOW_NS).
         * Without resetting the stale idle window on burst entry, 5 ms of busy time would dilute
         * against 200 ms and stay stuck at FLOOR. */
        let burst_start = t0 + 200_000_000;
        let mut t = burst_start;
        for _ in 0..20 {
            g.busy(t);
            g.idle(t + 200_000);
            t += 250_000;
        }
        g.busy(t);
        assert!(g.govern(t, 8, true) > power::FLOOR);
    }

    #[test]
    fn test_queue_budget_backpressure_and_close_wake() {
        assert_eq!(
            queue::BUDGET_UNITS,
            queue::BUDGET_COMMANDS * queue::BUDGET_COMMAND_UNITS
        );
        /* 1) Charges fill the budget until they drop; a single submission admitted below the
         *    limit may cross past it and still clears cleanly on drop. */
        let budget = ok!(queue::QueueBudget::with_limit(10));
        let first = budget.charge(4);
        let second = budget.charge(6);
        assert!(budget.full());
        assert_eq!(budget.used(), 10);
        drop(first);
        assert!(!budget.full());
        assert_eq!(budget.used(), 6);
        drop(second);
        assert_eq!(budget.used(), 0);
        let large = budget.charge(25);
        assert!(budget.full());
        drop(large);
        assert!(!budget.full());
        assert_eq!(budget.used(), 0);

        /* 2) A sleeping submitter wakes once another worker drops a charge below the limit. */
        let b2 = ok!(queue::QueueBudget::with_limit(1));
        let c2 = b2.charge(1);
        assert!(b2.full());
        ok!(kernel::workqueue::system_percpu().try_spawn(GFP_KERNEL, move || {
            kernel::time::delay::fsleep(kernel::time::Delta::from_millis(20));
            drop(c2);
        }));
        assert_eq!(b2.wait_for_room(), Ok(()));
        assert!(!b2.full());
        assert_eq!(b2.used(), 0);

        /* 3) Closing or destroying the queue immediately wakes a sleeping submitter even while
         *    charges remain live so KICK proceeds to report ENODEV/EIO and attach error fences. */
        let b3 = ok!(queue::QueueBudget::with_limit(1));
        let _held = b3.charge(1);
        assert!(b3.full());
        let b3_wake = b3.clone();
        ok!(kernel::workqueue::system_percpu().try_spawn(GFP_KERNEL, move || {
            kernel::time::delay::fsleep(kernel::time::Delta::from_millis(20));
            b3_wake.close();
        }));
        assert_eq!(b3.wait_for_room(), Ok(()));
        assert!(!b3.full());
    }

    #[test]
    fn test_queue_budget_min_charge_and_terminal_wake() {
        assert_eq!(queue::deferred_budget_units(0, 0, 0), queue::BUDGET_COMMAND_UNITS);
        assert_eq!(queue::deferred_budget_units(0, 2, 1), queue::BUDGET_COMMAND_UNITS);
        assert_eq!(
            queue::deferred_budget_units(2, 3, 1),
            2 * queue::BUDGET_COMMAND_UNITS + 4
        );

        let budget = ok!(queue::QueueBudget::with_limit(queue::BUDGET_COMMAND_UNITS));
        let _hold = budget.charge(queue::deferred_budget_units(0, 0, 0));
        assert!(budget.full());
        /* When terminal health flips false while full, wait_for_room_while returns cleanly. */
        let mut checks = 0u32;
        assert!(budget
            .wait_for_room_while(|| {
                checks += 1;
                checks < 2
            })
            .is_ok());
        assert_eq!(checks, 2);
    }

    #[test]
    fn test_g16g_zls_depth_only_admission() {
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rsz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let decode = |r: &uapi::drm_aurora_pkt_render, lim: &ring::RenderLimits| {
            let mut buf = [0u8; 512];
            let hdr = pkt_hdr(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16, hsz + rsz);
            let off = put_pod(&mut buf, 0, &hdr);
            put_pod(&mut buf, off, r);
            ring::decode_packet(buf.get(..hsz + rsz).ok_or(EFAULT)?, lim, None).map(|_| ())
        };
        /* Every Classic G15 and G16 advertises and admits depth-only ZLS control bit 0. */
        let zls_bit = u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_ZLS_DEPTH_ONLY);
        let prior_bits =
            u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_KICK_NO_QUERY_ACCESS)
                | u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_EXACT_COMPUTE_PRIOR)
                | u64::from(
                    uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_QUEUE_PROGRESS_TIMELINE,
                )
                | u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_PLACEMENT);
        eqs!(zls_bit => 1u64 << 21, zls_bit & prior_bits => 0);
        let supported = [0x8122, 0x6030, 0x6031, 0x6032, 0x6034, 0x8132];
        for spec in &chip::CHIPS {
            let want = supported.contains(&spec.chip_id);
            eqs!(
                spec.supports_zls_depth_only() => want,
                ring::RenderLimits::of(spec).zls_depth_only => want,
            );
        }
        let g16g = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8132)));
        let g15s = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x6030)));
        let g15g = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8122)));
        let depth_only = uapi::drm_aurora_pkt_render {
            width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 0,
            utile_width_px: 32, utile_height_px: 32, vdm_ctrl_stream_base: 0x10_1000_0000,
            isp_scissor_base: 0x10_1000_1000, depth_base: 0x10_2000_0000, stencil_base: 0,
            zls_ctrl: 1 | (1 << 19), ..Default::default()
        };
        /* Exercise depth store, depth load and both together on each advertised layout. */
        for id in supported {
            let lim = ring::RenderLimits::of(ok!(chip::lookup_by_id(id)));
            for ctrl in [1 | (1 << 19), 1 | (1 << 15), 1 | (1 << 15) | (1 << 19)] {
                let p = uapi::drm_aurora_pkt_render { zls_ctrl: ctrl, ..depth_only };
                checks!(decode(&p, &lim).is_ok());
            }
        }
        /* G15S also refuses every depth-only precondition violation with EINVAL. */
        eqs!(
            decode(
                &uapi::drm_aurora_pkt_render { sample_size_bytes: 4, ..depth_only },
                &g15s
            ).err() => Some(EINVAL)
        );
        /* Every depth-only precondition violation is refused with EINVAL on G15G and G16G. */
        let bad: [&dyn Fn(&mut uapi::drm_aurora_pkt_render); 6] = [
            &|r| r.samples = 2, &|r| r.sample_size_bytes = 4, &|r| r.depth_base = 0,
            &|r| r.stencil_base = 0x10_3000_0000, &|r| r.zls_ctrl = 1,
            &|r| r.zls_ctrl = 1 | (1 << 19) | (1 << 20),
        ];
        for edit in bad {
            let mut pkt = depth_only;
            edit(&mut pkt);
            eqs!(decode(&pkt, &g15g).err() => Some(EINVAL),
                decode(&pkt, &g16g).err() => Some(EINVAL));
        }
    }

    #[test]
    fn test_classic_cooling_and_clpc_ceilings() {
        assert_eq!(power::effective_pmp_cooling_level(0, 5, 2), 5);
        assert_eq!(
            power::effective_pmp_cooling_level(0, power::COOLING_MAX, 0),
            power::COOLING_MAX
        );
        assert_eq!(power::effective_pmp_cooling_level(6, 2, 3), 6);
        assert_eq!(power::effective_pmp_cooling_level(1, 2, 7), 7);
        assert_eq!(power::cooling_ceiling(9, 0), 9);
        assert_eq!(power::cooling_ceiling(9, 1), 8);
        assert_eq!(power::cooling_ceiling(9, 7), 2);
        assert_eq!(power::cooling_ceiling(9, power::COOLING_MAX), 1);
        assert_eq!(power::cooling_ceiling(10, power::COOLING_MAX), 1);
        assert_eq!(power::next_cooling_sample_ns(None, 10_000_000), power::SAMPLE_NS);
        assert_eq!(
            power::next_cooling_sample_ns(Some(10_000_000), 10_000_000),
            power::SAMPLE_NS
        );
        assert_eq!(
            power::next_cooling_sample_ns(Some(10_000_000), 12_000_000),
            3_000_000
        );
        assert_eq!(
            power::next_cooling_sample_ns(Some(10_000_000), 15_000_000),
            1_000_000
        );
        assert_eq!(power::cooling_ceiling(7, power::COOLING_MAX), 1);

        assert_eq!(power::clpc_cap_ceiling(9, 0, 8), 9);
        assert_eq!(power::clpc_cap_ceiling(9, 0, 0), 9);
        assert_eq!(power::clpc_cap_ceiling(9, 8, 8), 1);
        assert_eq!(power::clpc_cap_ceiling(9, 12, 8), 1);
        let mut prev = 9u32;
        for lvl in 1..=8 {
            let cur = power::clpc_cap_ceiling(9, lvl, 8);
            assert!(cur <= prev && cur >= 1);
            prev = cur;
        }
        assert_eq!(prev, 1);

        let limits = power::ZoneLimits {
            release_mc: 85_000,
            hot_mc: 95_000,
            critical_mc: 105_000,
        };
        assert!(limits.is_valid());
        let mut zb = power::ZoneBackstop::new();
        assert!(zb.is_unsettled());
        let mut now = 1_000_000_000u64;
        for _ in 0..12 {
            assert_eq!(zb.sample(now, 1, 50_000, Some(limits), false), power::COOLING_MAX);
            now += power::ZONE_CONFIRM_NS;
        }
        assert!(zb.is_unsettled());
        let mut seq = 2u64;
        for _ in 0..power::ZONE_CONFIRM_READS {
            now += power::ZONE_CONFIRM_NS;
            let _ = zb.sample(now, seq, 50_000, Some(limits), false);
            seq += 1;
        }
        for expected in (0..power::COOLING_MAX).rev() {
            now += power::ZONE_RELEASE_NS;
            assert_eq!(
                zb.sample(now, seq, 50_000, Some(limits), false),
                expected
            );
            seq += 1;
        }
        assert!(!zb.is_unsettled());

        now += power::ZONE_CONFIRM_NS;
        assert_eq!(
            zb.sample_cached(now, seq, 45_000, Some(limits), false, true),
            power::COOLING_MAX
        );
        assert!(zb.is_unsettled());
        zb.observe(now, 6);
        assert_eq!(
            zb.sample(now + power::ZONE_CONFIRM_NS, seq + 1, 105_000, Some(limits), false),
            power::COOLING_MAX
        );
    }

    #[test]
    fn test_m5_demand_effort() {
        use power::{m5_submission_effort, M5Effort, EFFORT_IDLE_HOLD_NS, FULL_EFFORT};

        let mut e = M5Effort::new();
        let t0 = 1_000_000_000u64;

        // Light paced compositing: no waiters, not GPU-bound -> 0 on M5, FULL_EFFORT on non-M5.
        assert!(!e.note_bound(false));
        assert!(!e.note_waiters(t0, (0, 0)));
        assert!(!e.note_compute_waiters(t0, (0, 0)));
        assert_eq!(m5_submission_effort(true, &e), 0);
        assert_eq!(m5_submission_effort(false, &e), FULL_EFFORT);

        // Active host waiter lifts M5 effort to FULL_EFFORT and holds for EFFORT_IDLE_HOLD_NS.
        assert!(e.note_waiters(t0 + 1_000_000, (1, 1)));
        assert_eq!(m5_submission_effort(true, &e), FULL_EFFORT);
        assert!(!e.note_waiters(t0 + 1_000_000 + EFFORT_IDLE_HOLD_NS - 1, (0, 1)));
        assert_eq!(m5_submission_effort(true, &e), FULL_EFFORT);
        assert!(e.note_waiters(t0 + 1_000_000 + EFFORT_IDLE_HOLD_NS, (0, 1)));
        assert_eq!(m5_submission_effort(true, &e), 0);

        // A wait that began and completed between polls still lifts via seen_waits delta.
        let t1 = t0 + 50_000_000;
        assert!(e.note_waiters(t1, (0, 2)));
        assert_eq!(m5_submission_effort(true, &e), FULL_EFFORT);
        assert!(e.note_waiters(t1 + EFFORT_IDLE_HOLD_NS, (0, 2)));
        assert_eq!(m5_submission_effort(true, &e), 0);

        // Pure-compute waiter lifts M5 effort independently and decays after 16 ms.
        let t2 = t1 + 50_000_000;
        assert!(e.note_compute_waiters(t2, (1, 1)));
        assert_eq!(m5_submission_effort(true, &e), FULL_EFFORT);
        assert!(!e.note_compute_waiters(t2 + EFFORT_IDLE_HOLD_NS - 1, (0, 1)));
        assert_eq!(m5_submission_effort(true, &e), FULL_EFFORT);
        assert!(e.note_compute_waiters(t2 + EFFORT_IDLE_HOLD_NS, (0, 1)));
        assert_eq!(m5_submission_effort(true, &e), 0);

        // Sustained GPU-bound loop lifts without host waiters and drops once unbound.
        assert!(e.note_bound(true));
        assert_eq!(m5_submission_effort(true, &e), FULL_EFFORT);
        assert!(e.note_bound(false));
        assert_eq!(m5_submission_effort(true, &e), 0);

        // Reset clears latched state (suspend / quiesce).
        assert!(e.note_bound(true));
        assert!(e.note_waiters(t2 + 100_000_000, (1, 3)));
        assert_eq!(m5_submission_effort(true, &e), FULL_EFFORT);
        e.reset();
        assert_eq!(m5_submission_effort(true, &e), 0);
    }

    /// The A18 Pro runs the M5 firmware protocol from 27.2 on, but its GPU stalls at effort 0.
    #[test]
    fn test_demand_effort_chips() {
        let base = ok!(chip::lookup_by_id(0x8140));
        for ver in [[26, 6, 2], [27, 2, 0]] {
            assert!(!chip::select_sksm_for_fw(base, ver).has_demand_effort());
        }
        for id in [0x6050, 0x8142] {
            assert!(ok!(chip::lookup_by_id(id)).has_demand_effort());
        }
        for id in [0x6040, 0x6041, 0x8132] {
            assert!(!ok!(chip::lookup_by_id(id)).has_demand_effort());
        }
    }

    #[test]
    fn test_m5_exported_out_fence_waiter_tracking() {
        use kernel::dma_fence::{FenceChain, RawDmaFence};
        let slot = stamp_slot!(24, 0);
        let (w0, c0) = shim::out_waiters();
        let (cw0, cc0) = shim::out_compute_waiters();

        // 1) Exported render fence: host wait increments out_waiters, not out_compute_waiters.
        let (f_rend, s_rend) = ok!(slot.push(false));
        let out_rend = ok!(shim::OutFence::new()).arm_exported(&[f_rend.raw()], None, false);
        eqs!(shim::out_waiters() => (w0, c0), shim::out_compute_waiters() => (cw0, cc0));
        // SAFETY: `out_rend` is a live `dma_fence` reference owned by this test.
        unsafe { kernel::bindings::dma_fence_enable_signaling(out_rend.raw()) };
        eqs!(
            shim::out_waiters() => (w0 + 1, c0 + 1),
            shim::out_compute_waiters() => (cw0, cc0)
        );
        eqs!(slot.retire_hardirq(s_rend, 1) => 1);
        ok!(shim::fence_wait(out_rend.raw(), 1000));
        eqs!(
            shim::out_waiters() => (w0, c0 + 1),
            shim::out_compute_waiters() => (cw0, cc0)
        );

        // 2) Exported pure-compute fence: host wait increments both waiter pairs.
        let (f_comp, s_comp) = ok!(slot.push(true));
        let out_comp = ok!(shim::OutFence::new()).arm_exported(&[f_comp.raw()], None, true);
        // SAFETY: `out_comp` is a live `dma_fence` reference owned by this test.
        unsafe { kernel::bindings::dma_fence_enable_signaling(out_comp.raw()) };
        eqs!(
            shim::out_waiters() => (w0 + 1, c0 + 2),
            shim::out_compute_waiters() => (cw0 + 1, cc0 + 1)
        );
        eqs!(slot.retire_hardirq(s_comp, 1) => 1);
        ok!(shim::fence_wait(out_comp.raw(), 1000));
        eqs!(
            shim::out_waiters() => (w0, c0 + 2),
            shim::out_compute_waiters() => (cw0, cc0 + 1)
        );

        // 3) Internal scope chaining over an exported fence unwraps to inner non-exported
        //    children: it does not count as a host waiter AND leaves out_prev un-signaled so a
        //    subsequent host wait on out_prev still counts and lifts effort.
        let (f_prev, s_prev) = ok!(slot.push(true));
        let (f_next, s_next) = ok!(slot.push(true));
        let out_prev = ok!(shim::OutFence::new()).arm_exported(&[f_prev.raw()], None, true);
        let out_chained = ok!(shim::OutFence::new()).arm_exported(
            &[out_prev.raw(), f_next.raw()], None, true,
        );
        eqs!(
            shim::out_waiters() => (w0, c0 + 2),
            shim::out_compute_waiters() => (cw0, cc0 + 1)
        );
        // Host wait on out_prev AFTER out_chained was armed over it still increments by 1.
        // SAFETY: `out_prev` is a live `dma_fence` reference owned by this test.
        unsafe { kernel::bindings::dma_fence_enable_signaling(out_prev.raw()) };
        eqs!(
            shim::out_waiters() => (w0 + 1, c0 + 3),
            shim::out_compute_waiters() => (cw0 + 1, cc0 + 2)
        );
        // Waiting on the chained fence itself also counts.
        // SAFETY: `out_chained` is a live `dma_fence` reference owned by this test.
        unsafe { kernel::bindings::dma_fence_enable_signaling(out_chained.raw()) };
        eqs!(
            shim::out_waiters() => (w0 + 2, c0 + 4),
            shim::out_compute_waiters() => (cw0 + 2, cc0 + 3)
        );
        eqs!(slot.retire_hardirq(s_next, 1) => 2);
        ok!(shim::fence_wait(out_prev.raw(), 1000));
        ok!(shim::fence_wait(out_chained.raw(), 1000));
        let _ = s_prev;
        eqs!(
            shim::out_waiters() => (w0, c0 + 4),
            shim::out_compute_waiters() => (cw0, cc0 + 3)
        );

        // 4) Idle queue submits frame N (anchor_fence_N on cumulative timeline), then frame N+1
        //    builds its scope via ProgressTimeline::scope_prev() (inner chain). A subsequent host
        //    wait on frame N's anchor fence must still count and lift effort.
        let mut page = uapi::drm_aurora_queue_progress {
            ring_cons: 0, pad: 0, completed_timeline: 0,
        };
        let so = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        // SAFETY: `page` outlives `tl` and `tl.detach()` runs before `page` drops.
        let tl = ok!(unsafe { shim::ProgressTimeline::new(&raw mut page.completed_timeline) });
        let (fn0, sn0) = ok!(slot.push(false));
        let anchor_n = ok!(shim::OutFence::new()).arm_exported(&[fn0.raw()], None, false);
        so.add_point(ok!(FenceChain::new()), &anchor_n, 1);
        tl.arm_syncobj(ok!(shim::TimelineNode::new()), &so, &anchor_n, &fn0, 1);
        let prev_head = ok!(so.fence_get());
        let scope_prev = ok!(tl.scope_prev(&prev_head));
        let (fn1, sn1) = ok!(slot.push(false));
        let scope_n1 = ok!(shim::OutFence::new()).arm_exported(
            &[scope_prev.raw(), fn1.raw()], None, false,
        );
        eqs!(
            shim::out_waiters() => (w0, c0 + 4),
            shim::out_compute_waiters() => (cw0, cc0 + 3)
        );
        // Host waits on frame N's anchor fence AFTER frame N+1 armed its scope.
        // SAFETY: `anchor_n` is a live `dma_fence` reference owned by this test.
        unsafe { kernel::bindings::dma_fence_enable_signaling(anchor_n.raw()) };
        eqs!(
            shim::out_waiters() => (w0 + 1, c0 + 5),
            shim::out_compute_waiters() => (cw0, cc0 + 3)
        );
        eqs!(slot.retire_hardirq(sn0, 1) => 1);
        ok!(shim::fence_wait(anchor_n.raw(), 1000));
        eqs!(shim::out_waiters() => (w0, c0 + 5), page.completed_timeline => 1);
        eqs!(slot.retire_hardirq(sn1, 1) => 1);
        ok!(shim::fence_wait(scope_n1.raw(), 1000));
        tl.detach();

        // 5) Unwrapping exported inputs must never drop sibling fences when AURORA_OUT_CHILDREN
        //    (8) would overflow: an 8-child exported fence plus a live sibling keeps the sibling
        //    attached so the combined fence cannot signal before the sibling finishes.
        let (f0, _s0) = ok!(slot.push(false));
        let (f1, _s1) = ok!(slot.push(false));
        let (f2, _s2) = ok!(slot.push(false));
        let (f3, _s3) = ok!(slot.push(false));
        let (f4, _s4) = ok!(slot.push(false));
        let (f5, _s5) = ok!(slot.push(false));
        let (f6, _s6) = ok!(slot.push(false));
        let (f7, s7) = ok!(slot.push(false));
        let (f_sib, s_sib) = ok!(slot.push(false));
        let out_full = ok!(shim::OutFence::new()).arm_exported(
            &[
                f0.raw(), f1.raw(), f2.raw(), f3.raw(),
                f4.raw(), f5.raw(), f6.raw(), f7.raw(),
            ],
            None,
            false,
        );
        let out_with_sib = ok!(shim::OutFence::new()).arm_exported(
            &[out_full.raw(), f_sib.raw()], None, false,
        );
        eqs!(slot.retire_hardirq(s7, 1) => 8);
        ok!(shim::fence_wait(out_full.raw(), 1000));
        // SAFETY: `out_with_sib` is a live `dma_fence` reference owned by this test.
        assert!(!unsafe { kernel::bindings::dma_fence_is_signaled(out_with_sib.raw()) });
        eqs!(slot.retire_hardirq(s_sib, 1) => 1);
        ok!(shim::fence_wait(out_with_sib.raw(), 1000));

        // 6) Repeated cumulative-only timeline submissions must garbage-collect signaled
        //    inner_chain nodes instead of pinning every finished hardware fence until detach.
        let mut page2 = uapi::drm_aurora_queue_progress {
            ring_cons: 0, pad: 0, completed_timeline: 0,
        };
        let so2 = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        // SAFETY: `page2` outlives `tl2` and `tl2.detach()` runs before `page2` drops.
        let tl2 = ok!(unsafe { shim::ProgressTimeline::new(&raw mut page2.completed_timeline) });
        let (f_first, s_first) = ok!(slot.push(false));
        {
            let a1 = ok!(shim::OutFence::new()).arm_exported(&[f_first.raw()], None, false);
            so2.add_point(ok!(FenceChain::new()), &a1, 1);
            tl2.arm_syncobj(ok!(shim::TimelineNode::new()), &so2, &a1, &f_first, 1);
            eqs!(slot.retire_hardirq(s_first, 1) => 1);
            ok!(shim::fence_wait(a1.raw(), 1000));
        }
        for pt in 2u64..=16 {
            let (fk, sk) = ok!(slot.push(false));
            let ak = ok!(shim::OutFence::new()).arm_exported(&[fk.raw()], None, false);
            so2.add_point(ok!(FenceChain::new()), &ak, pt);
            tl2.arm_syncobj(ok!(shim::TimelineNode::new()), &so2, &ak, &fk, pt);
            eqs!(slot.retire_hardirq(sk, 1) => 1);
            ok!(shim::fence_wait(ak.raw(), 1000));
        }
        // Only this test's local `f_first` handle should remain; inner_chain GC dropped the rest.
        // SAFETY: `f_first` is a live `dma_fence` reference owned by this test.
        let first_refs = unsafe { (*f_first.raw()).refcount.refcount.refs.counter };
        assert_eq!(first_refs, 1);
        tl2.detach();
    }

    #[test]
    fn test_out_fence_signalled_drops_children() {
        use kernel::dma_fence::RawDmaFence;
        // SAFETY: the caller passes a live `dma_fence` reference.
        let refs = |f: *mut kernel::bindings::dma_fence| unsafe {
            (*f).refcount.refcount.refs.counter
        };
        let lock = ok!(kernel::sync::Arc::pin_init(
            kernel::sync::new_spinlock_irq!(()), GFP_KERNEL,
        ));
        let slot = stamp_slot!(25, 0);
        let (f, s) = ok!(slot.push(false));
        let inner = ok!(shim::OutFence::new()).arm(&[f.raw()], None);
        let outer = ok!(shim::OutFence::new()).arm(&[inner.raw()], None);
        {
            /* Stamps retire with interrupts off under the firmware's slot table lock. */
            let _guard = lock.lock();
            eqs!(slot.retire_hardirq(s, 1) => 1);
        }
        ok!(shim::fence_wait(outer.raw(), 1000));
        /* Without a retiring stamp on this CPU the completion runs from irq_work: let it end. */
        kernel::time::delay::fsleep(kernel::time::Delta::from_millis(20));
        eqs!(refs(inner.raw()) => 1, refs(f.raw()) => 1);
    }

    #[test]
    fn test_out_fence_nested_release() {
        use kernel::dma_fence::RawDmaFence;
        const DEPTH: usize = 4096;
        for exported in [false, true] {
            let first = ok!(shim::OutFence::new()).defer();
            let mut last = first.clone();
            for _ in 0..DEPTH {
                let out = ok!(shim::OutFence::new());
                last = if exported {
                    out.arm_exported(&[last.raw()], None, false)
                } else {
                    out.arm(&[last.raw()], None)
                };
            }
            assert!(!shim::fence_is_signaled(last.raw()));
            shim::out_resolve(&first, &[], None);
            ok!(shim::fence_wait(last.raw(), 30_000));
            drop(first);
            drop(last);
        }
    }

    #[test]
    fn test_j700_26b123_profile_initdata_pools_and_commands() {
        fn rd32(b: &[u8], off: usize) -> u32 {
            u32::from_le_bytes(ok!((*ok!(b.get(off..off + 4))).try_into()))
        }
        fn rd64(b: &[u8], off: usize) -> u64 {
            u64::from_le_bytes(ok!((*ok!(b.get(off..off + 8))).try_into()))
        }

        #[inline(never)]
        fn check_loader_opps(board: &chip::M5Board, out: &mut Option<KVBox<chip::M5PerfRows>>) {
            let table = ok!(board.perf_states);
            let pick = ok!(board.loader_rows);
            assert_eq!(pick.len(), 11);
            let mut hz = [0u64; 16];
            let mut core = [[0u32; chip::M5_PERF_TABLES]; 16];
            let mut sram = [[0u32; chip::M5_PERF_TABLES]; 16];
            let cells = [1u32; 16];
            let mut sram_cells = [1u32; 16];
            {
                let empty = chip::M5PerfRows::with_loader_voltages(
                    board,
                    table,
                    chip::LoaderOpps {
                        hz: &hz,
                        core_uv: &core,
                        sram_uv: &sram,
                        cells: &cells,
                        sram_cells: &sram_cells,
                    },
                    None,
                );
                assert_eq!(empty.loader, Err(chip::LoaderOppError::NotFilled));
            }
            /* The loader fills one core and one SRAM cell a state, the SRAM voltage being the
             * board's 765 mV SRAM floor or the core voltage above it. */
            for (state, &src) in pick.iter().enumerate() {
                hz[src] = u64::from(table[state].0) * 1_000_000;
                let delta = if state > 0 { 5 } else { 0 };
                core[src][0] = (table[state].1[0] + delta) * 1000;
                sram[src][0] = core[src][0].max(765_000);
            }
            check_loader_refusals(board, &hz, &mut core, &mut sram, &cells, &mut sram_cells);
            {
                let short_rows = chip::M5PerfRows::with_loader_voltages(
                    board,
                    table,
                    chip::LoaderOpps {
                        hz: &hz[..15],
                        core_uv: &core[..15],
                        sram_uv: &sram[..15],
                        cells: &cells[..15],
                        sram_cells: &sram_cells[..15],
                    },
                    None,
                );
                assert!(short_rows.loader.is_err());
            }
            let rows = chip::M5PerfRows::with_loader_voltages(
                board,
                table,
                chip::LoaderOpps {
                    hz: &hz,
                    core_uv: &core,
                    sram_uv: &sram,
                    cells: &cells,
                    sram_cells: &sram_cells,
                },
                None,
            );
            assert_eq!(rows.loader, Ok(10));
            assert_eq!(
                chip::m5_operand_for(1, true),
                chip::M5Operand { bank: 0x9000, tail: 0x13000, size: 0x14000 }
            );
            assert_eq!(rows.states[0].1[0], 125);
            assert_eq!(rows.states[0].2[0], 765);
            assert_eq!(rows.states[1].1[0], 610);
            assert_eq!(rows.states[1].2[0], 765);
            assert_eq!(rows.states[6].1[0], 805);
            assert_eq!(rows.states[6].2[0], 805);
            *out = Some(ok!(KVBox::new(rows, GFP_KERNEL)));
        }

        #[inline(never)]
        fn loader_of(
            board: &chip::M5Board,
            hz: &[u64],
            core: &[[u32; chip::M5_PERF_TABLES]],
            sram: &[[u32; chip::M5_PERF_TABLES]],
            cells: &[u32],
            sram_cells: &[u32],
        ) -> Result<usize, chip::LoaderOppError> {
            let opps = chip::LoaderOpps { hz, core_uv: core, sram_uv: sram, cells, sram_cells };
            let table = board.perf_states.ok_or(chip::LoaderOppError::Shape)?;
            chip::M5PerfRows::with_loader_voltages(board, table, opps, None).loader
        }

        /* A loader-required board starts only on the machine's own voltages: no SRAM floor
         * stands in for SRAM cells the DT lacks or the loader left at zero, and a voltage may
         * lie 100 mV (not 50) from the board's table. Every case is undone before the next. */
        #[inline(never)]
        fn check_loader_refusals(
            board: &chip::M5Board,
            hz: &[u64; 16],
            core: &mut [[u32; chip::M5_PERF_TABLES]; 16],
            sram: &mut [[u32; chip::M5_PERF_TABLES]; 16],
            cells: &[u32; 16],
            sram_cells: &mut [u32; 16],
        ) {
            use chip::LoaderOppError as E;
            let pick = ok!(board.loader_rows);
            assert!(board.loader_required);
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Ok(10));
            /* A device tree without SRAM cells. */
            sram_cells[pick[3]] = 0;
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Err(E::Shape));
            sram_cells[pick[3]] = 1;
            /* SRAM cells no loader filled, under core voltages it did. */
            let saved = *sram;
            *sram = [[0; chip::M5_PERF_TABLES]; 16];
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Err(E::Voltage(0)));
            sram[pick[0]][0] = saved[pick[0]][0];
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Err(E::Voltage(1)));
            *sram = saved;
            /* Another part's bin 75 mV from the board's table is taken, 115 mV is not. */
            core[pick[5]][0] -= 80_000;
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Ok(10));
            core[pick[5]][0] -= 40_000;
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Err(E::Voltage(5)));
            core[pick[5]][0] += 120_000;
            /* The same slack on the SRAM voltage. */
            sram[pick[7]][0] += 95_000;
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Ok(10));
            sram[pick[7]][0] += 10_000;
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Err(E::Voltage(7)));
            sram[pick[7]][0] -= 105_000;
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Ok(10));
        }

        #[inline(never)]
        fn check_initdata(
            j700: &'static chip::ChipSpec,
            prof: &'static abi::AbiProfile,
            rows: KVBox<chip::M5PerfRows>,
        ) {
            let mut root = kbuf!(0xc000);
            let mut region_a = kbuf!(0x4000);
            let mut bundle = kbuf!(0x30000);
            let mut priv_cluster = kbuf!(0x180000);
            let mut policy = kbuf!(0x4000);
            let mut qos = kbuf!(0x4000);
            let mut zero_page = kbuf!(0x4000);
            let mut log_buf = kbuf!(0x4000);
            let mut fwctl = kbuf!(0x4000);
            let mut pb_desc = kbuf!(0x4000);
            let mut pp_desc = kbuf!(0x4000);
            let mut comp_ring0 = kbuf!(0xa0000);
            let mut comp_ring1 = kbuf!(0x4000);
            let buf = |v: &mut KVec<u8>, gpu_va: u64| initdata::FwBuf {
                cpu: v.as_mut_ptr(),
                pages_ptr: core::ptr::null(),
                nr_pages: 0,
                gpu_va,
                size: v.len(),
            };
            let mut idata = initdata::InitData {
                profile: prof,
                root: buf(&mut root, 0xffff_fc20_0010_0000),
                region_a: buf(&mut region_a, 0xffff_fc20_0011_0000),
                fwctl: buf(&mut fwctl, 0xffff_fc20_0012_0000),
                log_buf: buf(&mut log_buf, 0xffff_fc20_0013_0000),
                bundle: buf(&mut bundle, 0xffff_fc20_0014_0000),
                priv_cluster: buf(&mut priv_cluster, 0xffff_fc20_0020_0000),
                hwdata_b: initdata::FwBuf::empty(),
                policy: buf(&mut policy, 0xffff_fc20_0040_0000),
                qos: buf(&mut qos, 0xffff_fc20_0041_0000),
                zero_page: buf(&mut zero_page, 0xffff_fc20_0042_0000),
                pb_desc: buf(&mut pb_desc, 0xffff_fc20_0043_0000),
                page_pool_desc: buf(&mut pp_desc, 0xffff_fc20_0044_0000),
                comp_ring0: buf(&mut comp_ring0, 0xffff_fc20_0050_0000),
                comp_ring1: buf(&mut comp_ring1, 0xffff_fc20_0060_0000),
                lower_uma: initdata::FwBuf::empty(),
                lower_param: initdata::FwBuf::empty(),
                pri_ctrl_state: core::ptr::null_mut(),
                sec_ctrl_state: core::ptr::null_mut(),
                pri_devctl_ring: core::ptr::null_mut(),
                sec_devctl_ring: core::ptr::null_mut(),
                event_state: core::ptr::null_mut(),
                event_ring: core::ptr::null_mut(),
                sec_event_state: core::ptr::null_mut(),
                sec_event_ring: core::ptr::null_mut(),
                work_states: [core::ptr::null_mut(); 12],
                work_rings: [core::ptr::null_mut(); 12],
                ready_ctrl_word: core::ptr::null_mut(),
                pri_devctl_prod: 0,
            };
            let topo = chip::Topology::discover(j700, core::ptr::null_mut(), 0, false);
            let mut opp = chip::OppTable::load(core::ptr::null_mut(), false, 765);
            opp.count = 10;
            opp.lanes = 1;
            opp.m5_rows = KBox::new(*rows, GFP_KERNEL).ok();
            for i in 0..10usize {
                opp.freq_mhz[i] = chip::J700_STATE_MHZ[i + 1];
                opp.volt_mv[i] = 650 + (i as u32) * 35;
                opp.sram_mv[i] = (740 + (i as u32) * 20).max(765);
            }
            initdata::populate_sksm_bundle(j700, &topo, None, &opp, &mut idata);
            assert_eq!(rd64(&root, 0x00), abi::ROOT_VER_SKSM_26B123);
            assert_eq!(rd64(&root, 0x18), 0xffff_fc20_0014_0000 + 0x1f540);
            assert_eq!(rd32(&root, 0x8000 + 0x28), 1);
            assert_eq!(rd64(&root, 0x8000 + 0x18), 0xffff_fc20_0014_0000 + 0x23a00);
            assert_eq!(rd32(&bundle, 0x23a00 + 0x300), 4);
            assert_eq!(rd64(&bundle, 0x2728), 1);
            assert_eq!(rd32(&bundle, 0x2730), 256);
            assert_eq!(rd32(&bundle, 0x2660), 4);
            assert_eq!(rd32(&bundle, 0x2684), 5);
        }

        #[inline(never)]
        fn check_compute() {
            let mut cd = kbuf!(0x1000);
            let cargs = cmd::SksmComputeArgs {
                desc_low_va: 0x70_0404_0000,
                preempt_gva: 0x11_0400_0000,
                operand_gva: 0x11_0401_0000,
                usage_gva: 0x11_0402_0000,
                usage_fw_va: 0xffff_fc20_0080_0000,
                cdm_base_va: 0x40_0010_0000,
                cdm_end_va: 0x40_0010_0100,
                sampler_heap_va: 0,
                sampler_count: 0,
                usc_exec_base: 0x100_0000_0000,
                work_state_va: 0x80_0001_0000,
                work_state_word: 0x2a,
                free_list_slot: 32,
                free_list_control_va: 0xffff_fc20_0081_0000,
                stamp_va: 0x80_0002_0000,
                aux_stamp_va: 0x80_0002_0008,
                status_va: [0x80_0003_0000, 0x80_0003_0008],
                ts_start_va: 0x80_0004_0000,
                ts_end_va: 0x80_0004_0008,
                qid: 32,
                context_id: 6,
                context_generation: 1,
                kick_ts: 1,
                kick_count: 3,
                parent_pipelined: true,
                stamp_val: 0x100,
                num_clusters: 1,
                matrix_ops: false,
                resource_control: resources::J813_DEFAULT_RESOURCE_CONTROL,
                resource_policy: resources::G17P_DEFAULT_RESOURCE_POLICY,
                g18_resource_word: 0,
                g18_sma_units: 0,
                channel_index: 0,
                g17d: false,
                j813: true,
                g17p_regs: true,
                ray: rt::ComputeRay::default(),
            };
            cmd::encode_sksm_compute_m5(&mut cd, &cargs);
            assert_eq!(rd32(&cd, 0x748), 36);
            assert_eq!(rd64(&cd, 0xfb2), cargs.free_list_control_va);
            assert_eq!(rd64(&cd, 0xfb2 + 0x21), 0x0400_0000_0000_0002);
            let mut ke = [0u8; 0x200];
            cmd::encode_sksm_kick_entry_for(
                &mut ke, 32, 2, 1, 0, true, &[], 0xffff_fc20_0010_0000, 0x70_0404_0000,
                0xffff_fc20_0020_0000, 32, 6, true, false, true, true, false, false,
            );
            assert_eq!(rd64(&ke, 0x130), 1 << 6);
            assert_eq!(rd64(&ke, 0x138), 0);
            assert_eq!(rd64(&ke, 0x150) >> 43, 34);
            assert_eq!(rd64(&ke, 0x180), 1);
        }

        #[inline(never)]
        fn check_render_templates() {
            let (mut ta, mut fs) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
            let pkt = uapi::drm_aurora_pkt_render {
                vdm_ctrl_stream_base: 0x40_0010_0000,
                isp_scissor_base: 0x40_0020_0000,
                width_px: 640,
                height_px: 480,
                layers: 1,
                samples: 1,
                utile_width_px: 32,
                utile_height_px: 32,
                sample_size_bytes: 4,
                ..Default::default()
            };
            let mut rargs = cmd::SksmRenderArgs {
                pkt: &pkt,
                usc_exec_base: 0x100_0000_0000,
                context_id: 6,
                context_generation: 1,
                pb_slot: 2,
                cluster_affinity: 0,
                fl_slot: 129,
                fl_ctrl_va: 0xffff_fc20_0081_0000,
                kick_record_va: 0xffff_fc20_0082_0000,
                pb_va: 0x10_0200_0000,
                scene_va: 0x10_0208_0000,
                scene_end_va: 0x10_0208_4000,
                pm_scratch: 0x10_0204_0000,
                pm_metric: 0x10_0202_0000,
                tilemap_va: 0x10_0210_0000,
                layermeta_va: 0x10_0211_0000,
                heapmeta_va: 0x10_0212_0000,
                tpc_va: 0x10_0220_0000,
                tpc_size: 0x10000,
                gtp_va: [0; 8],
                deflake_va: 0x10_0230_0000,
                ta_status_va: 0x80_0003_0000,
                fs_status_va: 0x80_0003_0040,
                fs_status_fw_va: 0xffff_fc20_0083_0000,
                aux_fb_va: 0x10_0240_0000,
                ta_usage_fw_va: 0xffff_fc20_0084_0000,
                fs_usage_fw_va: 0xffff_fc20_0085_0000,
                timestamp_va: 0x80_0004_0000,
                ta_qid: 1,
                fs_qid: 2,
                ta_desc_low_va: 0x70_0404_0000,
                fs_desc_low_va: 0x70_0404_4000,
                ta_stamp_va: 0x80_0002_0000,
                ta_aux_stamp_va: 0x80_0002_0008,
                fs_stamp_va: 0x80_0002_0010,
                fs_aux_stamp_va: 0x80_0002_0018,
                ordinal: 0,
                ta_kick_ts: 1,
                fs_kick_ts: 1,
                pass_seq: 1,
                stamp_val: 0x100,
                sgx_2104: 0,
                sgx_210c: 0,
                num_clusters: 1,
                fragment_busy: false,
                ta_notify: true,
                work_state_word: 0x40,
                ta_ids: 0x5_0000_0007,
                fs_ids: 0x5_0000_0006,
                stages: resources::RENDER_DEFAULT_STAGES,
                render_channel: 0,
                fs_aux_control: 3,
                g17d: false,
                j813: true,
                g17p_regs: true,
                mesh_class: resources::MESH_CLASS_NONE,
                mesh_storage: 0,
                ray: [rt::StageRay::default(); 2],
                g18_has_resources: false,
            };
            let mut tpl = ok!(template::TemplateSlot::new_for(true));
            let ((ta_rce, fs_rce), p0) = template::encode(
                ok!(ta.as_mut_slice().try_into()), ok!(fs.as_mut_slice().try_into()), 0, &rargs,
                &mut tpl,
            );
            assert!(ta_rce[0].is_some() && fs_rce[0].is_some());
            assert_eq!(p0, template::Path::Full);
            assert_eq!(rd64(&ta[..], 0x934), rargs.fl_ctrl_va);
            assert_eq!(rd64(&fs[..], 0x21ce), rargs.fl_ctrl_va);
            rargs.ordinal = 1;
            rargs.stamp_val = 0x200;
            let ((_, _), p1) = template::encode(
                ok!(ta.as_mut_slice().try_into()), ok!(fs.as_mut_slice().try_into()), 0, &rargs,
                &mut tpl,
            );
            assert_eq!(p1, template::Path::Verified);
            rargs.ordinal = 2;
            rargs.stamp_val = 0x300;
            let ((_, _), p2) = template::encode(
                ok!(ta.as_mut_slice().try_into()), ok!(fs.as_mut_slice().try_into()), 0, &rargs,
                &mut tpl,
            );
            assert_eq!(p2, template::Path::Patched);
        }

        /* 1. Firmware-version selection: 26.6.2 / < 27.2 keeps HAL200; >= 27.2 picks Common 26B123. */
        let hal200 = ok!(chip::lookup_by_id(0x8140));
        assert!(!hal200.is_m5_family() && !hal200.is_g17p_silicon() && !hal200.is_common26_graph());
        assert!(core::ptr::eq(chip::select_sksm_for_fw(hal200, [0, 0, 0]), hal200));
        assert!(core::ptr::eq(chip::select_sksm_for_fw(hal200, [26, 6, 2]), hal200));
        assert!(core::ptr::eq(chip::select_sksm_for_fw(hal200, [27, 1, 9]), hal200));
        let j700 = chip::select_sksm_for_fw(hal200, [27, 2, 0]);
        assert!(j700.is_m5_family() && j700.is_g17p_silicon() && j700.is_common26_graph());
        assert_eq!(j700.max_tile_buffer_bytes, 49152);
        assert!(j700.has_flag(chip::CHIP_F_FABRIC_BRIDGE));
        assert!(!j700.has_flag(chip::CHIP_F_M5_FW_PREP));
        let limits = ring::RenderLimits::of(j700);
        assert!(!limits.samples8);
        assert_eq!(limits.max_tile_buffer, 49152);
        let prof = abi::select_profile(j700, None);
        assert_eq!(prof.abi_id, abi::PROFILE_HAL300_27_2.abi_id);
        assert_eq!(abi::root_version_word(j700, prof), abi::ROOT_VER_SKSM_26B123);
        assert!(sleep::supported(j700) && sleep::live_clients_supported(j700));

        /* 2. Loader OPP rows: 16 DT rows of core and SRAM cells, picked at J700_LOADER_ROWS. */
        let board = ok!(j700.m5);
        assert!(
            board.loader_required
                && board.j813_forms
                && board.g17p_regs
                && board.common26_graph
        );
        let mut rows = None;
        check_loader_opps(board, &mut rows);
        let rows = ok!(rows);

        /* 3. Compact render layout (54 MiB slices, Metrics mapped in kernel-lower VM) & target arena. */
        let rlay = queue::SksmRenderLayout::new_for_compact(
            cmd::PbLayout::new(true, 8 << 30),
            true,
            true,
            0,
        );
        assert_eq!(rlay.range(queue::RendObj::Metrics), (0x10_0203_0000, 0x4000));
        assert!(rlay.lower_ranges().contains(&rlay.range(queue::RendObj::Metrics)));
        assert_eq!(
            (target::target_arena_start(true, true), target::target_arena_end(true, true)),
            (0x10_6e00_0000, 0x10_8000_0000)
        );

        /* 4. J813 0x40-byte run-list pools and 24-byte G17P page-pool descriptor (word 3 preserved). */
        let play = queue::SksmPoolLayout::m5_with_blocks(board, false, 0x84_0000_0000, 8);
        assert_eq!(play.blk_bytes, 0x10_0000);
        let run_base = board.dir_entries() as usize;
        let first_blk = 0x84_0000_0000u64 + play.table_bytes as u64;
        assert_eq!(play.table_qword(run_base), first_blk | ((0x10_0000u64 >> 12) << 52));
        assert_eq!(
            play.table_qword(run_base + 8),
            (first_blk + 0x10_0000) | ((0x10_0000u64 >> 12) << 52)
        );
        let (mut fl_ctrl, mut fl_row) = ([0u8; 0x100], [0u8; 0x40]);
        play.encode_m5_freelist(32, 0xffff_fe00_0030_0000, [0; 8], &mut fl_ctrl, &mut fl_row);
        assert_eq!(rd32(&fl_ctrl, 0x00), 3);
        assert_eq!(rd32(&fl_ctrl, 0x08), 32);
        assert_eq!(rd64(&fl_ctrl, 0x14), 0x84_0000_0000);
        assert_eq!(rd32(&fl_ctrl, 0x48), 8 * 8);
        assert_eq!(
            rd64(&fl_row, 0x00),
            (u64::from(board.dir_entries()) << 41) | (0x84_0000_0000u64 >> 7)
        );
        assert_eq!(rd64(&fl_row, 0x18), 0);

        /* 5–7. Common 26B123 InitData graph, compute descriptors, and render templates. */
        check_initdata(j700, prof, rows);
        check_compute();
        check_render_templates();
    }

    fn j700_27_2() -> &'static chip::ChipSpec {
        chip::select_sksm_for_fw(chip::lookup_by_id(0x8140).unwrap(), [27, 2, 0])
    }

    /* The A18 Pro on 27.2 runs the M5 command layout over G17P's Gen1 register file (#5996):
     * its compute ray registers take the Gen1 table words, scratch size, tail, stack and window
     * (drm/asahi #6127), while every other M5 board keeps the M5 words. */
    #[test]
    fn test_j700_27_2_compute_ray_gen1_registers() {
        let hal200 = ok!(chip::lookup_by_id(0x8140));
        let limits = ring::RenderLimits::of(j700_27_2());
        checks!(limits.ray == rt::Tier::Gen1Resources, limits.render_ray,
                ring::RenderLimits::of(hal200).ray == rt::Tier::G17p);

        /* Both models from one layout: the Gen2 pool envelope stays, the registers take Gen1. */
        let layout = 0x0130_0000_6001_0070;
        let q = mesa_ray_query(layout, 0x10_0040_0000);
        let gen1 = |q: &uapi::drm_aurora_ray_query| {
            rt::ComputeRay::new(q, rt::Tier::Gen1Resources)
        };
        let m5 = ok!(rt::ComputeRay::new(&q, rt::Tier::M5));
        let ray = ok!(gen1(&q));
        checks!(ray.gen1 == ok!(rt::Gen1Scratch::new(layout)), ray.gen2 == m5.gen2,
                ray.tables == m5.tables, ray.scratch() && ray.traces());
        eqs!((ray.gen1.pages(), ray.gen2.pages(), ray.auxiliary) => (989, 0x3f3, 0));

        let mut d = [0u8; 0x1000];
        let args = cmd::SksmComputeArgs {
            num_clusters: 1, j813: true, g17p_regs: true, ray, ..compute_args()
        };
        cmd::encode_sksm_compute_m5(&mut d, &args);
        let rq = desc_regs_at(&d, 0x40, 0x748);
        eqs!(rq.first().copied() => Some((0x17d9, 1)), compute_checkpoints(&d) => [35, 36, 36, 37],
             rq.len() => 37, rt_reg(&rq, 0x1a141) => None);
        check_rt_tbl(&rq, [0x1a089, 0x1a091, 0x1a059, 0x1a061, 0x1a0b9, 0x1a0c1],
                     ray.tables.gen1_words());
        check_rt_regs(&rq, &[
            (0x1a089, 0x10_0040_0080), (0x1a091, 0xc000_3800), (0x1a059, 0x6f_0000_0000),
            (0x1a061, 0x3feff), (0x1a0b9, 0x100_1002_0000), (0x1a0c1, 0x160_0000_0000),
            (0x101d1, 0x403dd), (0x0d479, rt::G17P_TAIL), (0x1a0e9, 0x70), (0x107a1, 0x160_0000),
        ]);

        /* Without scratch: the native disabled words, no SCS bracket. */
        let tables = ok!(gen1(&mesa_ray_query(0, 0x10_0040_0000)));
        checks!(tables.traces() && !tables.scratch());
        let args = cmd::SksmComputeArgs { ray: tables, ..args };
        cmd::encode_sksm_compute_m5(&mut d, &args);
        let plain = desc_regs_at(&d, 0x40, 0x748);
        eqs!(compute_checkpoints(&d) => [34, 35, 35, 36], plain.len() => 36);
        check_rt_regs(&plain, &[
            (0x1a089, 0x10_0040_0080), (0x101d1, 0), (0x0d479, 0), (0x1a0e9, 8),
            (0x107a1, 0xff_0000),
        ]);
        checks!(plain.iter().all(|&(r, _)| r != 0x17d9));

        /* Gen1 owns its tail, so an auxiliary allocation is refused, with scratch or without; so
         * are cliques without a payload, which enable Gen2 storage but no Gen1 scratch. */
        let mut aux_q = q;
        aux_q.auxiliary = 16;
        let mut lone_aux = mesa_ray_query(0, 0x10_0040_0000);
        lone_aux.auxiliary = 16;
        let mut padded = q;
        padded.pad = 1;
        let cliques = mesa_ray_query((1 << 24) | 8, 0x10_0040_0000);
        checks!(ok!(rt::ComputeRay::new(&cliques, rt::Tier::M5)).gen2.enabled());
        for bad in [aux_q, lone_aux, padded, cliques] {
            eqs!(gen1(&bad).err() => Some(EINVAL));
        }

        /* Other M5 boards keep the M5 table words, Gen2 scratch and auxiliary word. */
        let aux = ok!(rt::ComputeRay::new(&aux_q, rt::Tier::M5));
        cmd::encode_sksm_compute_m5(&mut d, &cmd::SksmComputeArgs { ray: aux, ..compute_args() });
        check_rt_regs(&desc_regs_at(&d, 0x40, 0x748), &[
            (0x1a089, 0x8_0010_0040_0080), (0x1a059, 0x10_0040_0000), (0x1a061, 1),
            (0x101d1, 0x403f3), (0x0d479, 16), (0x1a141, 0x13e_c000),
        ]);
    }

    /* Ray-query features follow the tier: one bit set for each model, never both render bits, and
     * the resource-list bit only while the planner sizes the pools. */
    #[test]
    fn test_ray_query_features_follow_the_tier() {
        const C: u64 = uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_RAY_QUERY as u64;
        const R: u64 = uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_RENDER_RAY_QUERY as u64;
        const L: u64 =
            uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_RAY_QUERY_RESOURCES as u64;
        eqs!((C, R, L) => (1 << 9, 1 << 10, 1 << 28));
        let mut lists = 0;
        for s in chip::CHIPS.iter() {
            let (want, bare) = match ring::rt_tier(s) {
                rt::Tier::None => (0, 0),
                rt::Tier::G17p => (C | R, C | R),
                rt::Tier::Classic if s.classic_layout().supports_render_scs => (C | R, C | R),
                rt::Tier::Classic | rt::Tier::M5 => (C, C),
                rt::Tier::Gen1Resources => { lists += 1; (C | L, C) }
            };
            eqs!(ring::ray_query_features(s, true) => want,
                 ring::ray_query_features(s, false) => bare);
        }
        eqs!(lists => 1, ring::ray_query_features(j700_27_2(), true) => C | L);
    }

    #[test]
    fn test_rt_gen1_resources_stage_rules() {
        let new = |q: &uapi::drm_aurora_ray_query| rt::StageRay::new(q, rt::Tier::Gen1Resources);
        let q = mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000);
        let stage = ok!(new(&q));
        /* The registers take the Gen1 scratch of HAL200's stages, the pool the Gen2 envelope. */
        let hal200 = ok!(rt::StageRay::new(&q, rt::Tier::G17p));
        checks!(stage.enabled(), stage.scratch == hal200.scratch, stage.tables == hal200.tables,
                !ok!(new(&uapi::drm_aurora_ray_query::default())).enabled());
        eqs!((stage.scratch.pages(), stage.pool_pages, hal200.pool_pages) => (989, 0x3f3, 0));
        let edits: [&dyn Fn(&mut uapi::drm_aurora_ray_query); 9] = [
            &|b| b.auxiliary = 8, &|b| b.auxiliary = 4, &|b| b.pad = 1,
            /* Tables without scratch, scratch without tables. */
            &|b| b.scs_layout = 0,
            &|b| *b = uapi::drm_aurora_ray_query { scs_layout: b.scs_layout, ..Default::default() },
            /* Cliques without a payload; a layout without cliques; one no pool holds. */
            &|b| b.scs_layout = (1 << 24) | 8,
            &|b| *b = uapi::drm_aurora_ray_query { scs_layout: 0x1_0070, ..Default::default() },
            &|b| b.scs_layout = 0x0001_0000_0100_ffff,
            &|b| b.intersection_count = 0,
        ];
        for edit in edits {
            let mut b = q; edit(&mut b);
            eqs!(new(&b).err() => Some(EINVAL));
        }
        /* The envelope holds every enabled layout's Gen1 region and its tail. */
        for layout in [0x0130_0000_6001_0070, (1 << 32) | (1 << 24) | 8, 0x0028_0000_6000_0070,
                       0x0080_0000_2801_00e8, 0x0058_0000_6001_0070] {
            let s = ok!(new(&mesa_ray_query(layout, 0x10_0040_0000)));
            checks!(u64::from(s.pool_pages)
                        >= u64::from(s.scratch.pages()) + rt::GEN2_ENVELOPE_PAGES,
                    rt::GEN2_ENVELOPE_PAGES >= rt::G17P_TAIL);
        }
    }

    /* The A18 Pro's render stages on 27.2 (drm/asahi #6127, `build_ta_registers_len_into`,
     * `build_fragment_registers_into`): Gen1 words in the M5 register arrays, bracketed by
     * 0x17e1 and 0x17d9, and bit 61 of each traced stage's kick. */
    #[test]
    fn test_j700_27_2_render_ray_gen1_registers() {
        use cmd::SksmRenderArgs as RA;
        use template::Path as TP;
        const TA_TBL: [u32; 6] = [0x1a099, 0x1a0a1, 0x1a069, 0x1a071, 0x1a0c9, 0x1a0d1];
        const FS_TBL: [u32; 6] = [0x1a0a9, 0x1a0b1, 0x1a079, 0x1a081, 0x1a0d9, 0x1a0e1];
        let pkt = uapi::drm_aurora_pkt_render {
            vdm_ctrl_stream_base: 0x5a_fd00_0000, isp_scissor_base: 0x5a_fe00_0000,
            width_px: 256, height_px: 256, layers: 1, samples: 1, sample_size_bytes: 4,
            utile_width_px: 32, utile_height_px: 32, ..Default::default()
        };
        let stage = ok!(rt::StageRay::new(
            &mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000), rt::Tier::Gen1Resources));
        let none = rt::StageRay::default();
        let base = RA { j813: true, g17p_regs: true, ..render_args(&pkt) };
        let (mut ta, mut fs) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        let (ta0, fs0) = cmd::encode_sksm_render_m5(&mut ta, &mut fs, &base);
        let (ta_plain, fs_plain) = (desc_regs_at(&ta, 0x60, 0x768), desc_regs_at(&fs, 0xa0, 0x7a8));
        check_rt_tbl(&ta_plain, TA_TBL, [0; 6]);
        check_rt_tbl(&fs_plain, FS_TBL, [0; 6]);
        check_rt_regs(&ta_plain, &[
            (0x101c9, 0), (0x0d471, 0), (0x1a0f1, 8), (0x1a149, 0), (0x10799, 0xff_0000)]);
        check_rt_regs(&fs_plain, &[
            (0x101c1, 0), (0x0d469, 0), (0x1a0f9, 8), (0x1a151, 0), (0x10791, 0xff_0200)]);

        /* Each stage is encoded on its own: the other one's array does not change. */
        for (vertex, fragment) in [(true, true), (true, false), (false, true)] {
            let ray = [if vertex { stage } else { none }, if fragment { stage } else { none }];
            let (ta1, fs1) = cmd::encode_sksm_render_m5(&mut ta, &mut fs, &RA { ray, ..base });
            let ta_rq = desc_regs_at(&ta, 0x60, 0x768);
            let fs_rq = desc_regs_at(&fs, 0xa0, 0x7a8);
            let (v, f) = (usize::from(vertex), usize::from(fragment));
            eqs!((ta_rq.len(), fs_rq.len()) => (ta_plain.len() + 2 * v, fs_plain.len() + 2 * f),
                 [0x38, 0x3a, 0x3c].map(|o| usize::from(rd16(&ta, o)))
                     => [ta_rq.len() - 3, ta_rq.len(), ta_rq.len()],
                 [0x80, 0x82, 0x84, 0x88].map(|o| usize::from(rd16(&fs, o)))
                     => [fs_rq.len() - 4, fs_rq.len() - 2, fs_rq.len() - 2, fs_rq.len()],
                 (ta1[0], fs1[0]) => (
                     ta0[0].map(|(o, n)| (o, n + 2 * v as u8)),
                     fs0[0].map(|(o, n)| (o, n + 2 * f as u8)),
                 ),
                 fs1[1..] => fs0[1..]);
            let at = |regs: &KVec<(u32, u64)>, r: u32| regs.iter().position(|&(x, _)| x == r);
            /* The brackets, and no register but them moves. */
            for (rq, plain, on, open, close) in [
                (&ta_rq, &ta_plain, vertex, 0, 0x1740), (&fs_rq, &fs_plain, fragment, 1, 0x1731),
            ] {
                let (enter, leave) = (at(rq, 0x17e1), at(rq, 0x17d9));
                let edge = ok!(at(rq, close));
                eqs!(enter => on.then_some(open),
                     leave => on.then_some(if close == 0x1740 { edge - 1 } else { edge + 1 }));
                checks!(rq.iter().map(|r| r.0).filter(|r| !matches!(r, 0x17e1 | 0x17d9))
                            .eq(plain.iter().map(|r| r.0)),
                        on || rq.iter().eq(plain.iter()));
            }
            eqs!(at(&ta_rq, 0x1748) => Some(v), at(&fs_rq, 0x1739) => Some(0));
            if vertex {
                check_rt_tbl(&ta_rq, TA_TBL, stage.tables.gen1_words());
                check_rt_regs(&ta_rq, &[
                    (0x1a099, 0x10_0040_0080), (0x1a0a1, 0xc000_3800), (0x1a069, 0x6f_0000_0000),
                    (0x1a071, 0x3feff), (0x1a0c9, 0x100_1002_0000), (0x1a0d1, 0x160_0000_0000),
                    (0x101c9, 0x403dd), (0x0d471, 8), (0x1a0f1, 0x70), (0x1a149, 0),
                    (0x10799, 0x160_0000), (0x17e1, 1), (0x17d9, 1),
                ]);
            }
            if fragment {
                check_rt_tbl(&fs_rq, FS_TBL, stage.tables.gen1_words());
                check_rt_regs(&fs_rq, &[
                    (0x101c1, 0x403dd), (0x0d469, 8), (0x1a0f9, 0x70), (0x1a151, 0),
                    (0x10791, 0x160_0200), (0x17e1, 1), (0x17d9, 1),
                ]);
            }
        }

        /* The mesh rendering buffer keeps its place after the window. */
        let mesh = RA { ray: [stage, none], mesh_storage: 0x10_0250_0001, ..base };
        cmd::encode_sksm_render_m5(&mut ta, &mut fs, &mesh);
        let regs = desc_regs_at(&ta, 0x60, 0x768);
        let window = ok!(regs.iter().position(|&(r, _)| r == 0x10799));
        eqs!(regs.get(window + 1).copied() => Some((0x1ca48, 0x10_0250_0001)));

        /* An M5 board's renders encode no ray state, whatever they carry. */
        let m5 = RA { j813: true, ..render_args(&pkt) };
        let (mut ta2, mut fs2) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        cmd::encode_sksm_render_m5(&mut ta, &mut fs, &m5);
        cmd::encode_sksm_render_m5(&mut ta2, &mut fs2, &RA { ray: [stage, stage], ..m5 });
        checks!(ta.as_slice() == ta2.as_slice(), fs.as_slice() == fs2.as_slice());

        /* Both kicks carry the scratch bit, and name the array ends above. */
        let (ta1, fs1) =
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &RA { ray: [stage, stage], ..base });
        let mut ke = [0u8; 0x200];
        for (is_frag, rce) in [(false, ta1), (true, fs1)] {
            for scs in [false, true] {
                cmd::encode_sksm_render_kick_entry(
                    &mut ke, true, is_frag, 1, 2, 1, 0, &[], fw_va(0x10_0000), 0x70_0404_0000,
                    fw_va(0x20_0000), 32, rce, false, None, scs,
                );
                eqs!(rd64(&ke, 0) >> 61 & 1 => u64::from(scs),
                     rd64(&ke, 0x150) >> 43 => u64::from(ok!(rce[0]).1));
            }
        }

        /* Traced renders take templates of their own, which patch to the full encoding. */
        let mut tpl = ok!(template::TemplateSlot::new_for(true));
        let traced = RA { ray: [stage, stage], ..base };
        let mut enc = |args: &RA<'_>, ta: &mut KVec<u8>, fs: &mut KVec<u8>| {
            Some(template::encode(
                ta.as_mut_slice().try_into().ok()?, fs.as_mut_slice().try_into().ok()?, 0, args,
                &mut tpl,
            ))
        };
        for (n, args, want) in [
            (0u64, &base, TP::Full), (1, &traced, TP::Full), (2, &traced, TP::Verified),
            (3, &traced, TP::Patched), (4, &base, TP::Verified), (5, &traced, TP::Patched),
        ] {
            let args = RA {
                ordinal: n, stamp_val: 0x100 * (n as u32 + 1), pass_seq: n as u8,
                ta_kick_ts: 0x100 + n, fs_kick_ts: 0x100 + n,
                tilemap_va: 0x10_0210_0000 + 0x4000 * n, ..*args
            };
            let (rce, path) = ok!(enc(&args, &mut ta, &mut fs));
            let full = cmd::encode_sksm_render_m5(&mut ta2, &mut fs2, &args);
            eqs!(path => want, rce => full);
            checks!(ta.as_slice() == ta2.as_slice(), fs.as_slice() == fs2.as_slice());
        }
    }

    /* A packet of `body` and `subs`, each sub-block a type, a count and its payload. */
    fn packet_of(buf: &mut [u8], type_: u32, body: &[u8], subs: &[(u32, u16, &[u8])]) -> usize {
        let mut off = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        ok!(buf.get_mut(off..off + body.len())).copy_from_slice(body);
        off += body.len();
        for &(ty, count, payload) in subs {
            let size_bytes = core::mem::size_of::<uapi::drm_aurora_sub_hdr>() + payload.len();
            off = put_pod(buf, off, &uapi::drm_aurora_sub_hdr {
                type_: ty as u16, count, size_bytes: size_bytes as u32,
            });
            ok!(buf.get_mut(off..off + payload.len())).copy_from_slice(payload);
            off += payload.len();
        }
        put_pod(buf, 0, &pkt_hdr(type_ as u16, off));
        off
    }

    #[test]
    fn test_j700_27_2_ray_resources_decode() {
        use core::mem::size_of;
        use uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RAY_QUERY as RAY;
        use uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RENDER_PROGRAMS_V2 as V2;
        use uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RESOURCES as V1;
        const RENDER: u32 = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER;
        const COMPUTE: u32 = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE;
        const RQ: usize = rt::RAY_QUERY_SIZE;
        let board = &chip::M5_J700_26B123;
        let policy = ok!(resources::M5Policy::new(board, &[0x1f], 6));
        let res = ring::PlanResources {
            policy: &policy, priority: 2, render: true, render_v2: true,
        };
        let limits = ring::RenderLimits::of(j700_27_2());
        let mut buf = kbuf!(uapi::DRM_AURORA_MAX_PKT_BYTES as usize);
        let layout = 0x0130_0000_6001_0070;
        let (small, zero) = ((1u64 << 32) | (1 << 24) | 8, uapi::drm_aurora_ray_query::default());
        let q = mesa_ray_query(layout, 0x10_0040_0000);
        let stages = |v: &uapi::drm_aurora_ray_query, f: &uapi::drm_aurora_ray_query| {
            let mut b = [0u8; 2 * RQ];
            put_pod(&mut b, 0, v);
            put_pod(&mut b, RQ, f);
            b
        };

        /* Renders: the program list plans the pool with the larger stage's Gen2 envelope,
         * whichever sub-block comes first. */
        let mut render = [0u8; size_of::<uapi::drm_aurora_pkt_render>()];
        put_pod(&mut render, 0, &uapi::drm_aurora_pkt_render {
            width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 8,
            utile_width_px: 32, utile_height_px: 32,
            vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
            ..Default::default()
        });
        let entries = [rprog(0, 512, 0, 0, 0, 0), rprog(1, 256, 2, 0, 128, 0)];
        const V1_SZ: usize = size_of::<uapi::drm_aurora_render_program>();
        const V2_SZ: usize = size_of::<uapi::drm_aurora_render_program_v2>();
        let (mut v1, mut v2) = ([0u8; 2 * V1_SZ], [0u8; 2 * V2_SZ]);
        for (i, legacy) in entries.iter().enumerate() {
            put_pod(&mut v1, i * V1_SZ, legacy);
            put_pod(&mut v2, i * V2_SZ, &uapi::drm_aurora_render_program_v2 {
                legacy: *legacy, threads: 0, usage_flags: 0,
            });
        }
        let plan = |pages| policy.plan_render(
            entries.iter().map(resources::RenderProgram::from_uapi), 2, pages);
        let (plain, traced) = (ok!(plan(0)), ok!(plan(0x3f3)));
        checks!(traced.ideal_bytes > plain.ideal_bytes, traced.stages == plain.stages);
        /* Stock's sizing: (pages + inventory) of scratch and twelve pages of spill state on each
         * of the five cores, then whole blocks. */
        let extra = (0x3f3 + 0x3f3u64.div_ceil(256) + 12) * 5 * 4096;
        let block = board.block_bytes() as u64;
        checks!((traced.ideal_bytes - plain.ideal_bytes).abs_diff(extra) < block);

        let both = stages(&q, &q);
        let mixed = stages(&mesa_ray_query(small, 0x10_0040_0000), &q);
        for (subs, want, fragment_only) in [
            (&[(V2, 2, &v2[..]), (RAY, 2, &both[..])][..], traced, false),
            (&[(RAY, 2, &both[..]), (V2, 2, &v2[..])][..], traced, false),
            (&[(RAY, 2, &both[..]), (V1, 2, &v1[..])][..], traced, false),
            (&[(V2, 2, &v2[..]), (RAY, 2, &mixed[..])][..], traced, false),
            (&[(V2, 2, &v2[..]), (RAY, 2, &stages(&zero, &q)[..])][..], traced, true),
            (&[(V2, 2, &v2[..]), (RAY, 2, &stages(&zero, &zero)[..])][..], plain, true),
            (&[(V2, 2, &v2[..])][..], plain, true),
        ] {
            let n = packet_of(&mut buf, RENDER, &render, subs);
            let cmd = ok!(ring::decode_packet(ok!(buf.get(..n)), &limits, Some(&res)));
            eqs!(cmd.render_plan => want, cmd.render_ray[0].enabled() => !fragment_only,
                 cmd.traces_rays() => cmd.render_ray[1].enabled());
        }
        let n = packet_of(&mut buf, RENDER, &render, &[(V2, 2, &v2), (RAY, 2, &both)]);
        /* Pools only: M5's own registers have no render-stage form, and HAL200 plans no list. */
        for id in [0x6050, 0x8142, 0x8152] {
            let m5 = ring::RenderLimits::of(ok!(chip::lookup_by_id(id)));
            eqs!(ring::decode_packet(ok!(buf.get(..n)), &m5, Some(&res)).err()
                     => Some(EOPNOTSUPP));
        }

        /* Malformed: scratch without a program list, on one stage only, two of the sub-block, a
         * wrong count, an auxiliary allocation, and cliques without a payload. */
        let one = |f: &dyn Fn(&mut uapi::drm_aurora_ray_query)| {
            let mut b = q; f(&mut b); (stages(&b, &zero), stages(&zero, &b))
        };
        let (aux, empty) = (one(&|b| b.auxiliary = 8), one(&|b| b.scs_layout = (1 << 24) | 8));
        for subs in [
            &[(RAY, 2, &both[..])][..],
            &[(V2, 2, &v2[..]), (RAY, 2, &both[..]), (RAY, 2, &both[..])][..],
            &[(V2, 2, &v2[..]), (RAY, 1, &both[..RQ])][..],
            &[(V2, 2, &v2[..]), (RAY, 2, &aux.0[..])][..],
            &[(V2, 2, &v2[..]), (RAY, 2, &aux.1[..])][..],
            &[(V2, 2, &v2[..]), (RAY, 2, &empty.0[..])][..],
            &[(V2, 2, &v2[..]), (RAY, 2, &empty.1[..])][..],
        ] {
            let n = packet_of(&mut buf, RENDER, &render, subs);
            eqs!(ring::decode_packet(ok!(buf.get(..n)), &limits, Some(&res)).err()
                     => Some(EINVAL));
        }

        /* Dispatches: the Gen2 envelope with compute's eight-page tail. */
        let mut compute = [0u8; size_of::<uapi::drm_aurora_pkt_compute>()];
        put_pod(&mut compute, 0, &uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x40_0000_4000, cdm_ctrl_stream_end: 0x40_0000_8000,
            ..Default::default()
        });
        let mut prog = [0u8; size_of::<uapi::drm_aurora_compute_program>()];
        put_pod(&mut prog, 0, &program(512, 0, 0, 0, 0, 64));
        let (mut cq, mut bad) = ([0u8; RQ], [0u8; RQ]);
        put_pod(&mut cq, 0, &q);
        put_pod(&mut bad, 0, &uapi::drm_aurora_ray_query { auxiliary: 8, ..q });
        let mut demand = policy.demand();
        ok!(demand.include_compute(
            ok!(resources::ComputeStorage::from_uapi(&program(512, 0, 0, 0, 0, 64)))));
        let want = ok!(policy.plan(&demand, 2, 0x3f3, 0));
        for subs in [[(V1, 1, &prog[..]), (RAY, 1, &cq[..])],
                     [(RAY, 1, &cq[..]), (V1, 1, &prog[..])]] {
            let n = packet_of(&mut buf, COMPUTE, &compute, &subs);
            let cmd = ok!(ring::decode_packet(ok!(buf.get(..n)), &limits, Some(&res)));
            eqs!(cmd.compute_plan => want, cmd.compute_ray.gen1.pages() => 989);
        }
        checks!(want.ideal_bytes > ok!(policy.plan(&demand, 2, 0, 0)).ideal_bytes);
        for subs in [&[(RAY, 1, &cq[..])][..], &[(V1, 1, &prog[..]), (RAY, 1, &bad[..])][..]] {
            let n = packet_of(&mut buf, COMPUTE, &compute, subs);
            eqs!(ring::decode_packet(ok!(buf.get(..n)), &limits, Some(&res)).err()
                     => Some(EINVAL));
        }
    }

    #[test]
    fn test_feed_detector_sustained_per_context_and_split_linger() {
        const HZ: u64 = 24_000_000;
        const US: u64 = HZ / 1_000_000;

        let zero = fw::FeedDetector::new_gated(0);
        for i in 0..20u64 {
            zero.note(1, 1000 + i * 2000, 1000 + i * 2000 + 1000, 1_000_000 + i * 1_000_000);
        }
        assert!(!zero.wanted(1_000_000));
        assert!(!zero.bound(1_000_000));

        let short = fw::FeedDetector::new_gated(HZ);
        let mut t = 100_000u64;
        let mut now = 1_000_000_000u64;
        for _ in 0..12 {
            short.note(1, t, t + 200 * US, now);
            t += 400 * US;
            now += 400_000;
        }
        assert!(!short.wanted(now));

        let staggered = fw::FeedDetector::new_gated(HZ);
        let mut t = 100_000u64;
        let mut now = 1_000_000_000u64;
        for i in 0..24u32 {
            staggered.note(i % 4, t, t + 400 * US, now);
            t += 1000 * US;
            now += 1_000_000;
        }
        assert!(!staggered.wanted(now));

        let sustained = fw::FeedDetector::new_gated(HZ);
        let mut t = 100_000u64;
        let mut now = 1_000_000_000u64;
        for _ in 0..16 {
            sustained.note(3, t, t + 400 * US, now);
            t += 1000 * US;
            now += 1_000_000;
        }
        let last_now = now - 1_000_000;
        assert!(sustained.wanted(last_now));
        assert!(sustained.wanted(last_now + fw::FeedDetector::FEED_LINGER_NS - 1));
        assert!(!sustained.wanted(last_now + fw::FeedDetector::FEED_LINGER_NS));

        let bound = fw::FeedDetector::new_gated(HZ);
        let mut t = 100_000u64;
        let mut now = 1_000_000_000u64;
        for _ in 0..16 {
            bound.note(5, t, t + 950 * US, now);
            t += 1000 * US;
            now += 1_000_000;
        }
        let last_now = now - 1_000_000;
        assert!(!bound.wanted(last_now));
        assert!(bound.bound(last_now + fw::FeedDetector::BOUND_LINGER_NS - 1));
        assert!(!bound.bound(last_now + fw::FeedDetector::BOUND_LINGER_NS));
    }

    #[test]
    fn test_feed_detector_no_mod16_eviction() {
        let hz = 24_000_000u64;
        let det = fw::FeedDetector::new_gated(hz);
        let pass_ticks = 4_800u64;
        let gap_ticks = 2_400u64;
        let mut t = 1_000_000u64;
        let mut now_ns = 1_000_000_000u64;
        for i in 0..48u32 {
            let asid = if i % 2 == 0 { 5 } else { 21 };
            det.note(asid, t, t + pass_ticks, now_ns);
            t += pass_ticks + gap_ticks;
            now_ns += 300_000;
        }
        let last_now = now_ns - 300_000;
        assert!(det.wanted(last_now));
        assert!(det.wanted(last_now + fw::FeedDetector::FEED_LINGER_NS - 1));
        assert!(!det.wanted(last_now + fw::FeedDetector::FEED_LINGER_NS));
    }

    #[test]
    fn test_footprint_same_vm_aliases_and_overflow() {
        let att = |start: u64, end: u64| {
            let mut a = ring::Attachments { ranges: [(0, 0); ring::MAX_ATTACHMENTS], count: 1 };
            a.ranges[0] = (start, end);
            a
        };

        let mut obj_a = vm::ObjectSpans::empty();
        obj_a.push(0x100, 0, 0x1000);
        let fa = queue::Footprint::with_objects(att(0x1_0000, 0x1_1000), obj_a);

        let mut obj_disjoint_off = vm::ObjectSpans::empty();
        obj_disjoint_off.push(0x100, 0x1000, 0x2000);
        let fb = queue::Footprint::with_objects(att(0x8_0000, 0x8_1000), obj_disjoint_off);
        assert!(!fa.overlaps(&fb) && !fb.overlaps(&fa));

        let mut obj_alias = vm::ObjectSpans::empty();
        obj_alias.push(0x100, 0x0fff, 0x1fff);
        let fc = queue::Footprint::with_objects(att(0x9_0000, 0x9_1000), obj_alias);
        assert!(fa.overlaps(&fc) && fc.overlaps(&fa));

        let mut full = vm::ObjectSpans::empty();
        for i in 1..=(vm::MAX_FOOTPRINT_OBJECTS + 1) {
            full.push(i * 0x100, 0, 0x1000);
        }
        assert!(full.overflow);
        let f_full = queue::Footprint::with_objects(att(0x10_0000, 0x10_1000), full);
        let mut omitted = vm::ObjectSpans::empty();
        omitted.push((vm::MAX_FOOTPRINT_OBJECTS + 1) * 0x100, 0, 0x1000);
        let f_omitted = queue::Footprint::with_objects(att(0x20_0000, 0x20_1000), omitted);
        assert!(f_full.overlaps(&f_omitted) && f_omitted.overlaps(&f_full));

        let f_unbacked =
            queue::Footprint::with_objects(att(0x30_0000, 0x30_1000), vm::ObjectSpans::empty());
        assert!(!f_full.overlaps(&f_unbacked) && !f_unbacked.overlaps(&f_full));
    }

    #[test]
    fn test_m5_live_main_before_normalization() {
        let hz = chip::M5_STATE_MHZ.map(|mhz| u64::from(mhz) * 1_000_000);
        let n = chip::M5_STATE_MHZ.len();
        let cells = [2; chip::M5_STATE_MHZ.len()];
        let uv = [[800_000; chip::M5_PERF_TABLES]; chip::M5_STATE_MHZ.len()];
        let main = chip::LoaderOpps {
            hz: &hz,
            core_uv: &uv,
            sram_uv: &uv,
            cells: &cells,
            sram_cells: &cells,
        };
        let mut opp = chip::OppTable::load(core::ptr::null_mut(), false, 720);
        opp.load_main_rows(main, 2, 720);
        assert!(opp.from_live_dt);
        assert_eq!(opp.count, n);
        assert_eq!(&opp.freq_mhz[..n], &chip::M5_STATE_MHZ);
        assert_eq!(opp.volt1_mv[7], 800);
        assert_eq!(opp.sram_mv[7], 800);
        let mut rejects = |rows, lanes| {
            opp.load_main_rows(rows, lanes, 720);
            !opp.from_live_dt && opp.count == 0
        };
        assert!(rejects(main, 0));
        assert!(rejects(main, 1));
        assert!(rejects(main, chip::M5_PERF_TABLES + 1));

        let short = chip::LoaderOpps { hz: &hz[..n - 1], ..main };
        assert!(rejects(short, 2));
        let mut missing = cells;
        missing[7] = 1;
        let bad_core = chip::LoaderOpps { cells: &missing, ..main };
        let bad_sram = chip::LoaderOpps { sram_cells: &missing, ..main };
        assert!(rejects(bad_core, 2));
        assert!(rejects(bad_sram, 2));

        let mut missing_first = uv;
        missing_first[7][0] = 0;
        let first = chip::LoaderOpps { core_uv: &missing_first, ..main };
        assert!(rejects(first, 2));
        let mut missing_second = uv;
        missing_second[7][1] = 0;
        let second = chip::LoaderOpps { core_uv: &missing_second, ..main };
        assert!(rejects(second, 2));
        let mut fractional = uv;
        fractional[7][1] = 800_001;
        let rounded = chip::LoaderOpps { sram_uv: &fractional, ..main };
        assert!(rejects(rounded, 2));
        let mut wrong = hz;
        wrong[7] += 1;
        let shifted = chip::LoaderOpps { hz: &wrong, ..main };
        assert!(rejects(shifted, 2));
    }

    #[test]
    fn test_m5_live_dt_opp_validation_and_fallback_refusal() {
        let zeros = [0u32; 14];
        assert!(!chip::dt_opp_states_populated(&zeros, &zeros, 14));
        assert!(!chip::dt_opp_states_populated(&zeros, &zeros, 1));

        let mut main_f = [0u32; 14];
        let mut main_v = [0u32; 14];
        main_v[0] = 125;
        for i in 1..14 {
            main_f[i] = chip::M5_STATE_MHZ[i];
            main_v[i] = 600 + (i as u32) * 30;
        }
        assert!(chip::dt_opp_states_populated(&main_f, &main_v, 14));

        let mut bad_v = main_v;
        bad_v[7] = 0;
        assert!(!chip::dt_opp_states_populated(&main_f, &bad_v, 14));

        let mut aux_f = main_f;
        aux_f[0] = 24;
        assert!(chip::dt_opp_states_populated(&aux_f, &main_v, 14));

        let mut opp = chip::OppTable::load(core::ptr::null_mut(), false, 720);
        opp.count = 9;
        opp.aux_count = 0;
        opp.from_live_dt = false;
        opp.m5_rows = None;
        assert!(!opp.m5_has_valid_opps());
        opp.from_live_dt = true;
        assert!(!opp.m5_has_valid_opps());
        opp.aux_count = chip::M5_STATE_MHZ.len();
        assert!(!opp.m5_has_valid_opps());
        opp.count = chip::M5_STATE_MHZ.len();
        assert!(opp.m5_has_valid_opps());
        opp.aux_count -= 1;
        assert!(!opp.m5_has_valid_opps());
        opp.count -= 1;
        assert!(!opp.m5_has_valid_opps());
    }

    #[test]
    fn test_g17p_open_compute_pool_vacate_policy() {
        use queue::{
            g17p_open_compute_pool_vacate_due, OpenComputePoolVacateState, OpenPoolVacate,
            COMPUTE_OPEN_IDLE_NS,
        };
        let idle = OpenComputePoolVacateState {
            has_grown_pool: true,
            open: true,
            claimed: false,
            has_backlog: false,
            drained: true,
            pool_settled: true,
            killed: false,
            channel_ack_pending: false,
            traversal_running: false,
            restart_pending: false,
        };
        let t0 = 1_000_000_000u64;
        /* Pressure reclaim vacates immediately regardless of idle elapsed time. */
        eqs!(
            g17p_open_compute_pool_vacate_due(idle, t0 + 1, t0, false) => OpenPoolVacate::VacateNow,
            /* Idle timer waits until COMPUTE_OPEN_IDLE_NS (30 s) has elapsed, then vacates. */
            g17p_open_compute_pool_vacate_due(idle, t0 + 5_000_000_000, t0, true)
                => OpenPoolVacate::Wait(COMPUTE_OPEN_IDLE_NS - 5_000_000_000),
            g17p_open_compute_pool_vacate_due(idle, t0 + COMPUTE_OPEN_IDLE_NS, t0, true)
                => OpenPoolVacate::VacateNow
        );
        /* Every safety guard blocks both pressure reclaim and idle expiry. */
        let guards: [&dyn Fn(&mut OpenComputePoolVacateState); 10] = [
            &|s| s.has_grown_pool = false,
            &|s| s.open = false,
            &|s| s.claimed = true,
            &|s| s.has_backlog = true,
            &|s| s.drained = false,
            &|s| s.pool_settled = false,
            &|s| s.killed = true,
            &|s| s.channel_ack_pending = true,
            &|s| s.traversal_running = true,
            &|s| s.restart_pending = true,
        ];
        for mutate in guards {
            let mut st = idle;
            mutate(&mut st);
            eqs!(
                g17p_open_compute_pool_vacate_due(st, t0 + COMPUTE_OPEN_IDLE_NS * 2, t0, false)
                    => OpenPoolVacate::Skip,
                g17p_open_compute_pool_vacate_due(st, t0 + COMPUTE_OPEN_IDLE_NS * 2, t0, true)
                    => OpenPoolVacate::Skip
            );
        }
    }

    #[test]
    fn test_uat_geometry_39bit_and_42bit() {
        let g16g = ok!(chip::lookup_by_id(0x8132));
        assert_eq!(g16g.uat_ias_bits, 42);
        assert_eq!(g16g.uat_oas_bits, 42);
        assert_eq!(g16g.uat_l1_entries(), 64);
        assert_eq!(g16g.uat_pa_mask(), 0x0000_03ff_ffff_c000);
        assert_eq!(g16g.fw_mmio_aperture_va(), initdata::FW_MMIO_APERTURE_42BIT);
        assert_eq!(g16g.fw_scratch_va(), initdata::FW_SCRATCH_VA_42BIT);

        /* Invalid L1 counts (non-power-of-two, < 4, or > 64) are rejected. */
        for bad in [0usize, 2, 3, 7, 12, 128] {
            assert!(uat::PgTable::new_with_l1(core::ptr::null_mut(), bad).is_err());
        }

        /* 39-bit IAS / 40-bit OAS geometry: 8 L1 entries, 40-bit PA mask, 39-bit TTB1 base. */
        let mut pt39 = ok!(uat::PgTable::new_with_l1(core::ptr::null_mut(), 8));
        assert_eq!(pt39.l1_count, 8);
        assert!(pt39.prealloc_l2(7).is_ok());
        assert!(pt39.prealloc_l2(8).is_err());

        let va = 7u64 << uat::L1_SHIFT;
        let phys = 0x80_0000_4000u64;
        let pte = uat::encode_fw_pte(phys, uat::PTE_FW_SHARED_RW);
        assert!(pt39
            .map_fw_range(va, phys, chip::PAGE_SIZE as u64, uat::PTE_FW_SHARED_RW)
            .is_ok());
        assert_eq!(pt39.lookup(va), pte);
        pt39.unmap_range(va, chip::PAGE_SIZE as u64);
        assert_eq!(pt39.lookup(va), 0);

        /* FwRoot encodes the chip's actual L1 entry count, VA mask, and OAS PA mask. */
        let spec39 = chip::ChipSpec {
            uat_ias_bits: 39,
            uat_oas_bits: 40,
            ttb1_base: 0xffff_ff80_0000_0000,
            ..*g16g
        };
        assert_eq!(spec39.uat_l1_entries(), 8);
        assert_eq!(spec39.uat_pa_mask(), 0x0000_00ff_ffff_c000);
        let prof = abi::select_profile(&spec39, None);
        let mut root_buf = [0u8; 0x100];
        initdata::fill_fw_root(
            &mut root_buf,
            &spec39,
            prof,
            0x1000,
            0x2000,
            0x3000,
            0x4000,
            0x5000,
            0x6000,
            0x7000,
            0,
        );
        /* FwRoot.levels[0] starts at offset 0x34: config([u8;4]), entries(u16), page_size(u16),
         * unk_08(u64), pa_mask(u64), va_mask(u64). */
        let l1_entries = u16::from_le_bytes([root_buf[0x38], root_buf[0x39]]);
        let pa_mask = u64::from_le_bytes(root_buf[0x44..0x4c].try_into().unwrap());
        let va_mask = u64::from_le_bytes(root_buf[0x4c..0x54].try_into().unwrap());
        assert_eq!(l1_entries, 8);
        assert_eq!(pa_mask, 0x0000_00ff_ffff_c000);
        assert_eq!(va_mask, 7u64 << 36);
    }

    #[test]
    fn test_tier3_compute_partial_wakeup_recheck() {
        let mut g = ok!(v27_2_rt::Tier3CursorGate::new_boxed(1, 0));
        checks!(!g.compute_outstanding());
        // Two commands in one submission: stamps 2 and 3, cursor ordinals 2 and 3.
        g.push_compute(0, 2, 2);
        g.push_compute(0, 3, 3);
        checks!(g.compute_outstanding());
        // The only wakeup sees the first command retired and the second stamp absent.
        // Nothing is pending an epilogue, so only the outstanding flight asks for a recheck.
        eqs!(g.completed_compute_q(0, 2, 2) => (2, false));
        checks!(g.compute_outstanding());
        // The stamp arrives without a notification, then the cursor.
        eqs!(g.completed_compute_q(0, 2, 3) => (2, true));
        checks!(g.compute_outstanding());
        eqs!(g.completed_compute_q(0, 3, 3) => (3, false));
        checks!(!g.compute_outstanding());
        // A later batch that retires in one pass leaves nothing to recheck.
        g.push_compute(0, 4, 4);
        g.push_compute(0, 5, 5);
        eqs!(g.completed_compute_q(0, 5, 5) => (5, false));
        checks!(!g.compute_outstanding());

        // Pipelined render passes share FS_EVENT_SLOT too: a partial wakeup
        // keeps render_outstanding() true until the remaining render retires.
        checks!(!g.render_outstanding());
        g.push_render(1, 2, 2);
        g.push_render(2, 3, 4);
        checks!(g.render_outstanding());
        eqs!(g.completed_render(2, 2, 1) => (1, false));
        checks!(g.render_outstanding());
        eqs!(g.completed_render(3, 4, 2) => (2, false));
        checks!(!g.render_outstanding());

        // The recheck is armed only while healthy, outstanding and inside the
        // hang window of the last progress.
        let ms = 1_000_000u64;
        checks!(
            v27_2_rt::tier3_recheck_due(true, true, Some(100 * ms), 105 * ms, 10_000 * ms),
            !v27_2_rt::tier3_recheck_due(true, false, Some(100 * ms), 105 * ms, 10_000 * ms),
            !v27_2_rt::tier3_recheck_due(false, true, Some(100 * ms), 105 * ms, 10_000 * ms),
            !v27_2_rt::tier3_recheck_due(true, true, None, 105 * ms, 10_000 * ms),
            !v27_2_rt::tier3_recheck_due(true, true, Some(100 * ms), 10_100 * ms, 10_000 * ms),
            v27_2_rt::tier3_recheck_due(true, true, Some(100 * ms), 10_099 * ms, 10_000 * ms),
            v27_2_rt::tier3_recheck_due(true, true, Some(200 * ms), 100 * ms, 10_000 * ms)
        );
        // Adaptive hrtimer backoff resets on progress, doubles on idle ticks, and stops when idle.
        eqs!(
            v27_2_rt::TIER3_EPILOGUE_RECHECK_NS => 10_000,
            v27_2_rt::tier3_recheck_next(false, false, 4) => (None, 0),
            v27_2_rt::tier3_recheck_next(false, true, 4) => (None, 0),
            v27_2_rt::tier3_recheck_next(true, true, 5) => (Some(20_000), 0),
            v27_2_rt::tier3_recheck_next(true, false, 0) => (Some(40_000), 1),
            v27_2_rt::tier3_recheck_next(true, false, 1) => (Some(80_000), 2),
            v27_2_rt::tier3_recheck_next(true, false, 8) => (Some(10_000_000), 9),
            v27_2_rt::tier3_recheck_next(true, false, 9) => (Some(10_000_000), 9)
        );
        // Epilogue fast polls are capped at TIER3_EPILOGUE_MAX_TRIES (~240 us), then transition
        // to exponential backoff even if another engine reports progress.
        let ep_max = v27_2_rt::TIER3_EPILOGUE_MAX_TRIES;
        eqs!(
            ep_max => 24,
            v27_2_rt::tier3_recheck_next_epilogue(false, false, true, 3, 5) => (None, 0, 0),
            v27_2_rt::tier3_recheck_next_epilogue(true, false, false, 0, 5) => (Some(40_000), 1, 0),
            v27_2_rt::tier3_recheck_next_epilogue(true, true, false, 4, 5) => (Some(20_000), 0, 0),
            v27_2_rt::tier3_recheck_next_epilogue(true, false, true, 2, 0) => (Some(10_000), 0, 1),
            v27_2_rt::tier3_recheck_next_epilogue(true, false, true, 0, ep_max - 1) => (Some(10_000), 0, ep_max),
            v27_2_rt::tier3_recheck_next_epilogue(true, false, true, 0, ep_max) => (Some(40_000), 1, ep_max),
            v27_2_rt::tier3_recheck_next_epilogue(true, true, true, 1, ep_max) => (Some(80_000), 2, ep_max),
            v27_2_rt::tier3_recheck_next_epilogue(true, true, true, 9, ep_max) => (Some(10_000_000), 9, ep_max)
        );
        // Verify full sequence from 0 consecutive epilogue polls through backoff.
        let (mut step, mut ep_tries) = (0u8, 0u8);
        for _ in 0..ep_max {
            let (ns, ns_step, next_ep) =
                v27_2_rt::tier3_recheck_next_epilogue(true, false, true, step, ep_tries);
            eqs!(ns => Some(v27_2_rt::TIER3_EPILOGUE_RECHECK_NS), ns_step => 0);
            step = ns_step;
            ep_tries = next_ep;
        }
        let (after_ns, after_step, after_ep) =
            v27_2_rt::tier3_recheck_next_epilogue(true, false, true, step, ep_tries);
        eqs!(after_ns => Some(40_000), after_step => 1, after_ep => ep_max);
        // Telemetry drain watermark triggers at threshold across wrap-around without overflowing.
        let t = v27_2_rt::TIER3_TELEM_DRAIN_THRESHOLD;
        checks!(
            !v27_2_rt::telemetry_ring_needs_drain(0, 0, 256, t),
            !v27_2_rt::telemetry_ring_needs_drain(t - 1, 0, 256, t),
            v27_2_rt::telemetry_ring_needs_drain(t, 0, 256, t),
            !v27_2_rt::telemetry_ring_needs_drain(9, 250, 256, t),
            v27_2_rt::telemetry_ring_needs_drain(10, 250, 256, t),
            v27_2_rt::telemetry_ring_needs_drain(10, 506, 512, t),
            !v27_2_rt::telemetry_ring_needs_drain(256, 0, 256, t),
            !v27_2_rt::telemetry_ring_needs_drain(0, 256, 256, t),
            !v27_2_rt::telemetry_ring_needs_drain(0, 0, 0, t)
        );
    }

    #[test]
    fn test_g13_g14_v27_2_hw_tables_and_regmap() {
        use v27_2_hw::{
            lookup_v27_2_hw, populate_v27_2_regmap, V27_2_HW_CONFIGS, V27_2_MMIO_VA_BASE,
            V27_2_REGMAP_OFFSET, V27_2_REGMAP_SLOTS, V27_2_SGX_SRAM_PTR_OFFSET,
        };

        /* All eight G13/G14 SoCs are present with 39-bit IAS and 40/42-bit OAS geometry. */
        assert_eq!(V27_2_HW_CONFIGS.len(), 8);
        for (id, gen, var, oas) in [
            (0x8103u32, 13u32, b'G' as u32, 40u32),
            (0x6000, 13, b'S' as u32, 42),
            (0x6001, 13, b'C' as u32, 42),
            (0x6002, 13, b'D' as u32, 42),
            (0x8112, 14, b'G' as u32, 40),
            (0x6020, 14, b'S' as u32, 42),
            (0x6021, 14, b'C' as u32, 42),
            (0x6022, 14, b'D' as u32, 42),
        ] {
            let cfg = ok!(lookup_v27_2_hw(id));
            assert_eq!((cfg.gpu_gen, cfg.gpu_variant), (gen, var));
            assert_eq!((cfg.uat_ias_bits, cfg.uat_oas_bits), (39, oas));
            assert!(!cfg.registers.is_empty());
            for r in cfg.registers {
                assert!(r.slot < V27_2_REGMAP_SLOTS);
                assert!(r.size > 0);
            }
        }
        assert!(lookup_v27_2_hw(0x8132).is_none());

        /* Writable bitmasks: slot 1 is RO everywhere; slot 9 is RW on T8112/T600x/T602x
         * and RO on T8103; slots 11 & 18 are RW only on T602x; slot 13 (ANE1) is RW only
         * on dual-die T6002 and T6022. */
        let t8103 = ok!(lookup_v27_2_hw(0x8103));
        let t6002 = ok!(lookup_v27_2_hw(0x6002));
        let t8112 = ok!(lookup_v27_2_hw(0x8112));
        let t6020 = ok!(lookup_v27_2_hw(0x6020));
        let t6022 = ok!(lookup_v27_2_hw(0x6022));
        assert_eq!(t8103.writable & (1u64 << 1), 0);
        assert_eq!(t8103.writable & (1u64 << 9), 0);
        assert_ne!(t8112.writable & (1u64 << 9), 0);
        assert_eq!(t8112.writable & (1u64 << 11), 0);
        assert_eq!(t8112.writable & (1u64 << 13), 0);
        assert_ne!(t6002.writable & (1u64 << 13), 0);
        assert_eq!(t6002.writable & (1u64 << 18), 0);
        assert_ne!(t6020.writable & (1u64 << 11), 0);
        assert_ne!(t6020.writable & (1u64 << 18), 0);
        assert_eq!(t6020.writable & (1u64 << 13), 0);
        assert_ne!(t6022.writable & (1u64 << 13), 0);
        assert_ne!(t6022.writable & (1u64 << 18), 0);

        /* Populate T8112 (M2) 60-slot regmap without live UAT and verify wire encoding. */
        let entry_sz = core::mem::size_of::<abi::FwRegmapEntry>();
        assert_eq!(entry_sz, 0x28);
        let mut hw: KVec<u8> = ok!(KVec::with_capacity(0x1000, GFP_KERNEL));
        ok!(hw.resize(0x1000, 0, GFP_KERNEL));
        let sgx_pa = 0x2_0400_0000u64;
        let next_va = ok!(populate_v27_2_regmap(
            t8112,
            sgx_pa,
            0x0200_0000,
            None,
            &mut hw
        ));
        assert!(next_va > V27_2_MMIO_VA_BASE);

        let read_u64 = |buf: &[u8], off: usize| -> u64 {
            u64::from_le_bytes(buf[off..off + 8].try_into().unwrap())
        };
        let read_u32 = |buf: &[u8], off: usize| -> u32 {
            u32::from_le_bytes(buf[off..off + 4].try_into().unwrap())
        };

        /* Slot 0 has install: None on T8112 -> unmapped (va == 0), mode == 2 (writable). */
        let s0 = V27_2_REGMAP_OFFSET;
        assert_eq!(read_u64(&hw, s0), 0);
        assert_eq!(read_u64(&hw, s0 + 0x08), 0);
        assert_eq!(read_u32(&hw, s0 + 0x20), 2);

        /* Slot 1 (Physical 0x23b2c0000, 0x1000, RO) gets the first sequential MMIO VA. */
        let s1 = V27_2_REGMAP_OFFSET + entry_sz;
        assert_eq!(read_u64(&hw, s1), 0x2_3b2c_0000);
        assert_eq!(read_u64(&hw, s1 + 0x08), V27_2_MMIO_VA_BASE);
        assert_eq!(read_u32(&hw, s1 + 0x10), 0x1000);
        assert_eq!(read_u32(&hw, s1 + 0x20), 0);

        /* Slot 9 (fixed offset 0x10_0000, RW) lands at V27_2_MMIO_VA_BASE + 0x10_0000. */
        let s9 = V27_2_REGMAP_OFFSET + 9 * entry_sz;
        assert_eq!(read_u64(&hw, s9), 0x2_3b3d_0000);
        assert_eq!(read_u64(&hw, s9 + 0x08), V27_2_MMIO_VA_BASE + 0x10_0000);
        assert_eq!(read_u32(&hw, s9 + 0x20), 2);

        /* Slot 31 (Sgx + 0xd04000, relative 0xd04000) resolves against sgx_pa. */
        let s31 = V27_2_REGMAP_OFFSET + 31 * entry_sz;
        assert_eq!(read_u64(&hw, s31), sgx_pa + 0xd0_4000);
        assert_eq!(read_u64(&hw, s31 + 0x18), 0xd0_4000);
        assert_eq!(read_u32(&hw, s31 + 0x20), 2);

        /* T6020 maps Fender SRAM at sgx_sram_ptr (+0xfa0) and rejects too-small sgx_size. */
        assert!(populate_v27_2_regmap(t6020, sgx_pa, 0x00d7_0000, None, &mut hw).is_err());
        let next_t6020 = ok!(populate_v27_2_regmap(
            t6020,
            sgx_pa,
            0x0200_0000,
            None,
            &mut hw
        ));
        let sram_va = read_u64(&hw, V27_2_SGX_SRAM_PTR_OFFSET);
        assert!(sram_va >= V27_2_MMIO_VA_BASE);
        assert_eq!(next_t6020, sram_va + 0x2_0000);

        /* Dual-die T6002 encodes slot 1 (temp sensor) as total=0x8000 / range=0x4000,
         * maps die-1 NIA idle in slot 7, and leaves slot 13 (ANE1) unmapped RW. */
        let next_t6002 = ok!(populate_v27_2_regmap(
            t6002,
            0x4_0400_0000,
            0x0200_0000,
            None,
            &mut hw
        ));
        assert!(next_t6002 > V27_2_MMIO_VA_BASE);
        assert_eq!(read_u64(&hw, s1), 0x2_8e49_4000);
        assert_eq!(read_u32(&hw, s1 + 0x10), 0x8000);
        assert_eq!(read_u32(&hw, s1 + 0x14), 0x4000);
        let s7 = V27_2_REGMAP_OFFSET + 7 * entry_sz;
        assert_eq!(read_u64(&hw, s7), 0x22_643c_4000);
        assert_ne!(read_u64(&hw, s7 + 0x08), 0);
        let s13 = V27_2_REGMAP_OFFSET + 13 * entry_sz;
        assert_eq!(read_u64(&hw, s13 + 0x08), 0);
        assert_eq!(read_u32(&hw, s13 + 0x20), 2);

        /* Dual-die T6022 encodes both slot 1 (temp) and slot 18 (AFR) as dual-die
         * 0x8000 / 0x4000 windows, plus Fender SRAM at +0xfa0. */
        let next_t6022 = ok!(populate_v27_2_regmap(
            t6022,
            0x4_0400_0000,
            0x0200_0000,
            None,
            &mut hw
        ));
        assert_eq!(read_u64(&hw, s1), 0x2_8e47_8000);
        assert_eq!(read_u32(&hw, s1 + 0x10), 0x8000);
        assert_eq!(read_u32(&hw, s1 + 0x14), 0x4000);
        let s18 = V27_2_REGMAP_OFFSET + 18 * entry_sz;
        assert_eq!(read_u64(&hw, s18), 0x4_04ea_c000);
        assert_eq!(read_u32(&hw, s18 + 0x10), 0x8000);
        assert_eq!(read_u32(&hw, s18 + 0x14), 0x4000);
        assert_eq!(read_u32(&hw, s18 + 0x20), 2);
        assert_eq!(read_u64(&hw, s13 + 0x08), 0);
        assert_eq!(read_u32(&hw, s13 + 0x20), 2);
        let sram_va_t6022 = read_u64(&hw, V27_2_SGX_SRAM_PTR_OFFSET);
        assert_eq!(next_t6022, sram_va_t6022 + 0x2_0000);
    }

    #[test]
    fn test_v27_2_soft_f32_and_channels() {
        use v27_2_root::{
            encode_v27_2_submission_entry, init_v27_2_scheduler_context, put_v27_2_queue_header,
            v27_2_channel_alloc_size, write_v27_2_channels, write_v27_2_flush_ring, SoftF32,
            V27_2_CHANNEL_COUNT, V27_2_DIRECTORY_BYTES,
        };

        /* Exact IEEE-754 binary32 results with pure integer arithmetic (zero FPU). */
        assert_eq!(SoftF32::from_u32(0).to_bits(), 0);
        assert_eq!(SoftF32::from_u32(1).to_bits(), 0x3f80_0000);
        assert_eq!(SoftF32::from_u32(100).to_bits(), 0x42c8_0000);
        assert_eq!(SoftF32::from_u32(1000).to_bits(), 0x447a_0000);
        assert_eq!(SoftF32::from_u32(65536).to_bits(), 0x4780_0000);
        assert_eq!(SoftF32::from_i32(-220).to_bits(), 0xc35c_0000);
        assert_eq!(
            SoftF32::ONE
                .sub(SoftF32::ONE.div(SoftF32::from_u32(4)))
                .to_bits(),
            0x3f40_0000 /* 0.75 */
        );
        assert_eq!(
            SoftF32::from_u32(50)
                .mul(SoftF32::HUNDRED)
                .div(SoftF32::from_u32(200))
                .to_bits(),
            0x41c8_0000 /* 25.0 */
        );
        assert_eq!(
            SoftF32::from_u32(10)
                .div(SoftF32::THOUSAND)
                .mul(SoftF32::from_u32(100))
                .to_bits(),
            0x3f80_0000 /* 1.0 */
        );

        /* Channel directory sizing and 13 TX + 4 RX encoding. */
        let mut addrs = [0u64; V27_2_CHANNEL_COUNT];
        for (i, slot) in addrs.iter_mut().enumerate() {
            assert!(v27_2_channel_alloc_size(i).is_some());
            *slot = 0xffff_ff80_1000_0000 + (i as u64) * 0x1_0000;
        }
        assert!(v27_2_channel_alloc_size(V27_2_CHANNEL_COUNT).is_none());

        let mut dir = [0u8; V27_2_DIRECTORY_BYTES];
        assert!(write_v27_2_channels(&mut dir, &addrs).is_ok());
        let rd64 = |b: &[u8], o: usize| u64::from_le_bytes(b[o..o + 8].try_into().unwrap());
        let rd32 = |b: &[u8], o: usize| u32::from_le_bytes(b[o..o + 4].try_into().unwrap());
        assert_eq!(rd64(&dir, 0x20), addrs[0]);
        assert_eq!(rd64(&dir, 0x28), addrs[0] + 0x10);
        assert_eq!(rd64(&dir, 0x30), addrs[0] + 0x20);
        assert_eq!(rd64(&dir, 0x38), addrs[1]);
        assert_eq!(rd64(&dir, 0x1c0), addrs[26]);
        assert_eq!(rd64(&dir, 0x1f8), addrs[33]);

        /* Submission entry, flush ring, scheduler context, and queue header. */
        let sub = ok!(encode_v27_2_submission_entry(2, 0xffff_ff80_2000_0000, 1, 7, true));
        assert_eq!(rd64(&sub, 8), 0xffff_ff80_2000_0000);
        assert_eq!(rd32(&sub, 16), 2);
        assert_eq!(sub[20], 1);
        assert_eq!(sub[22], 7);
        assert_eq!(sub[23], 1);
        assert!(encode_v27_2_submission_entry(3, 0x1000, 1, 0, true).is_err());

        let mut ctrl = [0u8; 0x100];
        assert!(write_v27_2_flush_ring(&mut ctrl, 0x40, 0x4000, 0x4040).is_ok());
        assert!(write_v27_2_flush_ring(&mut ctrl, 0x40, 0x4010, 0x4040).is_err());

        let mut sctx = [0u8; 0x40];
        assert!(init_v27_2_scheduler_context(&mut sctx, &v27_2_abi::LAYOUT_G14G).is_ok());
        assert_eq!(sctx[v27_2_abi::LAYOUT_G14G.scheduler_marker], 0xff);
        let mut qhdr = [0u8; 0x90];
        assert!(put_v27_2_queue_header(
            &mut qhdr,
            &v27_2_abi::LAYOUT_G14X,
            [0x1000, 0x2000, 0x3000, 0x4000, 0x5000],
            2
        )
        .is_ok());
        assert_eq!(rd64(&qhdr, v27_2_abi::LAYOUT_G14X.queue_scheduler), 0x5000);
        assert_eq!(rd32(&qhdr, 0x30), 2);
    }

    #[test]
    fn test_v27_2_root_builders_g13_g14g_g14x() {
        use v27_2_root::{
            lookup_v27_2_soc, populate_v27_2_control, populate_v27_2_controller,
            populate_v27_2_directory, populate_v27_2_globals, populate_v27_2_hwdata,
            populate_v27_2_power, populate_v27_2_root, SoftF32, V27_2BoardInput,
            V27_2DirectoryAddrs, V27_2PState, V27_2PowerParams, V27_2RootAddrs,
            V27_2_CHANNEL_COUNT, V27_2_DIRECTORY_BYTES, V27_2_POWER_BYTES,
        };

        let states = [
            V27_2PState {
                freq_hz: 396_000_000,
                pwr_mw: 1000,
                volt_mv: [600, 600, 0, 0],
                volt_count: 2,
                sram_mv: [750, 750, 0, 0],
            },
            V27_2PState {
                freq_hz: 660_000_000,
                pwr_mw: 3000,
                volt_mv: [680, 680, 0, 0],
                volt_count: 2,
                sram_mv: [750, 750, 0, 0],
            },
            V27_2PState {
                freq_hz: 1_398_000_000,
                pwr_mw: 11000,
                volt_mv: [980, 980, 0, 0],
                volt_count: 2,
                sram_mv: [980, 980, 0, 0],
            },
        ];
        let pwr = V27_2PowerParams {
            perf_states: &states,
            perf_base_pstate: 1,
            perf_max_pstate: 2,
            min_sram_microvolt: 750_000,
            max_power_mw: 11000,
            max_freq_mhz: 1398,
            power_sample_period: 1,
            pwr_sample_period_aic_clks: 24_000,
            pwr_controller_from_dt: true,
            pwr_filter_time_constant: 20,
            pwr_integral_gain: SoftF32::from_bits(0x3ca5_9586),
            pwr_integral_min_clamp: -100,
            pwr_proportional_gain: SoftF32::from_bits(0x40a9_0fdb),
            pwr_min_duty_cycle: 40,
            ppm_filter_time_constant_ms: 10,
            ppm_ki: SoftF32::from_bits(0x3f00_0000),
            ppm_kp: SoftF32::from_bits(0x3f80_0000),
            perf_tgt_utilization: 80,
            perf_boost_min_util: 90,
            perf_boost_ce_step: 10,
            perf_reset_iters: 4,
            perf_filter_drop_threshold: 50,
            perf_filter_time_constant: 8,
            perf_filter_time_constant2: 16,
            perf_integral_gain: SoftF32::from_bits(0x3f00_0000),
            perf_integral_gain2: SoftF32::from_bits(0x3e80_0000),
            perf_integral_min_clamp: -50,
            perf_proportional_gain: SoftF32::from_bits(0x3f80_0000),
            perf_proportional_gain2: SoftF32::from_bits(0x3f40_0000),
            fast_die0_release_temp_cc: 8000,
            fast_die0_integral_gain: SoftF32::from_bits(0x3f00_0000),
            fast_die0_proportional_gain: SoftF32::from_bits(0x4000_0000),
            avg_power_target_filter_tc: 4,
            avg_power_filter_tc_ms: 10,
            avg_power_ki_only: SoftF32::from_bits(0x3f00_0000),
            avg_power_kp: SoftF32::from_bits(0x3f80_0000),
            avg_power_min_duty_cycle: 40,
            se_filter_time_constant: 4,
            se_filter_time_constant_1: 8,
            se_ki: SoftF32::from_bits(0x3f00_0000),
            se_ki_1: SoftF32::from_bits(0x3e80_0000),
            se_kp: SoftF32::from_bits(0x3f80_0000),
            se_kp_1: SoftF32::from_bits(0x3f40_0000),
            se_reset_criteria: 2,
            power_zones: &[],
            aux_cs: Some(&states),
            aux_afr: Some(&states),
        };

        let rd32 = |b: &[u8], o: usize| u32::from_le_bytes(b[o..o + 4].try_into().unwrap());
        let rd64 = |b: &[u8], o: usize| u64::from_le_bytes(b[o..o + 8].try_into().unwrap());

        /* Verify full 27.2 wire layout builders across ALL eight M1/M2 SoCs. */
        assert_eq!(v27_2_root::V27_2_SOC_PARAMS.len(), 8);
        for (chip_id, dies, clusters, cores, wide, id18, id_cl, expected_oas_mask) in [
            (0x8103u32, 1u32, 1u32, 8u32, 0xffu128, 0u32, 0u32, 0x0000_00ff_ffff_c000u64),
            (0x6000, 1, 2, 16, 0xffffu128, 0x0132_0200, 0x0020_2311, 0x0000_03ff_ffff_c000),
            (0x6001, 1, 4, 32, 0xffff_ffffu128, 0x0132_0200, 0x0040_2311, 0x0000_03ff_ffff_c000),
            (
                0x6002,
                2,
                8,
                64,
                0xffff_ffff_ffff_ffffu128,
                0x0264_0200,
                0x0080_2311,
                0x0000_03ff_ffff_c000,
            ),
            (0x8112, 1, 1, 10, 0x3ffu128, 0, 0, 0x0000_00ff_ffff_c000),
            (0x6020, 1, 2, 19, 0x7_ffffu128, 0x0112_2412, 0, 0x0000_03ff_ffff_c000),
            (0x6021, 1, 4, 38, 0x3f_ffff_ffffu128, 0x0112_2412, 0, 0x0000_03ff_ffff_c000),
            (
                0x6022,
                2,
                8,
                76,
                0x0fff_ffff_ffff_ffff_ffffu128,
                0x0224_2412,
                0,
                0x0000_03ff_ffff_c000,
            ),
        ] {
            let soc = ok!(lookup_v27_2_soc(chip_id));
            let hw_cfg = ok!(v27_2_hw::lookup_v27_2_hw(chip_id));
            assert_eq!(soc.num_dies, dies);
            assert_eq!(soc.max_num_clusters, clusters);
            assert_eq!(soc.clustering.is_some(), clusters > 1);
            assert!(soc.compute_preempt1 >= 0x7f80);
            assert_ne!(soc.tiling_control, 0);
            let layout = soc.layout;
            let board = V27_2BoardInput {
                soc,
                hw_cfg,
                sgx_base_pa: if expected_oas_mask > 0xff_ffff_c000 {
                    0x4_0400_0000
                } else {
                    0x2_0400_0000
                },
                sgx_size: 0x0200_0000,
                uat_ttb_base: 0x8_0000_0000,
                gpu_rev_id: v27_2_root::GPU_REV_B1,
                num_clusters: clusters,
                num_frags: soc.max_num_cores,
                total_active_cores: cores,
                core_mask_wide: wide,
                id_unk18: id18,
                id_clusters: id_cl,
                copy_bytes: 0x10000,
                has_sram_table: !soc.is_g13,
                pwr: &pwr,
            };

            let mut hw: KVec<u8> = ok!(KVec::with_capacity(layout.hardware_bytes, GFP_KERNEL));
            ok!(hw.resize(layout.hardware_bytes, 0, GFP_KERNEL));
            assert!(populate_v27_2_hwdata(&board, None, &mut hw).is_ok());
            assert_eq!(rd32(&hw, v27_2_root::HW_CHIP_ID_OFF), chip_id);
            assert_eq!(rd32(&hw, 0x10d4), soc.gpu_core_id);
            assert_eq!(rd32(&hw, 0x10dc), cores);
            assert_eq!(rd32(&hw, 0x10e0), 2);
            if chip_id == 0x6002 {
                /* Dual-die G13D kick masks (4 TA, 6 3D, 6 CL) and 16-MCC mask. */
                assert_eq!(
                    (rd32(&hw, 0x2668), rd32(&hw, 0x266c), rd32(&hw, 0x2670)),
                    (0xf, 0x3f, 0x3f)
                );
                assert_eq!(rd64(&hw, 0x10a8), 0xffff);
                assert_eq!(rd64(&hw, 0x267c), wide as u64);
            }
            if chip_id == 0x6022 {
                /* Dual-die G14D wide 128-bit core mask, 16-MCC mask, and core ID 18. */
                assert_eq!(rd64(&hw, 0x267c), wide as u64);
                assert_eq!(rd64(&hw, 0x2684), (wide >> 64) as u64);
                assert_eq!(rd64(&hw, ok!(layout.hardware_at(0x10a8))), 0xffff);
            }
            /* T602x B1 normalizes to B0; G13/G14G keep B1. */
            if layout.wide_core_mask {
                assert_eq!(rd32(&hw, 0x10d8), v27_2_root::GPU_REV_B0);
            } else {
                assert_eq!(rd32(&hw, 0x10d8), v27_2_root::GPU_REV_B1);
            }
            /* #6047 progress monitor word enabled on G14G/G14X. */
            if !soc.is_g13 {
                assert_eq!(rd32(&hw, ok!(layout.hardware_at(0x277e))), 1);
            }

            let mut ctrl_buf: KVec<u8> =
                ok!(KVec::with_capacity(layout.controller_bytes, GFP_KERNEL));
            ok!(ctrl_buf.resize(layout.controller_bytes, 0, GFP_KERNEL));
            assert!(populate_v27_2_controller(&board, 0xffff_ff80_0100_0080, &mut ctrl_buf).is_ok());
            if let Some([fast1, alarm1, inv1]) = layout.die1_words {
                assert_eq!(rd64(&ctrl_buf, fast1), soc.fast_sensor_mask[1]);
                assert_eq!(rd64(&ctrl_buf, alarm1), soc.fast_sensor_mask[1]);
                assert_eq!(rd64(&ctrl_buf, inv1), soc.fast_sensor_mask_alt[1]);
            }

            let mut glob: KVec<u8> = ok!(KVec::with_capacity(layout.globals_bytes, GFP_KERNEL));
            ok!(glob.resize(layout.globals_bytes, 0, GFP_KERNEL));
            assert!(populate_v27_2_globals(&board, &mut glob).is_ok());
            /* Compute watchdog words: G13 counts 1 ms ticks (2500/3000 ms), G14 uses 750/800. */
            let (exp_soft, exp_kill) = if soc.is_g13 { (2500, 3000) } else { (750, 800) };
            assert_eq!(rd32(&glob, ok!(layout.globals_at(0x9c8))), exp_soft);
            assert_eq!(rd32(&glob, ok!(layout.globals_at(0x9cc))), exp_kill);

            let mut power_buf: KVec<u8> =
                ok!(KVec::with_capacity(V27_2_POWER_BYTES, GFP_KERNEL));
            ok!(power_buf.resize(V27_2_POWER_BYTES, 0, GFP_KERNEL));
            assert!(populate_v27_2_power(&board, &ctrl_buf, &mut power_buf).is_ok());
            assert_eq!(rd32(&power_buf, 0x12c), pwr.max_power_mw);

            let mut fw_ctrl: KVec<u8> = ok!(KVec::with_capacity(layout.control_bytes, GFP_KERNEL));
            ok!(fw_ctrl.resize(layout.control_bytes, 0, GFP_KERNEL));
            assert!(populate_v27_2_control(
                layout,
                0xffff_ff80_0200_0000,
                0xffff_ff80_0200_0040,
                &mut fw_ctrl
            )
            .is_ok());
            assert_eq!(rd32(&fw_ctrl, layout.install_request), 1);

            let mut chans = [0u64; V27_2_CHANNEL_COUNT];
            for (i, c) in chans.iter_mut().enumerate() {
                *c = 0xffff_ff80_0300_0000 + (i as u64) * 0x1_0000;
            }
            let mut dir = [0u8; V27_2_DIRECTORY_BYTES];
            let daddrs = V27_2DirectoryAddrs {
                channels: chans,
                hardware_va: 0xffff_ff80_0400_0000,
                record_vas: [
                    0xffff_ff80_0410_0000,
                    0xffff_ff80_0420_0000,
                    0xffff_ff80_0430_0000,
                    0xffff_ff80_0440_0000,
                    0xffff_ff80_0450_0000,
                ],
                controller_va: 0xffff_ff80_0460_0000,
                ids_va: 0xffff_ff80_0470_0000,
                pb_descriptor_va: 0xffff_ff80_0480_0000,
                buffer_mgr_ctl_low_va: 0x70_0000_0000,
                buffer_mgr_ctl_high_va: 0xffff_ff80_0490_0000,
                log_payloads_va: 0xffff_ff80_04a0_0000,
            };
            assert!(populate_v27_2_directory(layout, &daddrs, &mut dir).is_ok());
            assert_eq!(dir[layout.directory_marker], 0xff);
            assert_eq!(rd64(&dir, layout.controller_pointer), daddrs.controller_va);

            let mut root = [0u8; 0x100];
            let raddrs = V27_2RootAddrs {
                boot_page_va: 0xffff_ff80_0500_0000,
                directory_va: 0xffff_ff80_0510_0000,
                globals_va: 0xffff_ff80_0520_0000,
                status_va: 0xffff_ff80_0530_0000,
                control_va: 0xffff_ff80_0540_0000,
                power_va: 0xffff_ff80_0550_0000,
                extra_va: 0xffff_ff80_0560_0000,
            };
            assert!(populate_v27_2_root(hw_cfg, layout, &raddrs, &mut root).is_ok());
            assert_eq!(rd64(&root, 0), layout.firmware_word);
            assert_eq!(u16::from_le_bytes([root[0x38], root[0x39]]), 8);
            assert_eq!(rd64(&root, 0x44), expected_oas_mask);
            assert_eq!(rd64(&root, 0xa8), raddrs.status_va);
            assert_eq!(rd64(&root, 0xc0), raddrs.extra_va);
        }
    }

    #[test]
    fn test_tier3_chip_specs_and_dt_sram() {
        for (id, oas) in [
            (0x8103u32, 40u32),
            (0x6000, 42),
            (0x6001, 42),
            (0x6002, 42),
            (0x8112, 40),
            (0x6020, 42),
            (0x6021, 42),
            (0x6022, 42),
        ] {
            let spec = ok!(chip::lookup_by_id(id));
            assert!(spec.is_tier3());
            assert!(!spec.is_classic());
            assert!(spec.is_classic_or_tier3());
            assert_eq!((spec.uat_ias_bits, spec.uat_oas_bits), (39, oas));
            assert_eq!(spec.uat_l1_entries(), 8);
            assert_eq!(spec.hal_gen, 100);
            assert_eq!(spec.max_tile_buffer_bytes, 32768);
            let lim = ring::RenderLimits::of(spec);
            assert!(lim.classic);
            assert!(!lim.samples8);
            assert_eq!(lim.ray, rt::Tier::None);
            assert!(!lim.render_ray);
        }

        /* Verify loader adt-perf-states-sram parsing and validation. */
        let mut states = [
            v27_2_root::V27_2PState {
                freq_hz: 396_000_000,
                pwr_mw: 1000,
                volt_mv: [600, 0, 0, 0],
                volt_count: 1,
                sram_mv: [0; 4],
            },
            v27_2_root::V27_2PState {
                freq_hz: 1_398_000_000,
                pwr_mw: 11000,
                volt_mv: [980, 0, 0, 0],
                volt_count: 1,
                sram_mv: [0; 4],
            },
        ];
        let mut raw = [0u8; 16];
        raw[0..4].copy_from_slice(&396_000_000u32.to_le_bytes());
        raw[4..8].copy_from_slice(&780u32.to_le_bytes());
        raw[8..12].copy_from_slice(&1_398_000_000u32.to_le_bytes());
        raw[12..16].copy_from_slice(&990u32.to_le_bytes());
        assert_eq!(
            ok!(v27_2_dt::apply_adt_sram_table(&raw, &mut states, 750)),
            true
        );
        assert_eq!(states[0].sram_mv[0], 780);
        assert_eq!(states[1].sram_mv[0], 990);
        /* Frequency mismatch rejects table. */
        raw[0..4].copy_from_slice(&400_000_000u32.to_le_bytes());
        assert!(v27_2_dt::apply_adt_sram_table(&raw, &mut states, 750).is_err());
    }

    #[test]
    fn test_tier3_queue_drop_and_shutdown_guards() {
        /* Tier 3 has no deferred backlog; publish_backlog() must observe Next::Idle so
         * Queue::drop terminates. */
        assert!(queue::tier3_empty_backlog_terminates());

        /* Shutdown must never touch G17-only SGX_G17_GATING_CTRL on Tier 3, Classic, or M5. */
        for id in [
            0x8103u32, 0x6000, 0x6001, 0x6002, 0x8112, 0x6020, 0x6021, 0x6022, 0x6030, 0x8132,
            0x6040, 0x6050,
        ] {
            let spec = ok!(chip::lookup_by_id(id));
            assert!(!fw::shutdown_writes_g17_gating(spec));
        }
        let g17p = ok!(chip::lookup_by_id(0x8140));
        assert!(fw::shutdown_writes_g17_gating(g17p));
        assert!(fw::shutdown_writes_g17_gating(chip::select_sksm_for_fw(g17p, [27, 2, 0])));

        /* Atomic 2-command push (barrier+fragment or initbuf+vertex) rejects when only
         * 1 slot is free. */
        assert_eq!(
            v27_2_abi::queue_head(128, 126, 0, 2),
            Err(v27_2_abi::QueueError::Full)
        );
        assert_eq!(v27_2_abi::queue_head(128, 125, 0, 2), Ok(127));
        assert_eq!(v27_2_abi::queue_head(128, 127, 2, 2), Ok(1));
    }

    #[test]
    fn test_tier3_lower_ttb0_and_isolation() {
        /* Compute preempt, pipelined render slot client buffers, and on-demand large render
         * buffers must sit in lower 39-bit TTB0 L1[7] above the full TVB block range
         * (`PB_MAX_BLOCKS * PB_BLOCK_SIZE`), non-overlapping, and with hardware flag bits
         * 50 & 63 clear. */
        let tvb_max_end = v27_2_rt::TIER3_TVB_LOWER_BASE
            + (v27_2_buffer::PB_MAX_BLOCKS as u64) * (v27_2_buffer::PB_BLOCK_SIZE as u64);
        assert!(tvb_max_end <= v27_2_rt::TIER3_COMP_PREEMPT_LOWER_BASE);
        let mut ranges: [(u64, u64); 3 + 6 * v27_2_rt::RENDER_PASS_SLOTS] =
            [(0, 0); 3 + 6 * v27_2_rt::RENDER_PASS_SLOTS];
        ranges[0] = (v27_2_rt::TIER3_COMP_PREEMPT_LOWER_BASE, 0x20_0000);
        for s in 0..v27_2_rt::RENDER_PASS_SLOTS {
            let off = (s as u64) * v27_2_rt::TIER3_RENDER_SLOT_STRIDE;
            ranges[1 + 6 * s] = (v27_2_rt::TIER3_RENDER_SCENE_SCRATCH_VA + off, 0x20_0000);
            ranges[1 + 6 * s + 1] = (v27_2_rt::TIER3_RENDER_TPC_VA + off, 0x10_0000);
            ranges[1 + 6 * s + 2] = (v27_2_rt::TIER3_RENDER_TILEMAP_VA + off, 0x40_0000);
            ranges[1 + 6 * s + 3] = (v27_2_rt::TIER3_RENDER_AUX_FB_VA + off, 0x8000);
            ranges[1 + 6 * s + 4] = (v27_2_rt::TIER3_RENDER_CLUSTER_TILEMAPS_VA + off, 0x40_0000);
            ranges[1 + 6 * s + 5] = (v27_2_rt::TIER3_RENDER_CLUSTER_META_VA + off, 0x4_0000);
        }
        ranges[1 + 6 * v27_2_rt::RENDER_PASS_SLOTS] = (
            v27_2_rt::TIER3_RENDER_LARGE_TPC_VA,
            v27_2_rt::RENDER_LARGE_TPC_MAX_BYTES as u64,
        );
        ranges[2 + 6 * v27_2_rt::RENDER_PASS_SLOTS] = (
            v27_2_rt::TIER3_RENDER_LARGE_TILEMAP_VA,
            v27_2_rt::RENDER_LARGE_TILEMAP_MAX_BYTES as u64,
        );
        for &(base, size) in &ranges {
            assert!(base >= tvb_max_end);
            assert!(base + size < 0x80_0000_0000);
            assert_eq!(base & (1u64 << 63), 0);
            assert_eq!(base & (1u64 << 50), 0);
        }
        for i in 0..ranges.len() {
            for j in (i + 1)..ranges.len() {
                assert!(
                    ranges[i].0 + ranges[i].1 <= ranges[j].0
                        || ranges[j].0 + ranges[j].1 <= ranges[i].0
                );
            }
        }
        /* Maximum-dimension 16384x16384 renders (both 32x32 1x and 16x16 4x MSAA utiles)
         * exceed fixed per-slot TPC (1 MiB) and old 1024-block TVB cap, and must fit inside
         * the on-demand large render scratch and `PB_MAX_BLOCKS` limits. */
        for (uw, uh) in [(32u16, 32u16), (16u16, 16u16)] {
            let tin = v27_2_tiling::TilingInput {
                flags: v27_2_tiling::RENDER_FLAG_PROCESS_EMPTY_TILES,
                width: 16384,
                height: 16384,
                layers: 1,
                utile_width: uw,
                utile_height: uh,
                ppp_ctrl: 0,
                vertex_helper_cfg: 0,
            };
            let tout = ok!(v27_2_tiling::compute_tiling_params(
                &tin,
                1,
                v27_2_render::GpuFamily::G14,
            ));
            let layout = ok!(v27_2_buffer::SceneScratchLayout::compute(
                &tout,
                1,
                [0x540, 0x280, 0x20],
                None,
            ));
            assert!(layout.tpc_bytes > v27_2_rt::RENDER_TPC_BYTES);
            assert!(layout.tpc_bytes <= v27_2_rt::RENDER_LARGE_TPC_MAX_BYTES);
            assert!(layout.tvb_tilemap_bytes <= v27_2_rt::RENDER_LARGE_TILEMAP_MAX_BYTES);
            assert!(tout.min_tvb_blocks > 1024);
            assert!(tout.min_tvb_blocks <= v27_2_buffer::PB_MAX_BLOCKS);
        }

        /* Tier 3 async StampSlot retirement: compute starts at base 1 (after BootJob),
         * retires in order via wire stamp >> 8, and aborts remaining fences on recovery. */
        use kernel::dma_fence::RawDmaFence;
        let comp_slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(v27_2_rt::COMPUTE_EVENT_SLOT, 1, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let mut comp_ts = [0u8; 16];
        comp_ts[0..8].copy_from_slice(&24_000_000u64.to_le_bytes());
        comp_ts[8..16].copy_from_slice(&24_002_400u64.to_le_bytes());
        let mut p1 = ok!(comp_slot.prepare(true));
        let (f1, s1) = ok!(comp_slot.push_full(
            &mut p1,
            None,
            fence::FwTimes::Tier3Compute(comp_ts.as_ptr()),
        ));
        let mut p2 = ok!(comp_slot.prepare(true));
        let (f2, s2) = ok!(comp_slot.push_full(
            &mut p2,
            None,
            fence::FwTimes::Tier3Compute(comp_ts.as_ptr()),
        ));
        eqs!(s1 => 2, s2 => 3, comp_slot.in_flight() => 2);
        assert!(!shim::fence_is_signaled(f1.raw()));
        assert!(!shim::fence_is_signaled(f2.raw()));
        eqs!(comp_slot.retire_hardirq(u64::from(((s1 as u32) << 8) >> 8), 24_005_000) => 1);
        assert!(shim::fence_is_signaled(f1.raw()));
        eqs!(shim::fence_error(f1.raw()) => 0);
        assert!(!shim::fence_is_signaled(f2.raw()));
        comp_slot.abort_all(EIO);
        assert!(shim::fence_is_signaled(f2.raw()));
        eqs!(shim::fence_error(f2.raw()) => EIO.to_errno());
        eqs!(comp_slot.in_flight() => 0);

        // Only Classic G15/G16 leave user TTB1 empty. Check every board variant.
        for spec in &chip::CHIPS {
            assert_eq!(spec.shares_kernel_ttb1(), !spec.is_classic());
        }
    }

    #[test]
    fn test_tier3_tracking_pair_reap_semantics() {
        let mut trk = [0u8; v27_2_abi::TRACKING_STRIDE];
        let mut cur = [0u8; v27_2_abi::CURSOR_STRIDE];
        let cur_va: u64 = 0xffff_ffae_1234_5600;
        trk[..8].copy_from_slice(&cur_va.to_le_bytes());
        /* Fill non-header bytes with noise to verify reset_tier3_tracking clears them. */
        trk[8..].fill(0x5a);
        cur.fill(0xa5);

        v27_2_rt::reset_tier3_tracking(&mut trk, &mut cur);
        eqs!(
            u64::from_le_bytes(trk[..8].try_into().unwrap()) => cur_va,
            u32::from_le_bytes(trk[0x08..0x0c].try_into().unwrap()) => 0,
            u32::from_le_bytes(trk[0x0c..0x10].try_into().unwrap()) => 0,
            u32::from_le_bytes(trk[0x10..0x14].try_into().unwrap()) => 0,
            u32::from_le_bytes(trk[0x24..0x28].try_into().unwrap()) => 0,
            u32::from_le_bytes(trk[0x94..0x98].try_into().unwrap()) => 0,
            u64::from_le_bytes(cur[..8].try_into().unwrap()) => 0
        );
        checks!(
            trk[8..].iter().all(|&b| b == 0),
            cur.iter().all(|&b| b == 0)
        );

        /* seq == 0 must not be treated as acknowledged; cursor remains 0. */
        assert!(!v27_2_rt::Tier3Runtime::try_reap_tracking_pair(
            trk.as_mut_ptr(),
            cur.as_mut_ptr(),
        ));
        eqs!(u32::from_le_bytes([cur[0], cur[1], cur[2], cur[3]]) => 0);

        /* Single-command completion writes +0x0c = 1; cursor advances 0 -> 1. */
        trk[0x0c..0x10].copy_from_slice(&1u32.to_le_bytes());
        assert!(v27_2_rt::Tier3Runtime::try_reap_tracking_pair(
            trk.as_mut_ptr(),
            cur.as_mut_ptr(),
        ));
        eqs!(u32::from_le_bytes([cur[0], cur[1], cur[2], cur[3]]) => 1);

        /* If firmware advances +0x0c past 1 while still linked, cursor catches up. */
        trk[0x0c..0x10].copy_from_slice(&3u32.to_le_bytes());
        trk[0x94..0x98].copy_from_slice(&1u32.to_le_bytes());
        assert!(v27_2_rt::Tier3Runtime::try_reap_tracking_pair(
            trk.as_mut_ptr(),
            cur.as_mut_ptr(),
        ));
        eqs!(u32::from_le_bytes([cur[0], cur[1], cur[2], cur[3]]) => 3);

        /* Render slot reuse requires both published and spare buffers unlinked (+0x94 == 0). */
        checks!(
            v27_2_rt::tier3_render_slot_unlinked(0, 0, 0, 0),
            !v27_2_rt::tier3_render_slot_unlinked(1, 0, 0, 0),
            !v27_2_rt::tier3_render_slot_unlinked(0, 1, 0, 0),
            !v27_2_rt::tier3_render_slot_unlinked(0, 0, 1, 0),
            !v27_2_rt::tier3_render_slot_unlinked(0, 0, 0, 1)
        );
    }

    #[test]
    fn test_tier3_render_needs_fs_barrier() {
        /* Independent renders (frag_prior_render == 0) never emit a prior-FS barrier. */
        checks!(
            !v27_2_rt::tier3_render_needs_fs_barrier(0, 0, None),
            !v27_2_rt::tier3_render_needs_fs_barrier(0, 1, Some(0x100)),
            !v27_2_rt::tier3_render_needs_fs_barrier(0, 2, Some(0x200))
        );
        /* Dependent renders require an in-flight prior render with a recorded stamp (including 0 on wrap). */
        checks!(
            !v27_2_rt::tier3_render_needs_fs_barrier(1, 0, None),
            !v27_2_rt::tier3_render_needs_fs_barrier(1, 0, Some(0x100)),
            !v27_2_rt::tier3_render_needs_fs_barrier(1, 1, None),
            v27_2_rt::tier3_render_needs_fs_barrier(1, 1, Some(0)),
            v27_2_rt::tier3_render_needs_fs_barrier(1, 1, Some(0x100)),
            v27_2_rt::tier3_render_needs_fs_barrier(3, 2, Some(0x200))
        );
        checks!(
            v27_2_render::FS_BARRIER_AT >= v27_2_render::OWN_BARRIER_AT + v27_2_render::OWN_BARRIER_SIZE,
            v27_2_render::FS_BARRIER_AT + v27_2_render::OWN_BARRIER_SIZE
                <= v27_2_abi::COMMAND_STRIDE
        );
    }

    #[test]
    fn test_tier3_render_shares_compute_priority_group() {
        /* Render (TA/FS) and compute must share normal priority group 2 so
         * sustained render queues do not starve concurrent compute queues. */
        eqs!(
            v27_2_rt::RENDER_GROUP => 2,
            v27_2_rt::TA_SUBMISSION_RING => 6,
            v27_2_rt::FS_SUBMISSION_RING => 7,
            v27_2_root::V27_2_CHAN_COMPUTE_PRIO2 => 8,
            v27_2_rt::TA_DOORBELL => v27_2_root::V27_2_MSG_TX_DOORBELL | 8,
            v27_2_rt::FS_DOORBELL => v27_2_root::V27_2_MSG_TX_DOORBELL | 9,
            v27_2_root::V27_2_COMPUTE_KICK_PRIO2 => v27_2_root::V27_2_MSG_TX_DOORBELL | 10
        );
    }

    #[test]
    fn test_tier3_pool_admission_prevents_all_linked_stall() {
        use v27_2_abi::{pool_admission, PoolAdmission, POOL_SLOTS};

        eqs!(
            pool_admission(0, 1, false) => PoolAdmission::Unlink,
            pool_admission(0, 1, true) => PoolAdmission::Unlink,
            pool_admission(1, 2, false) => PoolAdmission::Unlink,
            pool_admission(1, 1, true) => PoolAdmission::Settle,
            pool_admission(2, 2, true) => PoolAdmission::Settle,
            pool_admission(1, 1, false) => PoolAdmission::Take,
            pool_admission(2, 1, true) => PoolAdmission::Take,
            pool_admission(2, 1, false) => PoolAdmission::Take
        );

        let mut pstate = v27_2_pool::PoolState::new();
        eqs!(pstate.next_slot() => 0);
        let s3 = ok!(pstate.allocate_slot(3));
        eqs!(s3.slot => 3, pstate.next_slot() => 4);
        assert!(pstate.allocate_slot(3).is_none());
        pstate.retire(3, true);
        assert!(pstate.allocate_slot(3).is_none());
        pstate.ack(3);
        let s3_again = ok!(pstate.allocate_slot(3));
        eqs!(s3_again.slot => 3, pstate.next_slot() => 4);

        /* Adversarial 48-slot firmware retirement-scan model across 64 interleavings:
         * naive admission (taking the last free slot while others are unsettled) wedges
         * all 64/64 runs; pool_admission wedges 0/64 and continues retiring commands. */
        struct PoolModel {
            linked: u64,
            busy: u64,
            finished: u64,
            recorded: u64,
            unacked: u64,
            order: [usize; 64],
            head: usize,
            tail: usize,
            next_slot: usize,
        }

        impl PoolModel {
            fn new() -> Self {
                Self {
                    linked: 0,
                    busy: 0,
                    finished: 0,
                    recorded: 0,
                    unacked: 0,
                    order: [0; 64],
                    head: 0,
                    tail: 0,
                    next_slot: 0,
                }
            }

            fn inflight(&self) -> usize {
                self.tail - self.head
            }

            fn fw_finish(&mut self) -> bool {
                if self.head == self.tail {
                    return false;
                }
                let slot = self.order[self.head % 64];
                self.head += 1;
                let settled = self.linked & !self.busy & !self.unacked & !self.finished;
                self.linked &= !(settled & !(1u64 << slot));
                self.finished |= 1u64 << slot;
                true
            }

            fn fw_record(&mut self, pick: usize) -> bool {
                let waiting = (self.finished | self.unacked) & !self.recorded & self.linked;
                if waiting == 0 {
                    return false;
                }
                let mut bits = waiting;
                for _ in 0..(pick % waiting.count_ones() as usize) {
                    bits &= bits - 1;
                }
                self.recorded |= 1u64 << bits.trailing_zeros();
                true
            }

            fn host_service(&mut self, fixed: bool) {
                let done = self.busy & self.finished;
                self.busy &= !done;
                self.finished &= !done;
                self.unacked |= done;
                let acked = self.unacked & self.recorded;
                self.unacked &= !acked;

                while self.inflight() < POOL_SLOTS - 1 {
                    let blocked = self.busy | self.unacked;
                    let mut chosen = None;
                    let mut free = 0usize;
                    for k in 0..POOL_SLOTS {
                        let slot = (self.next_slot + k) % POOL_SLOTS;
                        if ((blocked | self.linked) & (1u64 << slot)) != 0 {
                            continue;
                        }
                        if chosen.is_none() {
                            chosen = Some(slot);
                        }
                        free += 1;
                        if free > 1 {
                            break;
                        }
                    }
                    let take = if fixed {
                        pool_admission(free, 1, blocked != 0) == PoolAdmission::Take
                    } else {
                        free >= 1
                    };
                    if !take {
                        break;
                    }
                    let Some(slot) = chosen else { break };
                    self.busy |= 1u64 << slot;
                    self.linked |= 1u64 << slot;
                    self.recorded &= !(1u64 << slot);
                    self.order[self.tail % 64] = slot;
                    self.tail += 1;
                    self.next_slot = (slot + 1) % POOL_SLOTS;
                }
            }

            fn wedged(&self) -> bool {
                let all = (1u64 << POOL_SLOTS) - 1;
                self.linked == all && self.busy == 0 && self.unacked == 0 && self.inflight() == 0
            }
        }

        let mut old_wedges = 0usize;
        let mut new_wedges = 0usize;
        let mut new_completed = 0usize;
        for seed in 0..64u64 {
            for fixed in [false, true] {
                let mut m = PoolModel::new();
                let mut rng = seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) ^ 0xa5a5_5a5a_1234_5678;
                m.host_service(fixed);
                for _ in 0..2000 {
                    rng = rng.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
                    let r = (rng >> 33) as usize;
                    match r % 5 {
                        0 | 1 => {
                            m.fw_finish();
                        }
                        2 => {
                            m.fw_record(r >> 3);
                        }
                        _ => {
                            m.host_service(fixed);
                        }
                    }
                    if m.wedged() {
                        if fixed {
                            new_wedges += 1;
                        } else {
                            old_wedges += 1;
                        }
                        break;
                    }
                }
                if fixed {
                    new_completed += m.head;
                }
            }
        }
        eqs!(old_wedges => 64, new_wedges => 0);
        assert!(new_completed > 10000);
    }

    #[test]
    fn test_tier3_fw_stamp_retires_when_user_stamp_lags() {
        use kernel::dma_fence::RawDmaFence;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(v27_2_rt::FS_EVENT_SLOT, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let mut p1 = ok!(slot.prepare(false));
        let (f1, s1) = ok!(slot.push_full(&mut p1, None, fence::FwTimes::None));
        let mut p2 = ok!(slot.prepare(false));
        let (f2, _s2) = ok!(slot.push_full(&mut p2, None, fence::FwTimes::None));
        let mut p3 = ok!(slot.prepare(false));
        let (f3, s3) = ok!(slot.push_full(&mut p3, None, fence::FwTimes::None));
        /* Simulate user_stamp lagging at s1 while fw_stamp already reached s3. */
        let raw_user = (s1 as u32) << 8;
        let raw_fw = (s3 as u32) << 8;
        eqs!(slot.flight_snapshot() => (3, s3, 0));
        eqs!(slot.retire_hardirq(v27_2_rt::Tier3Runtime::decode_tier3_stamp(raw_user), 100) => 1);
        eqs!(slot.flight_snapshot() => (2, s3, s1));
        checks!(
            shim::fence_is_signaled(f1.raw()),
            !shim::fence_is_signaled(f2.raw()),
            !shim::fence_is_signaled(f3.raw())
        );
        eqs!(slot.retire_hardirq(v27_2_rt::Tier3Runtime::decode_tier3_stamp(raw_fw), 200) => 2);
        checks!(
            shim::fence_is_signaled(f2.raw()),
            shim::fence_is_signaled(f3.raw())
        );
        eqs!(slot.flight_snapshot() => (0, s3, s3));
    }

    #[test]
    fn test_tier3_cursor_gate() {
        let mut g = ok!(v27_2_rt::Tier3CursorGate::new_boxed(1, 0));
        // BootJob retired cursor 1 on queue 0; first user compute is stamp 2, ordinal 2.
        eqs!(g.completed_compute_q(0, 1, 1) => (1, false));
        g.push_compute(0, 2, 2);
        // Independent queue 1 starts at stamp 0 and retires independently of queue 0.
        g.push_compute(1, 1, 1);
        eqs!(g.completed_compute_q(1, 0, 1) => (0, true));
        eqs!(g.completed_compute_q(1, 1, 1) => (1, false));
        // fw_stamp advances BEFORE positions[0x00]: do NOT retire yet, flag epilogue pending.
        eqs!(g.completed_compute_q(0, 1, 2) => (1, true));
        // Once firmware advances positions[0x00] to 2, compute retires cleanly.
        eqs!(g.completed_compute_q(0, 2, 2) => (2, false));

        // Render flight 1: TA pushed 2 (INITBUF + TA), FS pushed 2 (BARRIER + FS).
        g.push_render(1, 2, 2);
        // FS fw_stamp advances before TA/FS retired_cursor: MUST NOT signal dma_fence yet.
        eqs!(g.completed_render(0, 0, 1) => (0, true));
        eqs!(g.completed_render(2, 1, 1) => (0, true));
        // Once BOTH TA and FS retired_cursor catch up, render 1 retires cleanly.
        eqs!(g.completed_render(2, 2, 1) => (1, false));
        // Render flight 2: FS finishes before TA cursor advances: still gated until TA catches up.
        g.push_render(2, 3, 4);
        eqs!(g.completed_render(2, 4, 2) => (1, true));
        eqs!(g.completed_render(3, 4, 2) => (2, false));

        // Wrap-around across QUEUE_CAPACITY (0x500): advance to 0x4ff then wrap to 1.
        let cap = v27_2_rt::QUEUE_CAPACITY;
        eqs!(g.completed_compute_q(0, cap - 1, 2) => (2, false));
        g.push_compute(0, 3, u64::from(cap) + 1);
        eqs!(g.completed_compute_q(0, cap - 1, 3) => (2, true));
        eqs!(g.completed_compute_q(0, 0, 3) => (2, true));
        eqs!(g.completed_compute_q(0, 1, 3) => (3, false));

        // Recovery abort clears in-flight rings and preserves monotonic retired stamps.
        g.push_render(3, 4, 6);
        let mut raw_fs = [0u32; v27_2_rt::FS_QUEUES];
        raw_fs[0] = 6;
        g.reset_after_abort([1, 1, 0, 0], 4, raw_fs, [3, 1, 0, 0], 3);
        eqs!(g.completed_render(4, 6, 3) => (3, false));
        g.push_render(4, 5, 8);
        eqs!(g.completed_render(4, 6, 4) => (3, true));
        eqs!(g.completed_render(5, 8, 4) => (4, false));

        // Multi-queue FS gating: each pass slot uses its own 3D DM queue at depth <= 1 and
        // MUST NOT retire when fw_stamp + positions advance ahead of user_stamp.
        let mut mg = ok!(v27_2_rt::Tier3CursorGate::new_boxed(1, 0));
        mg.push_render_q(1, 1, 0, 1, 1, 2);
        mg.push_render_q(2, 2, 1, 1, 2, 3);
        let mut rfs = [0u32; v27_2_rt::FS_QUEUES];
        let mut ffw = [0u64; v27_2_rt::FS_QUEUES];
        let mut fusr = [0u64; v27_2_rt::FS_QUEUES];
        rfs[0] = 2;
        ffw[0] = 1;
        // fw_stamp + positions ready on queue 0, but user_stamp still 0: wait with epilogue=true.
        let mut retired_q = [(0usize, 0u64); 4];
        let mut nret = 0usize;
        eqs!(
            mg.completed_render_q(
                2,
                |qi| (rfs[qi], ffw[qi], fusr[qi]),
                |qi, qs| {
                    retired_q[nret] = (qi, qs);
                    nret += 1;
                },
            ) => (0, true)
        );
        eqs!(nret => 0);
        // Queue 1 finishes before queue 0's user_stamp: in-order retirement holds flight 2.
        rfs[1] = 3;
        ffw[1] = 1;
        fusr[1] = 1;
        eqs!(
            mg.completed_render_q(
                2,
                |qi| (rfs[qi], ffw[qi], fusr[qi]),
                |qi, qs| {
                    retired_q[nret] = (qi, qs);
                    nret += 1;
                },
            ) => (0, true)
        );
        eqs!(nret => 0);
        // Queue 0's user_stamp arrives: both flights retire in order and report per-queue q_stamps.
        fusr[0] = 1;
        eqs!(
            mg.completed_render_q(
                2,
                |qi| (rfs[qi], ffw[qi], fusr[qi]),
                |qi, qs| {
                    retired_q[nret] = (qi, qs);
                    nret += 1;
                },
            ) => (2, false)
        );
        eqs!(nret => 2, retired_q[0] => (0, 1), retired_q[1] => (1, 1));

        // ChannelError on a 3D queue marks only the matching flight failed and allows retirement
        // on cursor advance even when firmware does not advance user_stamp/fw_stamp.
        mg.push_render_q(3, 3, 2, 1, 3, 2);
        mg.push_render_q(4, 4, 3, 1, 4, 2);
        eqs!(mg.mark_render_flight_failed(2, 99) => None);
        eqs!(mg.mark_render_flight_failed(2, 1) => Some(3));
        rfs[2] = 2;
        rfs[3] = 2;
        ffw[3] = 1;
        fusr[3] = 1;
        nret = 0;
        eqs!(
            mg.completed_render_q(
                4,
                |qi| (rfs[qi], ffw[qi], fusr[qi]),
                |qi, qs| {
                    retired_q[nret] = (qi, qs);
                    nret += 1;
                },
            ) => (4, false)
        );
        eqs!(nret => 2, retired_q[0] => (2, 1), retired_q[1] => (3, 1));

        // Uncovered prior-FS barrier planning: pure dependent chains add 0 extra barriers;
        // mixed independent + dependent streams cover every other active 3D queue.
        let mut ext = [v27_2_rt::Tier3HwWait { event_slot: 0, stamp: 0 }; v27_2_rt::TIER3_MAX_EXT_BARRIERS];
        let mut n_ext = 0usize;
        checks!(
            v27_2_rt::tier3_collect_uncovered_fs_waits(1, true, &[(0, 5), (1, 6)], &mut ext, &mut n_ext).is_ok()
        );
        eqs!(n_ext => 0);
        checks!(
            v27_2_rt::tier3_collect_uncovered_fs_waits(1, false, &[(0, 5), (1, 6), (2, 3)], &mut ext, &mut n_ext).is_ok()
        );
        eqs!(
            n_ext => 2,
            ext[0] => v27_2_rt::Tier3HwWait { event_slot: v27_2_rt::FS_EVENT_SLOTS[0], stamp: 5 },
            ext[1] => v27_2_rt::Tier3HwWait { event_slot: v27_2_rt::FS_EVENT_SLOTS[2], stamp: 3 }
        );
        // Overflow (> TIER3_MAX_EXT_BARRIERS) returns Err so submit_render waits on oldest_pending.
        let mut n_full = v27_2_rt::TIER3_MAX_EXT_BARRIERS;
        checks!(
            v27_2_rt::tier3_collect_uncovered_fs_waits(1, false, &[(4, 9)], &mut ext, &mut n_full).is_err()
        );
        // Per-queue aborted stamp check: retired stamps and post-abort stamps are not aborted.
        checks!(
            !v27_2_rt::tier3_fs_q_stamp_aborted(4, 4, 5),
            v27_2_rt::tier3_fs_q_stamp_aborted(5, 4, 5),
            !v27_2_rt::tier3_fs_q_stamp_aborted(6, 4, 5)
        );
    }

    #[test]
    fn test_tier3_tiling_error_after_failed_submit() {
        let slot = stamp_slot!(v27_2_rt::FS_EVENT_SLOT);
        let mut g = ok!(v27_2_rt::Tier3CursorGate::new_boxed(1, 0));

        // Render 1 is submitted while both counters still agree.
        let (f1, s1) = ok!(slot.push(false));
        g.push_render_q(s1, 1, 0, 1, 1, 1);
        eqs!(s1 => 1, g.render_stamp_of_ta(1) => Some(1));

        // Two submissions fail. The first one fails before it has a flight, the second one after
        // its TA command got into the queue. Each gives back its render stamp but not its TA stamp.
        let (_, s) = ok!(slot.push(false));
        checks!(slot.rollback(s, EINVAL));
        let (_, s) = ok!(slot.push(false));
        g.push_render_q(s, 3, 1, 1, 2, 1);
        g.pop_back_render();
        checks!(slot.rollback(s, EBUSY));

        // The next renders carry TA stamps 4 to 6, with render stamps 2 to 4.
        let (f2, s2) = ok!(slot.push(false));
        g.push_render_q(s2, 4, 1, 2, 3, 2);
        let (f3, s3) = ok!(slot.push(false));
        g.push_render_q(s3, 5, 2, 1, 4, 1);
        let (f4, s4) = ok!(slot.push(false));
        g.push_render_q(s4, 6, 3, 1, 5, 1);
        eqs!((s2, s3, s4) => (2, 3, 4));

        // TA stamp 4 is render 2, and not render 4, which has that number as its render stamp.
        let failed = g.render_stamp_of_ta(4);
        eqs!(failed => Some(s2));
        checks!(slot.mark_entry_failed(ok!(failed), EIO));

        // A TA command of a failed submission belongs to no render.
        eqs!(g.render_stamp_of_ta(2) => None, g.render_stamp_of_ta(3) => None);

        // The flight of the failed render still waits for its 3D stamp.
        let mut fs = [(1u32, 1u64, 1u64); 4];
        fs[1].0 = 2;
        eqs!(g.completed_render_q(5, |qi| fs[qi], |_, _| {}) => (s1, false));
        fs[1] = (2, 2, 2);
        eqs!(g.completed_render_q(5, |qi| fs[qi], |_, _| {}) => (s4, false));
        eqs!(slot.retire_hardirq(s4, 1) => 4);
        eqs!(
            c4_fence_err(&f1) => 0,
            c4_fence_err(&f2) => EIO.to_errno(),
            c4_fence_err(&f3) => 0,
            c4_fence_err(&f4) => 0
        );
        // Retired renders are no longer found.
        eqs!(g.render_stamp_of_ta(6) => None);

        // An event has only the low 24 bits of the TA stamp.
        let wrap = 1u64 << 24;
        g.push_render_q(5, wrap - 1, 0, 2, 6, 2);
        g.push_render_q(6, wrap + 1, 1, 3, 7, 3);
        eqs!(
            g.render_stamp_of_ta(wrap - 1) => Some(5),
            g.render_stamp_of_ta(0) => None,
            g.render_stamp_of_ta(1) => Some(6)
        );
    }

    #[test]
    fn test_tier3_stamp_wrap() {
        let wrap = 1u64 << 24;
        let mut g = ok!(v27_2_rt::Tier3CursorGate::new_boxed(wrap - 2, wrap - 1));

        // A single wrapped firmware update covers both sides of the boundary.
        g.push_compute(0, wrap - 1, 1);
        g.push_compute(0, wrap, 2);
        eqs!(g.completed_compute_q(0, 1, 0) => (wrap - 1, true));
        eqs!(g.completed_compute_q(0, 2, 0) => (wrap, false));

        // A stale pre-wrap stamp cannot release a new flight, even with both
        // cursors ready. A later stamp still has to wait for the 3D cursor.
        g.push_render(wrap, 1, 2);
        g.push_render(wrap + 1, 2, 4);
        eqs!(g.completed_render(1, 2, wrap - 1) => (wrap - 1, false));
        eqs!(g.completed_render(2, 2, 1) => (wrap, true));
        eqs!(g.completed_render(2, 4, 1) => (wrap + 1, false));
    }

    #[test]
    fn test_tier3_comp_queue_selection() {
        // Sticky queue affinity preserves strict per-queue FIFO ordering while in flight.
        eqs!(
            v27_2_rt::tier3_pick_comp_queue(1, Some(2), &[0, 0, 4, 0]) => 2,
            v27_2_rt::tier3_pick_comp_queue(7, Some(99), &[0, 0, 0, 0]) => v27_2_rt::COMP_QUEUES - 1
        );
        // Idle queue 0 is always picked first for single-queue locality.
        eqs!(v27_2_rt::tier3_pick_comp_queue(5, None, &[0, 0, 0, 0]) => 0);
        // When queue 0 is busy, concurrent queues spread to the least-loaded queue in 1..4.
        eqs!(
            v27_2_rt::tier3_pick_comp_queue(0, None, &[1, 0, 0, 0]) => 1,
            v27_2_rt::tier3_pick_comp_queue(1, None, &[1, 0, 0, 0]) => 2,
            v27_2_rt::tier3_pick_comp_queue(2, None, &[1, 0, 0, 0]) => 3,
            v27_2_rt::tier3_pick_comp_queue(0, None, &[2, 3, 1, 2]) => 2
        );
    }

    #[test]
    fn test_tier3_render_double_buffer_spare_side() {
        let mut pub_side = [0usize; v27_2_rt::RENDER_CMD_SLOTS];
        checks!(v27_2_rt::RENDER_CMD_SLOTS > v27_2_rt::RENDER_PASS_SLOTS);
        for s in 0..v27_2_rt::RENDER_CMD_SLOTS {
            let spare0 = v27_2_rt::render_spare_side(pub_side[s]);
            eqs!(spare0 => 1);
            assert_ne!(spare0, pub_side[s]);
            /* Simulated publish flips pub_side; next encode targets side 0. */
            pub_side[s] = spare0;
            let spare1 = v27_2_rt::render_spare_side(pub_side[s]);
            eqs!(spare1 => 0);
            assert_ne!(spare1, pub_side[s]);
        }

        /* Verify packed Tier3RenderCmdPool geometry, alignment, bounds, and TA/FS separation. */
        checks!(
            v27_2_rt::render_cmd_offsets(v27_2_rt::RENDER_CMD_SLOTS, 0).is_none(),
            v27_2_rt::render_cmd_offsets(0, v27_2_rt::RENDER_CMD_BUFFERS).is_none(),
            v27_2_render::INITBUF_AT + 0x40 <= v27_2_abi::COMMAND_STRIDE,
            v27_2_render::OWN_BARRIER_AT + v27_2_render::OWN_BARRIER_SIZE
                <= v27_2_abi::COMMAND_STRIDE,
            v27_2_abi::VERTEX_STREAM_BYTES <= v27_2_abi::STREAM_STRIDE,
            v27_2_abi::FRAGMENT_STREAM_BYTES <= v27_2_abi::STREAM_STRIDE,
            v27_2_abi::LAYOUT_G14G.render.scene_bytes <= v27_2_rt::RENDER_SCENE_STRIDE,
            v27_2_abi::LAYOUT_G14X.render.scene_bytes <= v27_2_rt::RENDER_SCENE_STRIDE
        );
        for s in 0..v27_2_rt::RENDER_CMD_SLOTS {
            for b in 0..v27_2_rt::RENDER_CMD_BUFFERS {
                let off = v27_2_rt::render_cmd_offsets(s, b).unwrap();
                checks!(
                    off.ta_cmd + v27_2_abi::COMMAND_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_COMMANDS_BYTES,
                    off.fs_cmd + v27_2_abi::COMMAND_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_COMMANDS_BYTES,
                    off.ta_stream + v27_2_abi::STREAM_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_STREAMS_BYTES,
                    off.fs_stream + v27_2_abi::STREAM_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_STREAMS_BYTES,
                    off.ta_tracking + v27_2_abi::TRACKING_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_TRACKING_BYTES,
                    off.fs_tracking + v27_2_abi::TRACKING_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_TRACKING_BYTES,
                    off.ta_cursor + v27_2_abi::CURSOR_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_CURSORS_BYTES,
                    off.fs_cursor + v27_2_abi::CURSOR_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_CURSORS_BYTES,
                    off.ta_stamps + v27_2_abi::STAMPS_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_STAMPS_BYTES,
                    off.fs_stamps + v27_2_abi::STAMPS_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_STAMPS_BYTES,
                    off.scene + v27_2_rt::RENDER_SCENE_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_SCENES_BYTES,
                    off.control_word + v27_2_rt::RENDER_CTL_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_CTLS_BYTES,
                    off.ta_cmd + v27_2_abi::COMMAND_STRIDE == off.fs_cmd,
                    off.ta_tracking + v27_2_abi::TRACKING_STRIDE == off.fs_tracking,
                    off.ta_cursor + v27_2_abi::CURSOR_STRIDE == off.fs_cursor,
                    off.scene % 0x80 == 0,
                    off.control_word % 0x80 == 0
                );
            }
        }
    }

    #[test]
    fn test_tier3_fence_wait_uninterruptible() {
        use kernel::dma_fence::RawDmaFence;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(v27_2_rt::COMPUTE_EVENT_SLOT, 1, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let mut p = ok!(slot.prepare(true));
        let (f, s) = ok!(slot.push_full(&mut p, None, fence::FwTimes::None));
        /* Unsignaled fence times out cleanly with EAGAIN (triggering VM quarantine). */
        assert_eq!(shim::fence_wait_uninterruptible(f.raw(), 1), Err(EAGAIN));
        /* Once retired, uninterruptible wait succeeds immediately. */
        eqs!(slot.retire_hardirq(s, 100) => 1);
        assert!(shim::fence_wait_uninterruptible(f.raw(), 50).is_ok());
    }

    #[test]
    fn test_tier3_vm_switch_and_drain_cursor_gate() {
        /* Same VM pipelines freely even with active flights or undrained DM cursor. */
        checks!(
            !v27_2_rt::tier3_vm_switch_blocked(7, 7, 2, false),
            !v27_2_rt::tier3_vm_switch_blocked(7, 7, 0, false)
        );
        /* Cross-VM switch must wait when active == 0 if retired_cursor != head. */
        checks!(
            v27_2_rt::tier3_vm_switch_blocked(7, 8, 1, true),
            v27_2_rt::tier3_vm_switch_blocked(7, 8, 0, false),
            !v27_2_rt::tier3_vm_switch_blocked(7, 8, 0, true)
        );
        /* ASID teardown drain stays busy for the last VM until retired_cursor == head. */
        checks!(
            v27_2_rt::tier3_vm_busy(true, 9, 7, true),
            v27_2_rt::tier3_vm_busy(false, 7, 7, false),
            !v27_2_rt::tier3_vm_busy(false, 7, 7, true),
            !v27_2_rt::tier3_vm_busy(false, 9, 7, false)
        );
        /* Per-VM private Tier 3 render scratch layout is page-aligned and produces
         * exact non-overlapping unmap ranges for single- and multi-cluster SoCs. */
        let pg = chip::PAGE_SIZE;
        eqs!(
            v27_2_rt::RENDER_SCRATCH_TPC_OFF % pg => 0,
            v27_2_rt::RENDER_SCRATCH_TILEMAP_OFF % pg => 0,
            v27_2_rt::RENDER_SCRATCH_AUX_FB_OFF % pg => 0,
            v27_2_rt::RENDER_SCRATCH_SINGLE_SLOT_BYTES % pg => 0,
            v27_2_rt::RENDER_SCRATCH_CL_TILEMAPS_OFF % pg => 0,
            v27_2_rt::RENDER_SCRATCH_CL_META_OFF % pg => 0,
            v27_2_rt::RENDER_SCRATCH_MULTI_SLOT_BYTES % pg => 0
        );
        let mut ranges = [(0u64, 0u64); v27_2_rt::RENDER_PASS_SLOTS * 6];
        let base_slots = v27_2_rt::RENDER_PASS_SLOTS_BASE;
        eqs!(base_slots => 4, v27_2_rt::RENDER_PASS_SLOTS => 8);

        let n_single_base =
            v27_2_rt::tier3_render_scratch_unmap_ranges(false, base_slots, &mut ranges);
        eqs!(n_single_base => base_slots * 4);
        let mut single_base_bytes = 0u64;
        for &(va, sz) in &ranges[..n_single_base] {
            assert!(va >= v27_2_rt::TIER3_RENDER_SCENE_SCRATCH_VA);
            single_base_bytes += sz;
        }
        eqs!(
            single_base_bytes =>
                v27_2_rt::tier3_render_scratch_slots_bytes(false, base_slots) as u64
        );

        let n_single = v27_2_rt::tier3_render_scratch_unmap_ranges(
            false,
            v27_2_rt::RENDER_PASS_SLOTS,
            &mut ranges,
        );
        eqs!(n_single => v27_2_rt::RENDER_PASS_SLOTS * 4);
        let mut single_bytes = 0u64;
        for &(va, sz) in &ranges[..n_single] {
            assert!(va >= v27_2_rt::TIER3_RENDER_SCENE_SCRATCH_VA);
            single_bytes += sz;
        }
        eqs!(single_bytes => v27_2_rt::tier3_render_scratch_total_bytes(false) as u64);

        let n_multi_base =
            v27_2_rt::tier3_render_scratch_unmap_ranges(true, base_slots, &mut ranges);
        eqs!(n_multi_base => base_slots * 6);
        let mut multi_base_bytes = 0u64;
        for &(va, sz) in &ranges[..n_multi_base] {
            assert!(va >= v27_2_rt::TIER3_RENDER_SCENE_SCRATCH_VA);
            multi_base_bytes += sz;
        }
        eqs!(
            multi_base_bytes =>
                v27_2_rt::tier3_render_scratch_slots_bytes(true, base_slots) as u64
        );

        let n_multi = v27_2_rt::tier3_render_scratch_unmap_ranges(
            true,
            v27_2_rt::RENDER_PASS_SLOTS,
            &mut ranges,
        );
        eqs!(n_multi => v27_2_rt::RENDER_PASS_SLOTS * 6);
        let mut multi_bytes = 0u64;
        for &(va, sz) in &ranges[..n_multi] {
            assert!(va >= v27_2_rt::TIER3_RENDER_SCENE_SCRATCH_VA);
            multi_bytes += sz;
        }
        eqs!(multi_bytes => v27_2_rt::tier3_render_scratch_total_bytes(true) as u64);

        // Out-of-bounds mapped_slots clamps safely to RENDER_PASS_SLOTS.
        eqs!(
            v27_2_rt::tier3_render_scratch_unmap_ranges(
                true,
                v27_2_rt::RENDER_PASS_SLOTS + 3,
                &mut ranges,
            ) => v27_2_rt::RENDER_PASS_SLOTS * 6
        );
    }

    #[test]
    fn test_tier3_fw_private_pte_policy() {
        let priv_pte = v27_2_rt::tier3_fw_pte(v27_2_rt::Tier3FwPteKind::Private);
        let shared_pte = v27_2_rt::tier3_fw_pte(v27_2_rt::Tier3FwPteKind::Shared);
        eqs!(
            priv_pte => uat::PTE_FW_CACHED_RW,
            shared_pte => uat::PTE_FW_SHARED_RW
        );
        /* Private firmware structures must be ASC-cached (attr index 0) so ARM64
         * atomics on controller/private state do not fault with DFSC 0x35. */
        assert_ne!(priv_pte, shared_pte);
        eqs!((priv_pte >> 2) & 0x7 => 0);
        eqs!((shared_pte >> 2) & 0x7 => 2);
        /* Tier 3 GPU+FW cached page_list and ASID-scoped tpc_buf PTEs use attr index 0. */
        eqs!((uat::PTE_GPU_FW_CACHED_RW >> 2) & 0x7 => 0);
        eqs!((uat::PTE_GPU_FW_USER_RW >> 2) & 0x7 => 0);
        eqs!(uat::PTE_GPU_FW_USER_RW & uat::PTE_NG => uat::PTE_NG);
        eqs!(uat::PTE_GPU_FW_CACHED_RW & uat::PTE_NG => 0);
    }

    #[test]
    fn test_tier3_hw_barriers_layout_and_waits() {
        let base = v27_2_rt::TIER3_EXT_BARRIER_BASE;
        let max_n = v27_2_rt::TIER3_MAX_EXT_BARRIERS;
        let rec_sz = v27_2_render::OWN_BARRIER_SIZE;
        eqs!(base => 0xd80, max_n => 5, rec_sz => 0x40);
        checks!(
            base >= v27_2_abi::COMPUTE_G14G.command_buffer_bytes(),
            base >= v27_2_abi::COMPUTE_G14X.command_buffer_bytes(),
            base >= v27_2_abi::RENDER_G14G.vertex.bytes,
            base >= v27_2_abi::RENDER_G14G.fragment.bytes,
            base >= v27_2_abi::RENDER_G14X.vertex.bytes,
            base >= v27_2_abi::RENDER_G14X.fragment.bytes,
            base + max_n * rec_sz <= v27_2_render::INITBUF_AT,
            v27_2_render::INITBUF_AT + 0x40 <= v27_2_render::OWN_BARRIER_AT,
            v27_2_render::OWN_BARRIER_AT + rec_sz <= v27_2_render::FS_BARRIER_AT,
            v27_2_render::FS_BARRIER_AT + rec_sz <= v27_2_abi::COMMAND_STRIDE,
            // Max FS queue push count: up to max_n external barriers + optional FS_BARRIER_AT
            // + OWN_BARRIER_AT + fs_cmd_va.
            (max_n + 3) as u32 <= v27_2_rt::QUEUE_CAPACITY
        );

        let mut short = [0u8; v27_2_render::OWN_BARRIER_SIZE - 1];
        checks!(v27_2_render::encode_barrier(&mut short, 0x1000, 0x200, 3, 0x400).is_err());

        let mut rec = [0u8; v27_2_render::OWN_BARRIER_SIZE];
        let stamp_va = 0xffff_fc00_1234_5600u64;
        checks!(v27_2_render::encode_barrier(&mut rec, stamp_va, 0x500, 4, 0x900).is_ok());
        let rd32 = |off: usize| u32::from_le_bytes([rec[off], rec[off + 1], rec[off + 2], rec[off + 3]]);
        let rd64 = |off: usize| {
            u64::from_le_bytes([
                rec[off], rec[off + 1], rec[off + 2], rec[off + 3],
                rec[off + 4], rec[off + 5], rec[off + 6], rec[off + 7],
            ])
        };
        eqs!(
            rd32(0x00) => 4,
            rd64(0x04) => stamp_va,
            rd64(0x0c) => stamp_va,
            rd32(0x14) => 0x500,
            rd32(0x20) => 4,
            rd32(0x24) => 0x900
        );
        checks!(rec[0x18..0x20].iter().all(|&b| b == 0));
        checks!(rec[0x28..0x40].iter().all(|&b| b == 0));

        let gen = v27_2_rt::TIER3_SOURCE_GEN_TAG | 7;
        let mk = |qid: u32, ts: u64, render: bool, vm: u32, g: u64, has_host_ts: bool| {
            fence::FwSource { qid, ts, render, vm, gen: g, has_host_ts }
        };
        let mut waits = v27_2_rt::Tier3HwWaits::new(gen);
        checks!(waits.is_empty());
        // Reject wrong vm, wrong gen, untagged gen, internal TA slot, render mismatch, ts == 0,
        // and FS_EVENT_SLOT when allow_render_wait is false.
        checks!(
            !waits.merge_source(mk(0, 2, false, 99, gen, false), 42, false, true),
            !waits.merge_source(mk(0, 2, false, 42, gen + 1, false), 42, false, true),
            !waits.merge_source(mk(0, 2, false, 42, 7, false), 42, false, true),
            !waits.merge_source(mk(v27_2_rt::TA_EVENT_SLOT, 2, false, 42, gen, false), 42, false, true),
            !waits.merge_source(mk(v27_2_rt::FS_EVENT_SLOT, 2, false, 42, gen, false), 42, false, true),
            !waits.merge_source(mk(v27_2_rt::FS_EVENT_SLOT, 2, true, 42, gen, false), 42, false, false),
            !waits.merge_source(mk(0, 2, true, 42, gen, false), 42, false, true),
            !waits.merge_source(mk(0, 0, false, 42, gen, false), 42, false, true),
            !waits.merge_source(mk(0, 2, false, 42, gen, true), 42, false, true)
        );
        checks!(waits.is_empty());
        // allow_render_wait = false still admits COMP_EVENT_SLOTS while rejecting FS_EVENT_SLOT.
        let mut comp_only = v27_2_rt::Tier3HwWaits::new(gen);
        checks!(
            comp_only.merge_source(mk(v27_2_rt::COMP_EVENT_SLOTS[0], 2, false, 42, gen, false), 42, false, false),
            comp_only.merge_source(mk(v27_2_rt::COMP_EVENT_SLOTS[1], 3, false, 42, gen, false), 42, false, false),
            !comp_only.merge_source(mk(v27_2_rt::FS_EVENT_SLOT, 4, true, 42, gen, false), 42, false, false)
        );
        eqs!(comp_only.len() => 2);
        // Allow host_ts producer when consumer declares no_query_access.
        checks!(waits.merge_source(mk(0, 3, false, 42, gen, true), 42, true, true));
        // Deduplicate same slot keeping max stamp.
        checks!(
            waits.merge_source(mk(0, 2, false, 42, gen, false), 42, false, false),
            waits.merge_source(mk(0, 9, false, 42, gen, false), 42, false, false)
        );
        eqs!(waits.len() => 1, waits.as_slice()[0].stamp => 9);
        // Fill the remaining 4 public Tier 3 slots (comp 1..3 + render FS) with allow_render_wait = true.
        checks!(
            waits.merge_source(mk(v27_2_rt::COMP_EVENT_SLOTS[1], 4, false, 42, gen, false), 42, false, true),
            waits.merge_source(mk(v27_2_rt::COMP_EVENT_SLOTS[2], 5, false, 42, gen, false), 42, false, true),
            waits.merge_source(mk(v27_2_rt::COMP_EVENT_SLOTS[3], 6, false, 42, gen, false), 42, false, true),
            waits.merge_source(mk(v27_2_rt::FS_EVENT_SLOT, 7, true, 42, gen, false), 42, false, true)
        );
        eqs!(waits.len() => 5);
        // Duplicate on full set still merges cleanly.
        checks!(waits.merge_source(mk(v27_2_rt::FS_EVENT_SLOT, 11, true, 42, gen, false), 42, false, true));
        eqs!(waits.as_slice()[4].stamp => 11);

        // filter_tier3_hw_waits skips self slot and already-retired stamps.
        let (kept, n_kept) = v27_2_rt::filter_tier3_hw_waits(
            waits.as_slice(),
            v27_2_rt::COMP_EVENT_SLOTS[0],
            |ev, st| ev == v27_2_rt::COMP_EVENT_SLOTS[1] && st <= 4,
        );
        eqs!(n_kept => 3);
        eqs!(
            kept[0] => v27_2_rt::Tier3HwWait { event_slot: v27_2_rt::COMP_EVENT_SLOTS[2], stamp: 5 },
            kept[1] => v27_2_rt::Tier3HwWait { event_slot: v27_2_rt::COMP_EVENT_SLOTS[3], stamp: 6 },
            kept[2] => v27_2_rt::Tier3HwWait { event_slot: v27_2_rt::FS_EVENT_SLOT, stamp: 11 }
        );

        // push_commands ordinal tracking with multiple prepended barriers and ring wrap-around.
        let cap = v27_2_rt::QUEUE_CAPACITY;
        let (h1, ord1) = ok!(v27_2_rt::tier3_push_advance(cap, 10, 0, 100, 4));
        eqs!(h1 => 14, ord1 => 104);
        let (h2, ord2) = ok!(v27_2_rt::tier3_push_advance(cap, cap - 2, 10, 500, 5));
        eqs!(h2 => 3, ord2 => 505);
        eqs!(v27_2_rt::tier3_push_advance(cap, 5, 6, 505, 1) => Err(EBUSY));
        eqs!(ok!(v27_2_rt::tier3_push_advance(cap, 5, 6, 505, 0)) => (5, 505));

        // Aborted stamp detection (`retired < stamp <= settled_unfinished`) vs normal retirement.
        use kernel::dma_fence::{Fence, RawDmaFence};
        let slot_a = ok!(KBox::pin_init(
            fence::StampSlot::new_with_base(v27_2_rt::COMP_EVENT_SLOTS[0], 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let slot_b = ok!(KBox::pin_init(
            fence::StampSlot::new_with_base(v27_2_rt::COMP_EVENT_SLOTS[1], 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (fa1, st_a1) = ok!(slot_a.push(true));
        let (fa2, st_a2) = ok!(slot_a.push(true));
        checks!(
            !v27_2_rt::tier3_stamp_aborted(&slot_a, st_a1),
            !v27_2_rt::tier3_stamp_aborted(&slot_a, st_a2)
        );
        // Retire st_a1 normally, then abort st_a2: only st_a2 is reported aborted.
        slot_a.retire_hardirq(st_a1, 0);
        slot_a.abort_all(EIO);
        checks!(
            !v27_2_rt::tier3_stamp_aborted(&slot_a, st_a1),
            v27_2_rt::tier3_stamp_aborted(&slot_a, st_a2),
            shim::fence_is_signaled(fa1.raw()),
            shim::fence_is_signaled(fa2.raw()),
            shim::fence_error(fa2.raw()) < 0
        );
        // A fresh post-abort stamp on slot_a is not treated as aborted.
        let (fa3, st_a3) = ok!(slot_a.push(true));
        fence::export_source(
            &fa3,
            fence::FwSource {
                qid: v27_2_rt::COMP_EVENT_SLOTS[0],
                ts: st_a3,
                render: false,
                vm: 42,
                gen: gen + 1,
                has_host_ts: false,
            },
        );
        checks!(!v27_2_rt::tier3_stamp_aborted(&slot_a, st_a3));

        // Cross-queue OutFence composition: consumer fence on slot_b must stay unsignaled
        // until adopted external producer fence on slot_a finishes its cursor-gated retire,
        // while same-slot waits deduplicate to a single fence.
        let (fb1, st_b1) = ok!(slot_b.push(true));
        fence::export_source(
            &fb1,
            fence::FwSource {
                qid: v27_2_rt::COMP_EVENT_SLOTS[1],
                ts: st_b1,
                render: false,
                vm: 42,
                gen: gen + 1,
                has_host_ts: false,
            },
        );
        let mut adopted = v27_2_rt::Tier3HwWaits::new(gen + 1);
        let mut ext_fences: [Option<Fence>; v27_2_rt::TIER3_MAX_EXT_BARRIERS] =
            [const { None }; v27_2_rt::TIER3_MAX_EXT_BARRIERS];
        checks!(adopted.adopt_fence_with_fences(&fa3, 42, false, true, Some(&mut ext_fences)));
        eqs!(adopted.len() => 1);
        checks!(ext_fences[0].is_some());

        let (merged, n_merged) =
            queue::Queue::tier3_merge_out_fences(&[&Some(fb1.clone())], &ext_fences, None);
        eqs!(n_merged => 2);
        checks!(merged[0].is_some(), merged[1].is_some());
        if let (Some(m0), Some(m1)) = (&merged[0], &merged[1]) {
            let out_b = ok!(shim::OutFence::new()).arm(&[m0.raw(), m1.raw()], None);
            // Consumer finishes before producer: transitive OutFence must remain unsignaled.
            slot_b.retire_hardirq(st_b1, 0);
            checks!(
                shim::fence_is_signaled(fb1.raw()),
                !shim::fence_is_signaled(out_b.raw())
            );
            // Same-slot later stamp deduplicates away the earlier stamp even when
            // dma_fence seqnos are inverted relative to stamp order (prepare before lock).
            let mut prep_lo = ok!(slot_a.prepare_with_flags(true, GFP_KERNEL));
            let mut prep_hi = ok!(slot_a.prepare_with_flags(true, GFP_KERNEL));
            let (fa_early, st_early) =
                ok!(slot_a.push_full(&mut prep_hi, None, fence::FwTimes::None));
            fence::export_source(
                &fa_early,
                fence::FwSource {
                    qid: v27_2_rt::COMP_EVENT_SLOTS[0],
                    ts: st_early,
                    render: false,
                    vm: 42,
                    gen: gen + 1,
                    has_host_ts: false,
                },
            );
            let (fa_late, st_late) =
                ok!(slot_a.push_full(&mut prep_lo, None, fence::FwTimes::None));
            fence::export_source(
                &fa_late,
                fence::FwSource {
                    qid: v27_2_rt::COMP_EVENT_SLOTS[0],
                    ts: st_late,
                    render: false,
                    vm: 42,
                    gen: gen + 1,
                    has_host_ts: false,
                },
            );
            checks!(st_late > st_early);
            let (same_merged, n_same) = queue::Queue::tier3_merge_out_fences(
                &[&Some(fa_early.clone())],
                &[Some(fa_late.clone())],
                None,
            );
            eqs!(n_same => 1);
            checks!(same_merged[0].is_some());
            // Retiring only st_early must leave the merged fence (st_late) unsignaled.
            slot_a.retire_hardirq(st_early, 0);
            checks!(
                shim::fence_is_signaled(fa_early.raw()),
                shim::fence_is_signaled(fa3.raw()),
                shim::fence_is_signaled(out_b.raw()),
                !shim::fence_is_signaled(same_merged[0].as_ref().map_or(core::ptr::null_mut(), |f| f.raw()))
            );
            // Retiring st_late signals the merged fence cleanly.
            slot_a.retire_hardirq(st_late, 0);
            checks!(
                shim::fence_is_signaled(fa_late.raw()),
                shim::fence_is_signaled(same_merged[0].as_ref().map_or(core::ptr::null_mut(), |f| f.raw()))
            );
        }
    }

    #[test]
    fn test_g17p_render_pool_give_back() {
        use queue::{g17p_render_pool_pressure_pick, g17p_wide_render_pools};
        /* Only the four-cluster 26B123 part places wide render pools in the shared window. */
        let t6041 = ok!(chip::lookup_by_id(0x6041));
        eqs!(
            g17p_wide_render_pools(t6041, 4) => true,
            g17p_wide_render_pools(t6041, 2) => false
        );
        /* Pressure gives back the least recently used pool first, one per placement retry. */
        eqs!(
            g17p_render_pool_pressure_pick([(30u64, 'a'), (10, 'b'), (20, 'c')]) => Some('b'),
            g17p_render_pool_pressure_pick([(5u64, 'a')]) => Some('a'),
            g17p_render_pool_pressure_pick(core::iter::empty::<(u64, char)>()) => None
        );
    }

    #[test]
    fn test_t6041_m4max_v26b123_and_4cluster_features() {
        let spec = ok!(chip::lookup_by_id(0x6041));
        eqs!(
            spec.gpu_gen => 16,
            spec.gpu_variant => 'C' as u32,
            spec.hal_gen => 200,
            spec.render_pairs() => 1,
            spec.max_tile_buffer_bytes => 49152
        );
        checks!(
            spec.is_sksm_v26b123(),
            fw::sksm_v26b123_defer_eps(spec),
            fw::sksm_v26b123_defer_eps(ok!(chip::lookup_by_id(0x6040))),
            !fw::sksm_v26b123_defer_eps(ok!(chip::lookup_by_id(0x8140))),
            !fw::sksm_v26b123_defer_eps(ok!(chip::lookup_by_id(0x6050))),
            v::PM_METRICS_VA == 0x10_0008_0000,
            v::PM_METRICS_SIZE == 0x8000,
            spec.has_flag(chip::CHIP_F_T6040_CAL),
            spec.firmware_render_cross_waits(),
            spec.firmware_cross_waits()
        );
        /* 4-cluster v26b123 profile, MCC 8->6 shift, and AON table key validation. */
        let prof = ok!(v::v26b123_profile(4));
        eqs!(prof.aon_sensors.len() => 5, prof.power_overlay.len() => 4);
        let mut wins = *prof.windows;
        eqs!(wins[1].instances => 8, wins[2].va => v::V26B123_MMIO_APERTURE + 0x2c_c000);
        let mut cal = v::V26b123Calibration {
            states_a: [0, 1, 2, 3, 4, 6, 8, 10, 12, 14, 15],
            states_b: [0, 1, 2, 3, 4, 6, 7, 9, 11, 13, 15],
            relative_a: [0, 10, 18, 25, 31, 40, 50, 62, 70, 78, 100],
            relative_b: [0, 0, 22, 36, 47, 57, 68, 78, 84, 91, 100],
            sram_min_mv: 810,
            leakage: [0; 56],
            max_power_mw: 129_702,
            active_mcc_mask: Some(0x3f),
            aon_table: None,
            clusters: 4,
            core_mask: 0xf6_fdbf_6fdb,
            base_pstate: 1,
        };
        ok!(cal.apply_mcc(&mut wins, v::T6040_DEFAULT_SGX_PHYS));
        eqs!(wins[1].instances => 6, wins[2].va => v::V26B123_MMIO_APERTURE + 0x29_c000);
        ok!(cal.check_cores(&[0x3db, 0x3db, 0x3db, 0x3db]));
        cal.core_mask = 0;
        checks!(cal.check_cores(&[0x3db, 0x3db, 0x3db, 0x3db]).is_err());

        let mut aon_tbl = [0u32; 15];
        for (i, &k) in v::T6041_AON_KEYS.iter().enumerate() {
            aon_tbl[i * 3] = k;
            aon_tbl[i * 3 + 1] = 0x00c2_0001 + i as u32;
            aon_tbl[i * 3 + 2] = 0x1401;
        }
        checks!(v::v26b123_check_aon_keys(&aon_tbl));
        let rows = v::v26b123_aon_sensors_from_table(&aon_tbl);
        eqs!(rows[0].key => *b"g0TR", rows[4].key => *b"r0TR");
        aon_tbl[6] = 0;
        checks!(!v::v26b123_check_aon_keys(&aon_tbl));

        /* 4-cluster compute operand layout (0x80000) stays disjoint from Pool and next slot. */
        let clay = queue::SksmComputeLayout::new_for_clusters(false, true, 4, 32);
        let clay_next = queue::SksmComputeLayout::new_for_clusters(false, true, 4, 33);
        let (op_va, op_sz) = clay.range(queue::CompObj::Operand);
        let (pool_va, pool_sz) = clay.range(queue::CompObj::Pool);
        let (next_va, _) = clay_next.range(queue::CompObj::KickRing);
        eqs!(op_sz => 0x80000);
        checks!(op_va + op_sz <= pool_va, pool_va + pool_sz <= next_va);
        assert_disjoint_aligned(&clay.client_ranges());
        let mut cdesc = kbuf!(0x1000);
        let op = 0x70_041a_0000u64;
        cmd::encode_sksm_compute_v25f84(&mut cdesc, &cmd::SksmComputeArgs {
            operand_gva: op, num_clusters: 4, ..compute_args()
        });
        let find_reg = |buf: &[u8], reg: u32| -> Option<u64> {
            let n = usize::from(rd16(buf, 0x01e));
            for i in 0..n {
                let off = 0x040 + i * 12;
                if rd32(buf, off) == reg {
                    return Some(rd64(buf, off + 4));
                }
            }
            None
        };
        eqs!(find_reg(&cdesc, 0x0a5c9) => Some(op + 0x3c000),
             find_reg(&cdesc, 0x140a8) => Some(op + 0x7a800));

        /* 4-cluster V25G83 deflake offsets, clustered vs ta_mode_1 TA words, and 32-block TVB step. */
        eqs!(
            cmd::v25g83_deflake_offsets(4) => (0x140, 0xfc0),
            cmd::v25g83_deflake_offsets(2) => (0xa0, 0x820),
            cmd::v25g83_ta_segment_words(4, false) => (0x28_0540, 4, 0x5c),
            cmd::v25g83_ta_segment_words(4, true) => (1, 0, 0x3c),
            cmd::v25g83_ta_segment_words(2, false) => (0x20_0440, 4, 0x3c)
        );
        let pb4 = cmd::PbLayout::new_for(false, 64 << 30, true);
        let tvb4 = target::tvb::Layout::new(pb4);
        eqs!(
            pb4.normal_blocks => cmd::G17P_PB_MAX_BLOCKS,
            pb4.normal_blocks + 1 => cmd::G17P_PB_BLOCK_SLOTS,
            pb4.grow_step => cmd::G17P_PB_GROW_FOUR_CLUSTERS,
            tvb4.firmware_step(48) => 32
        );
    }

    #[test]
    fn test_wn_allocation_does_not_wrap_past_oldest_live_node() {
        let mut table = vm::WnTable::new();
        let mut next = 0x40u32;
        let (idx0, word0) = ok!(table.claim_for(1, &mut next));
        assert_eq!((idx0, word0), (0, 0x40));
        for expected in 1..vm::SKSM_WN_COUNT {
            let (idx, word) = ok!(table.claim_for(1, &mut next));
            assert_eq!(idx, expected);
            assert_eq!(word, 0x40 + expected as u32);
            table.release(idx);
        }
        assert_eq!(next, 0x40 + vm::SKSM_WN_COUNT as u32);
        assert_eq!(table.claim_for(1, &mut next), None);
        assert_eq!(next, 0x7f);
        assert_eq!(table.claim_for(1, &mut next), None);
        assert_eq!(next, 0x7f);
        table.release(idx0);
        assert_eq!(table.claim_for(1, &mut next), Some((0, 0x80)));
        assert_eq!(next, 0x81);
        table.release(0);

        let (idx1, word1) = ok!(table.claim_for(1, &mut next));
        assert_eq!((idx1, word1), (1, 0x81));
        for expected in 2..vm::SKSM_WN_COUNT {
            let (idx, _) = ok!(table.claim_for(1, &mut next));
            assert_eq!(idx, expected);
            table.release(idx);
        }
        assert_eq!(table.claim_for(1, &mut next), Some((0, 0xc0)));
        table.release(0);
        assert_eq!(next, 0xc1);
        assert_eq!(table.claim_for(1, &mut next), None);
        assert_eq!(next, 0xc1);
        table.release(idx1);
    }

    #[test]
    fn test_classic_user_empty_ttb1_root() {
        let slot = 5usize;
        let kpt_dma = 0x8_1000_0000u64;
        let empty_dma = 0x8_2000_0000u64;
        assert_eq!(
            uat::user_ttb1_entry(false, kpt_dma, empty_dma, slot),
            empty_dma | uat::PTE_VALID | ((slot as u64) << 48),
        );
        assert_eq!(
            uat::user_ttb1_entry(true, kpt_dma, empty_dma, slot),
            kpt_dma | uat::PTE_VALID | ((slot as u64) << 48),
        );
        assert_eq!(
            uat::user_ttb1_entry(false, kpt_dma, 0, slot),
            0,
        );
    }

    #[test]
    fn test_classic_mesh_output_flag_gated_by_bound() {
        use uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT as MESH;
        let g16g = ok!(chip::lookup_by_id(0x8132));
        assert!(g16g.is_classic() && g16g.max_mesh_workgroups > 0);
        assert!(ring::RenderLimits::of(g16g).render_flags & MESH != 0);
        let g15c = ok!(chip::lookup_by_id(0x6031));
        assert!(g15c.is_classic() && g15c.max_mesh_workgroups == 0);
        assert_eq!(ring::RenderLimits::of(g15c).render_flags & MESH, 0);
        let m5 = ok!(chip::lookup_by_id(0x6050));
        assert!(m5.is_m5_family() && m5.max_mesh_workgroups == 0);
        assert!(ring::RenderLimits::of(m5).render_flags & MESH != 0);
    }

    #[test]
    fn test_classic_priority_aging() {
        use fw::{classic_effective_prio as eff, classic_outranked as outranked, CLASSIC_AGE_TURNS as AGE};
        assert_eq!(eff(3, 0), 3);
        assert_eq!(eff(3, AGE - 1), 3);
        assert_eq!(eff(3, AGE), 2);
        assert_eq!(eff(3, 2 * AGE), 1);
        assert_eq!(eff(3, 10 * AGE), 0);
        assert!(outranked(1, eff(3, AGE - 1), [(2, eff(2, 0))]));
        assert!(!outranked(1, eff(3, AGE), [(2, eff(2, 0))]));
        assert!(outranked(2, eff(2, 0), [(1, eff(3, 2 * AGE))]));
    }

    #[test]
    fn test_sg_seek_index_equivalence() {
        assert_eq!(shim::sg_seek_index_selftest(), 0);
    }

    #[test]
    fn test_classic_compute_scratch_slots_and_scs_uma_base() {
        /* Concurrent same-VM compute pipes get distinct scratch slots; same-pipe FIFO reuses. */
        eqs!(
            vm::pick_classic_compute_scratch(&[(0, false), (0, false)], 10) => Some(0),
            vm::pick_classic_compute_scratch(&[(10, true), (0, false)], 10) => Some(0),
            vm::pick_classic_compute_scratch(&[(10, true), (0, false)], 12) => Some(1),
            vm::pick_classic_compute_scratch(&[(10, true), (12, true)], 12) => Some(1),
            vm::pick_classic_compute_scratch(&[(10, true), (12, true)], 14) => None,
            vm::pick_classic_compute_scratch(&[(10, true), (12, false)], 14) => Some(1),
        );
        let s0 = vm::classic_compute_scratch_ranges(8192, 0x4000, 0x4_0000, 0);
        let s1 = vm::classic_compute_scratch_ranges(8192, 0x4000, 0x4_0000, 1);
        checks!(
            s0[1].0 + s0[1].1 <= s1[0].0,
            vm::CLASSIC_SCS_UMA_BASE >= 2,
            vm::CLASSIC_SCS_UMA_BASE + vm::CLASSIC_SCS_UNITS as u32 <= 32,
        );
    }

    #[test]
    fn test_classic_long_compute_gap_deadline_and_priority_yield() {
        let now = 5_000_000_000u64;
        /* A compute that retired 2 s ago must not reopen a fresh 50 ms gap at discovery time. */
        let stale_ret = now - 2_000_000_000;
        assert!(fw::classic_long_compute_gap_deadline(stale_ret, now) < now);
        /* A recent retirement keeps the remaining portion of the 50 ms window open. */
        let recent_ret = now - 10_000_000;
        assert_eq!(
            fw::classic_long_compute_gap_deadline(recent_ret, now),
            recent_ret + fw::CLASSIC_LONG_COMPUTE_GAP_NS
        );
        /* Zero fallback uses discovery time when no retirement timestamp was recorded. */
        assert_eq!(
            fw::classic_long_compute_gap_deadline(0, now),
            now + fw::CLASSIC_LONG_COMPUTE_GAP_NS
        );

        /* High-priority long compute yielding for the gap must not outrank a lower-priority queue. */
        let mut tr = ok!(fw::ClassicEngineTrack::new());
        let high = fw::ClassicTurn { queue: 1, prio: 1 };
        let low = fw::ClassicTurn { queue: 2, prio: 3 };
        let kind = fw::ClassicWaitKind::LongCompute { rt: false };
        let _ = tr.register_waiter(low, 20, kind, None, now);
        let _ = tr.register_waiter(high, 10, kind, None, now);
        assert!(tr.outranked(low, 20));
        let _ = tr.forget_waiter(high.queue, now);
        assert!(!tr.outranked(low, 20));
    }

    /// A long compute held by the gap and a render it outranks sleep on their gates while the
    /// engine is idle: only the waiter timer can end that.
    #[test]
    fn test_classic_long_compute_gap_arms_timer() {
        use kernel::dma_fence::RawDmaFence;

        let now = 1_000_000_000u64;
        let long = fw::ClassicTurn { queue: 1, prio: 2 };
        let low = fw::ClassicTurn { queue: 2, prio: 3 };
        let render = fw::ClassicWaitKind::Render { mesh: false, initbm: false };
        let mut tr = ok!(fw::ClassicEngineTrack::new());
        tr.set_sep_long_for_test(true);
        let kind = fw::ClassicWaitKind::LongCompute { rt: false };
        let gate_long = ok!(tr.register_waiter(long, 1, kind, None, now));
        let gate_low = ok!(tr.register_waiter(low, 2, render, None, now));

        // Inside the gap nobody wakes, so the timer has to be armed, without spinning.
        tr.set_long_compute_gap_for_test(fence::now_ns() + 10_000_000_000);
        let mut wakes = [None, None];
        let (n, delay) = tr.take_next_wakes(now, &mut wakes);
        assert_eq!(n, 0);
        assert_eq!(delay, Some(fw::CLASSIC_WAITER_GRACE_NS));

        // Work in flight or being published wakes the waiters itself.
        ok!(tr.claim_render(3, false));
        assert!(tr.next_grace_delay_ns(now).is_none());
        tr.release_render(3, false);

        // Once the gap is over the long compute runs first, then the render.
        tr.set_long_compute_gap_for_test(fence::now_ns().saturating_sub(1));
        let (n, delay) = tr.take_next_wakes(now, &mut wakes);
        assert_eq!(n, 1);
        assert_eq!(delay, Some(fw::CLASSIC_WAITER_GRACE_NS));
        ok!(wakes[0].take()).signal();
        assert!(shim::fence_is_signaled(gate_long.raw()));
        assert!(!shim::fence_is_signaled(gate_low.raw()));
        let (_, n, _) = tr.forget_waiter_batch(long.queue, now, &mut wakes);
        assert_eq!(n, 1);
        ok!(wakes[0].take()).signal();
        assert!(shim::fence_is_signaled(gate_low.raw()));
        assert!(tr.next_grace_delay_ns(now).is_none());
    }

    #[test]
    fn test_classic_long_compute_render_separation() {
        use fence::note_compute_ewma_us;
        use fw::{
            classic_compute_is_long, classic_long_compute_inflight_ns, classic_sends_long_compute,
            CLASSIC_LONG_COMPUTE_EMA_US, CLASSIC_LONG_COMPUTE_INFLIGHT_NS,
        };
        use kernel::dma_fence::RawDmaFence;

        /* EWMA step matches stock 50% decay clamped to [1, 100_000] us. */
        assert_eq!(note_compute_ewma_us(0, 0), 1);
        assert_eq!(note_compute_ewma_us(0, 400_000), 100_000);
        assert_eq!(note_compute_ewma_us(100_000, 10_000), 55_000);
        assert_eq!(note_compute_ewma_us(55_000, 10_000), 32_500);
        assert!(classic_sends_long_compute(CLASSIC_LONG_COMPUTE_EMA_US));
        assert!(!classic_sends_long_compute(CLASSIC_LONG_COMPUTE_EMA_US - 1));

        /* Adaptive in-flight threshold: 2x EWMA clamped to [10 ms, 50 ms]. */
        assert_eq!(
            classic_long_compute_inflight_ns(0),
            CLASSIC_LONG_COMPUTE_INFLIGHT_NS,
        );
        assert_eq!(
            classic_long_compute_inflight_ns(3_000),
            CLASSIC_LONG_COMPUTE_INFLIGHT_NS,
        );
        assert_eq!(classic_long_compute_inflight_ns(15_000), 30_000_000);
        assert_eq!(classic_long_compute_inflight_ns(25_000), 50_000_000);
        assert_eq!(classic_long_compute_inflight_ns(80_000), 50_000_000);

        /* Started from max(published, pipe_retired): steady 25 ms dispatches stay non-long up to
         * 50 ms; unknown history flips at 10 ms; known-long queues count as long immediately. */
        let base = 1_000_000_000u64;
        assert!(!classic_compute_is_long(0, base, base + 9_999_999));
        assert!(classic_compute_is_long(0, base, base + 10_000_000));
        assert!(!classic_compute_is_long(25_000, base, base + 49_999_999));
        assert!(classic_compute_is_long(25_000, base, base + 50_000_000));
        assert!(classic_compute_is_long(50_000, base, base));

        // Cover Classic policies carried over from drm/asahi.
        for (id, overlap) in [
            (0x6030, true),
            (0x6031, true),
            (0x6034, true),
            (0x8122, false),
            (0x8132, false),
        ] {
            assert_eq!(ok!(chip::lookup_by_id(id)).render_beside_long_compute, overlap);
        }

        /* Directed-waiter separation: parked same-VM render stays blocked while same-VM long
         * compute is active in comp_timing, and parked LongCompute stays blocked while same-VM
         * render is active. */
        let mut tr = ok!(fw::ClassicEngineTrack::new());
        tr.set_sep_long_for_test(true);
        let slot_c = stamp_slot!(1);
        let slot_r = stamp_slot!(2);
        let (f_comp, _) = ok!(slot_c.push(true));
        let old_pub = fence::now_ns().saturating_sub(CLASSIC_LONG_COMPUTE_INFLIGHT_NS + 5_000_000);
        ok!(tr.note_compute_for_test(10, f_comp.clone(), false));
        ok!(tr.note_comp_timing_for_test(fw::ClassicCompTiming {
            vm_id: 10,
            queue: 1,
            fence: f_comp.clone(),
            slot: slot_c.clone(),
            owner: ok!(fence::ComputeOwner::new(2_000)),
            published_ns: old_pub,
        }));
        let rend_turn = fw::ClassicTurn { queue: 2, prio: 2 };
        let gate_r = ok!(tr.register_waiter(
            rend_turn,
            10,
            fw::ClassicWaitKind::Render { mesh: false, initbm: false },
            None,
            base,
        ));
        assert!(tr.take_next_wake(base + 1_000).is_none());
        assert_eq!(slot_c.retire_hardirq(1, 1), 1);
        let woken_r = ok!(tr.take_next_wake(base + 2_000));
        assert_eq!(woken_r.raw(), gate_r.raw());
        woken_r.signal();
        let _ = tr.forget_waiter(rend_turn.queue, base + 2_500);

        let (f_rend, _) = ok!(slot_r.push(false));
        ok!(tr.note_render_for_test(10, f_rend, false, false));
        let comp_turn = fw::ClassicTurn { queue: 1, prio: 2 };
        let gate_c = ok!(tr.register_waiter(
            comp_turn,
            10,
            fw::ClassicWaitKind::LongCompute { rt: false },
            None,
            base + 3_000,
        ));
        assert!(tr.take_next_wake(base + 4_000).is_none());
        assert_eq!(slot_r.retire_hardirq(1, 1), 1);
        let woken_c = ok!(tr.take_next_wake(base + 5_000));
        assert_eq!(woken_c.raw(), gate_c.raw());
        woken_c.signal();
        /* Same-VM LongCompute must yield to a waiting or woken same-VM Render even when
         * uncontended by other VMs and after long_compute_gap_ns expires. */
        let mut tr2 = ok!(fw::ClassicEngineTrack::new());
        tr2.set_sep_long_for_test(true);
        let q1_rend = fw::ClassicTurn { queue: 11, prio: 2 };
        let q0_long = fw::ClassicTurn { queue: 10, prio: 2 };
        let rend_k = fw::ClassicWaitKind::Render { mesh: false, initbm: false };
        let _g_r = ok!(tr2.register_waiter(q1_rend, 10, rend_k, None, base));
        checks!(
            tr2.compute_yields_to_waiter(q0_long, 10, true, base + 1_000),
            !tr2.compute_yields_to_waiter(q0_long, 10, false, base + 1_000),
        );
        let woken_r2 = ok!(tr2.take_next_wake(base + 2_000));
        woken_r2.signal();
        checks!(
            tr2.compute_yields_to_waiter(q0_long, 10, true, base + 2_500),
            !tr2.compute_yields_to_waiter(fw::ClassicTurn { queue: 12, prio: 2 }, 10, false, base + 2_500),
        );

        /* Under contention, a share-capped same-VM short compute waiter (such as a render
         * queue's follow-up compute blit) keeps its waiter slot until the active compute retires,
         * makes both LongCompute and peer same-VM short compute yield, and never yields to a
         * waiting same-VM LongCompute. */
        let mut tr3 = ok!(fw::ClassicEngineTrack::new());
        tr3.set_sep_long_for_test(true);
        tr3.note_contention(base);
        let slot_long = stamp_slot!(95);
        let (f_long, _) = ok!(slot_long.push(true));
        ok!(tr3.note_compute_for_test(10, f_long, false));
        let q1_blit = fw::ClassicTurn { queue: 11, prio: 2 };
        let q2_short = fw::ClassicTurn { queue: 12, prio: 2 };
        let comp_k = fw::ClassicWaitKind::Compute { rt: false };
        let long_k = fw::ClassicWaitKind::LongCompute { rt: false };
        let g_blit = ok!(tr3.register_waiter(q1_blit, 10, comp_k, None, base + 1_000));
        let _g_long = ok!(tr3.register_waiter(q0_long, 10, long_k, None, base + 1_500));
        checks!(tr3.take_next_wake(base + 2_000).is_none());
        eqs!(slot_long.retire_hardirq(1, 1) => 1);
        let woken_blit = ok!(tr3.take_next_wake(base + 3_000));
        assert_eq!(woken_blit.raw(), g_blit.raw());
        woken_blit.signal();
        checks!(
            tr3.compute_yields_to_waiter(q0_long, 10, true, base + 3_500),
            tr3.compute_yields_to_waiter(q2_short, 10, false, base + 3_500),
        );
        let _ = tr3.forget_waiter(q1_blit.queue, base + 4_000);
        checks!(!tr3.compute_yields_to_waiter(q2_short, 10, false, base + 4_500));
    }

    #[test]
    fn test_classic_share_budget_contention() {
        let t0 = 1_000_000_000u64;
        assert!(!fw::classic_share_contended(None, t0));
        assert!(fw::classic_share_contended(Some(t0), t0));
        assert!(fw::classic_share_contended(
            Some(t0),
            t0 + fw::CLASSIC_SHARE_WINDOW_NS - 1
        ));
        assert!(!fw::classic_share_contended(
            Some(t0),
            t0 + fw::CLASSIC_SHARE_WINDOW_NS
        ));

        /* Uncontended, no peer waiting: stacking compute flights is permitted. */
        assert!(!fw::classic_compute_share_capped(false, false, false, 15_000, 1));
        assert!(!fw::classic_compute_share_capped(false, false, false, 20, 16));
        assert!(!fw::classic_compute_share_capped(false, false, true, 60_000, 4));

        /* Recently contended, no peer waiting: time-budgeted cap (~4 ms) lets microsecond and
         * ~0.7-1.3 ms compute pipeline while capping >=4 ms and long compute at 1 in-flight (#5417). */
        assert!(!fw::classic_compute_share_capped(true, false, false, 20, 1));
        assert!(!fw::classic_compute_share_capped(true, false, false, 20, 63));
        assert!(fw::classic_compute_share_capped(true, false, false, 20, 64));
        assert!(!fw::classic_compute_share_capped(true, false, false, 0, 1));
        assert!(fw::classic_compute_share_capped(true, false, false, 0, 2));
        assert!(!fw::classic_compute_share_capped(true, false, false, 1_300, 2));
        assert!(fw::classic_compute_share_capped(true, false, false, 1_300, 3));
        assert!(fw::classic_compute_share_capped(true, false, false, 4_000, 1));
        assert!(fw::classic_compute_share_capped(true, false, false, 15_000, 1));
        assert!(fw::classic_compute_share_capped(true, false, true, 60_000, 1));

        /* Live peer waiter: 0 in-flight enters; >=1 active or publishing caps both short and long
         * compute immediately so waiting peers (e.g. compositor) enter between commands. */
        assert!(!fw::classic_compute_share_capped(false, true, false, 20, 0));
        assert!(fw::classic_compute_share_capped(false, true, false, 20, 1));
        assert!(fw::classic_compute_share_capped(true, true, true, 60_000, 1));

        /* Equal-priority peer render waiter must not starve behind share-capped compute. */
        use kernel::dma_fence::{Fence, RawDmaFence};
        let mut tr = ok!(fw::ClassicEngineTrack::new());
        let comp_turn = fw::ClassicTurn { queue: 1, prio: 2 };
        let rend_turn = fw::ClassicTurn { queue: 2, prio: 2 };
        let comp_kind = fw::ClassicWaitKind::Compute { rt: false };
        let rend_kind = fw::ClassicWaitKind::Render { mesh: false, initbm: false };

        // Leave a retired entry at the front. Swapping it out would put C2 ahead of C1.
        let slot = stamp_slot!(1);
        let (old, _) = ok!(slot.push(true));
        ok!(tr.note_compute_for_test(1, old, false));
        eqs!(slot.retire_hardirq(1, 1) => 1);
        tr.note_contention(t0);
        assert!(tr.compute_share_blocker(1, false, false, 0, t0).is_none());
        let (c1, _) = ok!(slot.push(true));
        ok!(tr.note_compute_for_test(1, c1.clone(), false));
        assert!(tr.compute_share_blocker(1, false, false, 0, t0).is_none());
        let (c2, _) = ok!(slot.push(true));
        ok!(tr.note_compute_for_test(1, c2.clone(), false));

        // C3 can refill the pipeline as soon as C1 retires, until a peer needs a turn.
        let mut to_wait = None;
        assert!(!tr.render_blockers(2, false, &mut to_wait));
        eqs!(ok!(to_wait.as_ref()).raw() => c2.raw());
        let refill = ok!(tr.compute_share_blocker(1, false, false, 0, t0));
        eqs!(ok!(refill).raw() => c1.raw());
        let gate_r = ok!(tr.register_waiter(rend_turn, 2, rend_kind, to_wait, t0));
        let peer = tr.compute_yields_to_waiter(comp_turn, 1, false, t0);
        assert!(peer);
        let lower = fw::ClassicTurn { prio: 3, ..comp_turn };
        let higher = fw::ClassicTurn { prio: 1, ..comp_turn };
        assert!(tr.compute_yields_to_waiter(lower, 1, false, t0));
        assert!(!tr.compute_yields_to_waiter(higher, 1, false, t0));
        let drain = ok!(tr.compute_share_blocker(1, peer, false, 0, t0));
        eqs!(ok!(drain).raw() => c2.raw());
        eqs!(slot.retire_hardirq(2, 2) => 1);
        let mut wakes: [Option<Fence>; 4] = [const { None }; 4];
        let (own, n, _) = tr.forget_waiter_batch(comp_turn.queue, t0, &mut wakes);
        assert!(own.is_none());
        assert_eq!(n, 0);
        assert!(!shim::fence_is_signaled(gate_r.raw()));
        assert!(tr.compute_share_blocker(1, false, false, 0, t0).is_none());
        let last = ok!(tr.compute_share_blocker(1, peer, false, 0, t0));
        eqs!(ok!(last).raw() => c2.raw());
        eqs!(slot.retire_hardirq(3, 3) => 1);
        assert!(tr.compute_share_blocker(1, peer, false, 0, t0).is_none());

        /* VM 1 compute re-enters right as its previous compute retires (before VM 2 wakes):
         * must yield immediately rather than reclaiming for CLASSIC_AGE_TURNS turns. */
        assert!(tr.compute_yields_to_waiter(comp_turn, 1, false, t0 + 1_000));
        let gate_c = ok!(tr.register_waiter(comp_turn, 1, comp_kind, None, t0 + 1_000));

        /* take_next_wakes wakes VM 2 render first, keeping VM 1 compute parked. */
        let (n, delay) = tr.take_next_wakes(t0 + 1_000, &mut wakes);
        assert_eq!(n, 1);
        assert!(delay.is_some());
        if let Some(f) = wakes[0].as_ref() {
            f.signal();
        }
        assert!(shim::fence_is_signaled(gate_r.raw()));
        assert!(!shim::fence_is_signaled(gate_c.raw()));

        /* While VM 2 holds woken grace, another fresh compute of VM 1 still yields. */
        assert!(tr.compute_yields_to_waiter(fw::ClassicTurn { queue: 3, prio: 2 }, 1, false, t0 + 2_000));
        /* Concurrent non-mesh render does not conflict with woken non-mesh render; compute does. */
        assert!(!tr.has_woken_conflict(4, rend_kind, t0 + 2_000));
        assert!(tr.has_woken_conflict(3, comp_kind, t0 + 2_000));

        /* VM 2 claims and retires -> wakes VM 1 compute; now VM 1 holds its own woken turn
         * and must proceed even if VM 2 registers a new waiter behind it. */
        let (_, n2, _) = tr.forget_waiter_batch(2, t0 + 3_000, &mut wakes);
        assert_eq!(n2, 1);
        if let Some(f) = wakes[0].as_ref() {
            f.signal();
        }
        assert!(shim::fence_is_signaled(gate_c.raw()));
        let _gate_r2 = ok!(tr.register_waiter(rend_turn, 2, rend_kind, None, t0 + 3_500));
        assert!(!tr.compute_yields_to_waiter(comp_turn, 1, false, t0 + 4_000));
        /* Fresh non-waiter render respects VM 1's woken compute grace. */
        assert!(tr.has_woken_conflict(4, rend_kind, t0 + 4_000));
    }

    #[test]
    fn test_classic_waiter_ewma_us_respected() {
        use kernel::dma_fence::{Fence, RawDmaFence};
        let t0 = 2_000_000_000u64;
        let slot1 = stamp_slot!(10);
        let (f1, _) = ok!(slot1.push(true));
        let (f2, _) = ok!(slot1.push(true));
        let turn = fw::ClassicTurn { queue: 7, prio: 2 };
        let kind = fw::ClassicWaitKind::Compute { rt: false };
        let mut wakes: [Option<Fence>; 4] = [const { None }; 4];

        /* Under contention with 2 active flights, ewma_us=0 caps at 2 (waiter stays blocked). */
        let mut tr0 = ok!(fw::ClassicEngineTrack::new());
        tr0.note_contention(t0);
        ok!(tr0.note_compute_for_test(1, f1.clone(), false));
        ok!(tr0.note_compute_for_test(1, f2.clone(), false));
        let g0 = ok!(tr0.register_waiter_ewma(turn, 1, kind, 0, None, t0));
        let (n0, _) = tr0.take_next_wakes(t0 + 1_000, &mut wakes);
        assert_eq!(n0, 0);
        assert!(!shim::fence_is_signaled(g0.raw()));

        /* Same state with ewma_us=1 (sub-us light compute) allows up to 64 flights (waiter wakes). */
        let mut tr1 = ok!(fw::ClassicEngineTrack::new());
        tr1.note_contention(t0);
        ok!(tr1.note_compute_for_test(1, f1, false));
        ok!(tr1.note_compute_for_test(1, f2, false));
        let g1 = ok!(tr1.register_waiter_ewma(turn, 1, kind, 1, None, t0));
        let (n1, _) = tr1.take_next_wakes(t0 + 1_000, &mut wakes);
        assert_eq!(n1, 1);
        if let Some(f) = wakes[0].as_ref() {
            f.signal();
        }
        assert!(shim::fence_is_signaled(g1.raw()));
        eqs!(slot1.retire_hardirq(2, 2) => 2);
    }

    #[test]
    fn test_classic_tx_coalescer_rules() {
        use fw::{
            classic_ioctl_coalesce_eligible, ClassicTxCoalescer, PendingClassicTx,
            CLASSIC_COALESCE_MAX_CMDS, CLASSIC_COALESCE_MAX_ENTRIES,
        };

        /* d=1 (in_flight=0) and d=2 (in_flight=1) flush immediately with zero added latency. */
        assert!(!classic_ioctl_coalesce_eligible(0, false, false, false, false, false, false, 0));
        assert!(!classic_ioctl_coalesce_eligible(1, false, false, false, false, false, false, 0));
        assert!(classic_ioctl_coalesce_eligible(2, false, false, false, false, false, false, 0));
        /* Disqualifiers: first, initbm, rt, prior_barrier, cross_wait, drained, waiter_count. */
        assert!(!classic_ioctl_coalesce_eligible(4, true, false, false, false, false, false, 0));
        assert!(!classic_ioctl_coalesce_eligible(4, false, true, false, false, false, false, 0));
        assert!(!classic_ioctl_coalesce_eligible(4, false, false, true, false, false, false, 0));
        assert!(!classic_ioctl_coalesce_eligible(4, false, false, false, true, false, false, 0));
        assert!(!classic_ioctl_coalesce_eligible(4, false, false, false, false, true, false, 0));
        assert!(!classic_ioctl_coalesce_eligible(4, false, false, false, false, false, true, 0));
        assert!(!classic_ioctl_coalesce_eligible(4, false, false, false, false, false, false, 1));

        let mut c = ClassicTxCoalescer::new();
        assert!(!c.should_drain_ahead(0x20, 0));
        c.pending = Some(PendingClassicTx::Compute {
            ch: 2, qinfo_va: 0x1000, head: 4, event_id: 0x20, entries: 100, cmds: 1,
        });
        assert!(c.should_drain_ahead(0x20, 2));
        assert!(!c.should_drain_ahead(0x20, 3));
        assert!(!c.should_drain_ahead(0x21, 1));
        assert!(!c.should_drain_ahead(0x20, usize::MAX));
        assert!(c.can_merge_compute(2, 0x1000, 0x20, 140));
        /* Exceeds entry cap (240). */
        assert!(!c.can_merge_compute(2, 0x1000, 0x20, CLASSIC_COALESCE_MAX_ENTRIES - 99));
        /* Mismatch on ch, qinfo_va, or event_id. */
        assert!(!c.can_merge_compute(1, 0x1000, 0x20, 1));
        assert!(!c.can_merge_compute(2, 0x2000, 0x20, 1));
        assert!(!c.can_merge_compute(2, 0x1000, 0x21, 1));

        /* Count cap (16). */
        eqs!(CLASSIC_COALESCE_MAX_CMDS => 16);
        c.pending = Some(PendingClassicTx::Compute {
            ch: 2, qinfo_va: 0x1000, head: 4, event_id: 0x20, entries: 10,
            cmds: CLASSIC_COALESCE_MAX_CMDS - 1,
        });
        assert!(c.can_merge_compute(2, 0x1000, 0x20, 1));
        c.pending = Some(PendingClassicTx::Compute {
            ch: 2, qinfo_va: 0x1000, head: 4, event_id: 0x20, entries: 10,
            cmds: CLASSIC_COALESCE_MAX_CMDS,
        });
        assert!(!c.can_merge_compute(2, 0x1000, 0x20, 1));

        /* Render drain-ahead matches both FS and TA event IDs and enforces merge rules. */
        c.pending = Some(PendingClassicTx::Render {
            fs_ch: 1, ta_ch: 0, fs_qinfo_va: 0x3000, fs_head: 6, fs_event_id: 0x71,
            ta_qinfo_va: 0x4000, ta_head: 7, ta_event_id: 0x70,
            ta_entries: 120, fs_entries: 120, pair_id: 0, seq: 5,
            fs_dirty: true, ta_dirty: true, cmds: 2,
        });
        assert!(c.should_drain_ahead(0x70, 3));
        assert!(c.should_drain_ahead(0x71, 3));
        assert!(!c.should_drain_ahead(0x70, 4));
        assert!(!c.should_drain_ahead(0x72, 1));
        assert!(c.can_merge_render(1, 0, 0x3000, 0x4000, 0x71, 0x70, 0, 120, 120));
        assert!(!c.can_merge_render(1, 0, 0x3000, 0x4000, 0x71, 0x70, 0, 121, 1));
        assert!(!c.can_merge_render(1, 0, 0x3000, 0x4000, 0x71, 0x70, 1, 1, 1));
        assert!(!c.can_merge_compute(2, 0x1000, 0x20, 1));

        let mut reserved = [0u32; 12];
        reserved[0] = 2;
        reserved[1] = 2;
        c.discard_unreserve(&mut reserved);
        assert!(c.pending.is_none());
        eqs!(reserved[0] => 1, reserved[1] => 1);
    }

    #[test]
    fn test_classic_cross_queue_pin_and_adoption() {
        use kernel::dma_fence::RawDmaFence;
        use kernel::sync::Arc;
        for chip_id in [0x8122u32, 0x6030, 0x6031, 0x8132] {
            let spec = ok!(chip::lookup_by_id(chip_id));
            checks!(
                spec.firmware_cross_waits(),
                !spec.firmware_render_cross_waits(),
                !spec.compute_visible_completion(),
            );
        }
        let pin = ok!(fw::ClassicPipePin::new(0x21, 0x70_0001_0000));
        eqs!(pin.pin_count() => 0);
        pin.rgen.store(7, core::sync::atomic::Ordering::Relaxed);
        pin.vm_id.store(42, core::sync::atomic::Ordering::Release);

        let prod_slot = stamp_slot!(21);
        let cons_slot = stamp_slot!(22);
        let (pf, _) = ok!(prod_slot.push(true));
        let (cf, c_stamp) = ok!(cons_slot.push(true));
        fence::export_source(
            &pf,
            fence::FwSource {
                qid: 0x21, ts: 0x100, render: false, vm: 42, gen: 7, has_host_ts: false,
            },
        );

        let mut waits = queue::FwWaits::new();
        /* Cross-VM fence must be rejected. */
        assert!(!waits.adopt(&pf, 99, true));
        /* Same-VM fence is adopted. */
        assert!(waits.adopt(&pf, 42, true));
        let mut out: [Option<(fence::FwSource, kernel::dma_fence::Fence)>; 2] =
            [const { None }; 2];
        /* Own event_id is skipped for compute self-waits. */
        eqs!(waits.peek_classic_sources(true, 0, Some(0x21), &mut out) => 0);
        /* Foreign queue sees the source. */
        eqs!(waits.peek_classic_sources(true, 0, Some(0x22), &mut out) => 1);
        waits.mark_classic_taken(true, 0);
        eqs!(waits.peek_classic_sources(true, 0, Some(0x22), &mut out) => 0);

        /* Pin held by consumer StampSlot drops to 0 on retirement. */
        pin.pins.fetch_add(1, core::sync::atomic::Ordering::AcqRel);
        let guard = fw::ClassicPipePinGuard(Arc::clone(&pin));
        eqs!(pin.pin_count() => 1);
        cons_slot.set_producer(c_stamp, &pf);
        cons_slot.set_classic_pin(c_stamp, guard);
        eqs!(pin.pin_count() => 1);
        eqs!(cons_slot.retire_hardirq(c_stamp, 1) => 1);
        eqs!(pin.pin_count() => 0);
        assert!(shim::fence_is_signaled(cf.raw()));

        /* Producer failure propagates ECANCELED to consumer. */
        let (pf2, p2) = ok!(prod_slot.push(true));
        let (cf2, c2) = ok!(cons_slot.push(true));
        pin.pins.fetch_add(1, core::sync::atomic::Ordering::AcqRel);
        let guard2 = fw::ClassicPipePinGuard(Arc::clone(&pin));
        cons_slot.set_producer(c2, &pf2);
        cons_slot.set_classic_pin(c2, guard2);
        eqs!(pin.pin_count() => 1);
        prod_slot.abort_all(EIO);
        assert!(shim::fence_error(pf2.raw()) < 0);
        eqs!(cons_slot.retire_hardirq(c2, 2) => 1);
        eqs!(pin.pin_count() => 0);
        eqs!(shim::fence_error(cf2.raw()) => ECANCELED.to_errno());
        let _ = p2;

        /* Producer table pinning: vm_id == 0 is always rejected, clearing vm_id while a
         * guard is held blocks new pins both during and after the guard's lifetime, and
         * writing rgen before vm_id (Release) publishes the new (vm_id, rgen) pair. */
        let mut table: [Option<Arc<fw::ClassicPipePin>>; 0x22] = [const { None }; 0x22];
        table[0x21] = Some(Arc::clone(&pin));

        /* vm_id == 0 must always be rejected even if the pin itself holds vm_id == 0. */
        let zero_pin = ok!(fw::ClassicPipePin::new(0x20, 0x70_0002_0000));
        table[0x20] = Some(Arc::clone(&zero_pin));
        assert!(fw::pin_classic_producer_in(&table, 0x20, 0, 0).is_none());

        /* Active guard held when vm_id is cleared under the table lock. */
        let held = fw::pin_classic_producer_in(&table, 0x21, 42, 7);
        assert!(held.is_some());
        eqs!(pin.pin_count() => 1);
        fw::clear_classic_producer_vm(&table, &pin);
        assert!(fw::pin_classic_producer_in(&table, 0x21, 42, 7).is_none());
        assert!(fw::pin_classic_producer_in(&table, 0x21, 0, 7).is_none());
        eqs!(pin.pin_count() => 1);
        drop(held);
        eqs!(pin.pin_count() => 0);
        assert!(fw::pin_classic_producer_in(&table, 0x21, 42, 7).is_none());

        /* Re-publish with rgen before vm_id (Release): old pair rejected, new pair accepted. */
        pin.rgen.store(8, core::sync::atomic::Ordering::Relaxed);
        pin.vm_id.store(43, core::sync::atomic::Ordering::Release);
        assert!(fw::pin_classic_producer_in(&table, 0x21, 42, 7).is_none());
        assert!(fw::pin_classic_producer_in(&table, 0x21, 43, 7).is_none());
        let repinned = fw::pin_classic_producer_in(&table, 0x21, 43, 8);
        assert!(repinned.is_some());
        eqs!(pin.pin_count() => 1);
        drop(repinned);
        eqs!(pin.pin_count() => 0);
    }

    /// Only the generation 15 layout maps the GPU-only memory of a render pair cached, with the
    /// leaf word drm/asahi uses there.
    #[test]
    fn test_classic_gpu_only_pte() {
        eqs!(
            vm::classic_gpu_only_pte(true) => uat::PTE_GPU_CACHED_RW,
            vm::classic_gpu_only_pte(true) => 0x00c0_0000_0000_0c83,
            vm::classic_gpu_only_pte(false) => uat::PTE_GPU_SHARED_RW
        );
        for (chip_id, g15) in [(0x8122u32, true), (0x6030, true), (0x6031, true), (0x8132, false)] {
            eqs!(ok!(chip::lookup_by_id(chip_id)).is_classic_g15() => g15);
        }
    }

    #[test]
    fn test_classic_pb_heap_tiers_and_layout() {
        use vm::{
            classic_pb_target_tier, classic_pb_tier_eligible, Vm, PB_HEAP_BYTES,
            PB_HEAP_EXT_RANGES, PB_HEAP_MAX_BLOCKS, PB_HEAP_MAX_BYTES, PB_HEAP_TIER1_BLOCKS,
            PB_HEAP_TIER_BLOCKS,
        };

        eqs!(PB_HEAP_TIER_BLOCKS => [512, 1024, 2048]);
        eqs!(PB_HEAP_BYTES => 64 * 1024 * 1024);
        eqs!(PB_HEAP_MAX_BYTES => 256 * 1024 * 1024);
        eqs!(PB_HEAP_EXT_RANGES[0] => (0x70_c400_0000, 64 * 1024 * 1024));
        eqs!(PB_HEAP_EXT_RANGES[1] => (0x70_c800_0000, 128 * 1024 * 1024));
        eqs!(PB_HEAP_EXT_RANGES[1].0 + PB_HEAP_EXT_RANGES[1].1 => 0x70_d000_0000);

        /* Light d=1/2 clients stay at 64 MiB; deep d>=4 overlap jumps straight to 256 MiB. */
        eqs!(classic_pb_target_tier(0, 4) => 0);
        eqs!(classic_pb_target_tier(1, 4) => 0);
        eqs!(classic_pb_target_tier(2, 4) => 0);
        eqs!(classic_pb_target_tier(1, 6) => 0);
        eqs!(classic_pb_target_tier(3, 4) => 2);
        eqs!(classic_pb_target_tier(3, 6) => 2);
        eqs!(classic_pb_target_tier(1, 8) => 2);

        let ext0 = PB_HEAP_EXT_RANGES[0].1;
        let ext1 = PB_HEAP_EXT_RANGES[1].1;
        assert!(!classic_pb_tier_eligible(0, 512, ext0, u64::MAX, true));
        assert!(!classic_pb_tier_eligible(1, 1024, ext0, u64::MAX, true));
        assert!(!classic_pb_tier_eligible(1, 512, ext0, ext0 * 4 - 1, true));
        assert!(!classic_pb_tier_eligible(1, 512, ext0, ext0 * 4, false));
        assert!(classic_pb_tier_eligible(1, 512, ext0, ext0 * 4, true));
        assert!(classic_pb_tier_eligible(2, 1024, ext1, ext1 * 4, true));
        assert!(!classic_pb_tier_eligible(2, 2048, ext1, ext1 * 4, true));

        /* Verify 512 / 1024 / 2048 block and page table encoding fits in 0x8000 bytes. */
        let mut bb = KVVec::new();
        ok!(bb.resize(0x8000, 0u8, GFP_KERNEL));
        let mut pp = KVVec::new();
        ok!(pp.resize(0x8000, 0u8, GFP_KERNEL));
        Vm::encode_classic_pb_block_list_range(&mut bb, 0, 512);
        Vm::encode_classic_pb_page_list_range(&mut pp, 0, 512);
        Vm::encode_classic_pb_block_list_range(&mut bb, 512, PB_HEAP_TIER1_BLOCKS);
        Vm::encode_classic_pb_page_list_range(&mut pp, 512, PB_HEAP_TIER1_BLOCKS);
        Vm::encode_classic_pb_block_list_range(&mut bb, PB_HEAP_TIER1_BLOCKS, PB_HEAP_MAX_BLOCKS);
        Vm::encode_classic_pb_page_list_range(&mut pp, PB_HEAP_TIER1_BLOCKS, PB_HEAP_MAX_BLOCKS);

        let base = (0x70_c000_0000u64 - 0x10_0000_0000u64) / 0x8000;
        let rd64 = |b: &[u8], off: usize| u64::from_le_bytes(ok!(b[off..off + 8].try_into()));
        let rd32 = |b: &[u8], off: usize| u32::from_le_bytes(ok!(b[off..off + 4].try_into()));
        eqs!(
            rd64(&bb, 0) => base,
            rd64(&bb, 511 * 8) => base + 511 * 4,
            rd64(&bb, 512 * 8) => base + 512 * 4,
            rd64(&bb, 1024 * 8) => base + 1024 * 4,
            rd64(&bb, 2047 * 8) => base + 2047 * 4,
            rd64(&bb, 2048 * 8) => 0,
            rd32(&pp, 0) => base as u32,
            rd32(&pp, 512 * 4 * 4) => (base + 512 * 4) as u32,
            rd32(&pp, 1024 * 4 * 4) => (base + 1024 * 4) as u32,
            rd32(&pp, 8191 * 4) => (base + 8191) as u32
        );
    }

    #[test]
    fn test_classic_share_same_vm_long_compute_rotation() {
        use kernel::dma_fence::{Fence, RawDmaFence};

        let now = 1_000_000u64;
        let a = fw::ClassicTurn { queue: 1, prio: 2 };
        let long = fw::ClassicWaitKind::LongCompute { rt: false };
        for prio in [1, 2] {
            let b = fw::ClassicTurn { queue: 2, prio };
            let mut tr = ok!(fw::ClassicEngineTrack::new());
            tr.set_sep_long_for_test(true);
            tr.note_contention(now);
            let slot = stamp_slot!(a.queue);
            let (c1, _) = ok!(slot.push(true));
            let (c2, _) = ok!(slot.push(true));
            ok!(tr.note_compute_for_test(1, c1, false));
            ok!(tr.note_compute_for_test(1, c2.clone(), false));

            let gate_b = ok!(tr.register_waiter(b, 1, long, None, now));
            assert!(!tr.compute_yields_to_waiter(a, 1, true, now + fw::CLASSIC_SHARE_WINDOW_NS));
            let mut wakes: [Option<Fence>; 2] = [None, None];
            assert_eq!(tr.take_next_wakes(now, &mut wakes).0, 0);

            // C1 frees a slot, but B cannot wake until A drains C2.
            assert_eq!(slot.retire_hardirq(1, 1), 1);
            assert_eq!(tr.take_next_wakes(now, &mut wakes).0, 0);
            let peer = tr.compute_yields_to_waiter(a, 1, true, now);
            assert!(peer);
            assert_eq!(tr.compute_yields_to_waiter(a, 1, false, now), prio < a.prio);
            assert!(!tr.compute_yields_to_waiter(a, 1, false, now + fw::CLASSIC_SHARE_WINDOW_NS));
            let drain = ok!(tr.compute_share_blocker(1, peer, true, 0, now));
            assert_eq!(ok!(drain).raw(), c2.raw());

            // A retries before the wake and must queue behind B even at equal priority.
            assert_eq!(slot.retire_hardirq(2, 2), 1);
            assert!(tr.compute_share_blocker(1, true, true, 0, now).is_none());
            assert!(tr.compute_yields_to_waiter(a, 1, true, now));
            let gate_a = ok!(tr.register_waiter(a, 1, long, None, now));
            assert_eq!(tr.take_next_wakes(now, &mut wakes).0, 1);
            ok!(wakes[0].as_ref()).signal();
            assert!(shim::fence_is_signaled(gate_b.raw()));
            assert!(!shim::fence_is_signaled(gate_a.raw()));
        }
    }

    #[test]
    fn test_classic_share_same_vm_short_to_long_rotation() {
        use kernel::dma_fence::{Fence, RawDmaFence};

        let now = 1_000_000u64;
        let short = fw::ClassicWaitKind::Compute { rt: false };
        let long = fw::ClassicWaitKind::LongCompute { rt: false };

        // Higher-priority same-VM long waiter yields immediately; equal-priority (including
        // top priority 0) and lower-priority long waiters yield once aged by CLASSIC_AGE_TURNS,
        // then drain the 2-flight short pipeline in 2 retirements.
        for (a_prio, b_prio, age_turns) in [
            (2u8, 1u8, 0u64),
            (2, 2, fw::CLASSIC_AGE_TURNS),
            (0, 0, fw::CLASSIC_AGE_TURNS),
            (2, 3, fw::CLASSIC_AGE_TURNS),
        ] {
            let a = fw::ClassicTurn { queue: 1, prio: a_prio };
            let b = fw::ClassicTurn { queue: 2, prio: b_prio };
            let mut tr = ok!(fw::ClassicEngineTrack::new());
            tr.set_sep_long_for_test(true);
            tr.note_contention(now);
            let slot = stamp_slot!(a.queue);
            let (c1, _) = ok!(slot.push(true));
            let (c2, _) = ok!(slot.push(true));
            ok!(tr.note_compute_for_test(1, c1, false));
            ok!(tr.note_compute_for_test(1, c2.clone(), false));

            let gate_b = ok!(tr.register_waiter(b, 1, long, None, now));
            assert!(!tr.compute_yields_to_waiter(a, 1, false, now + fw::CLASSIC_SHARE_WINDOW_NS));
            let mut wakes: [Option<Fence>; 2] = [None, None];
            assert_eq!(tr.take_next_wakes(now, &mut wakes).0, 0);

            if age_turns > 0 {
                assert!(!tr.compute_yields_to_waiter(a, 1, false, now));
                tr.advance_pub_turn_for_test(age_turns - 1);
                assert!(!tr.compute_yields_to_waiter(a, 1, false, now));
                tr.advance_pub_turn_for_test(1);
            }

            // C1 retires: contended short stream must drain C2 instead of refilling.
            assert_eq!(slot.retire_hardirq(1, 1), 1);
            assert_eq!(tr.take_next_wakes(now, &mut wakes).0, 0);
            let peer = tr.compute_yields_to_waiter(a, 1, false, now);
            assert!(peer);
            assert!(!tr.compute_yields_to_waiter(a, 1, false, now + fw::CLASSIC_SHARE_WINDOW_NS));
            let drain = ok!(tr.compute_share_blocker(1, peer, false, 0, now));
            assert_eq!(ok!(drain).raw(), c2.raw());

            // C2 retires (2 retirements total): short stream yields and B wakes.
            assert_eq!(slot.retire_hardirq(2, 2), 1);
            assert!(tr.compute_share_blocker(1, true, false, 0, now).is_none());
            assert!(tr.compute_yields_to_waiter(a, 1, false, now));
            let gate_a = ok!(tr.register_waiter(a, 1, short, None, now));
            assert_eq!(tr.take_next_wakes(now, &mut wakes).0, 1);
            ok!(wakes[0].as_ref()).signal();
            assert!(shim::fence_is_signaled(gate_b.raw()));
            assert!(!shim::fence_is_signaled(gate_a.raw()));
        }
    }

    #[test]
    fn test_classic_share_publish_and_rt() {
        use kernel::dma_fence::RawDmaFence;

        let mut tr = ok!(fw::ClassicEngineTrack::new());
        let now = 1_000_000u64;
        tr.note_contention(now);
        ok!(tr.claim_compute(1, false, false));
        assert!(tr.compute_share_blocker(1, false, false, 0, now).is_none());
        assert!(matches!(tr.compute_share_blocker(1, true, false, 0, now), Some(None)));
        ok!(tr.claim_compute(1, false, false));
        assert!(matches!(tr.compute_share_blocker(1, false, false, 0, now), Some(None)));
        assert!(tr.compute_share_blocker(2, false, false, 0, now).is_none());

        // RT cannot stack even when a claim reuses the same pipe.
        let slot = stamp_slot!(2);
        let (rt, _) = ok!(slot.push(true));
        let pipe = shim::fence_context_seqno(rt.raw()).0;
        ok!(tr.note_compute_for_test(2, rt.clone(), true));
        assert!(tr.compute_share_blocker(2, false, false, 0, now).is_none());
        let local = ok!(tr.compute_local_blocker(2, pipe, true, 1, now));
        eqs!(ok!(local).raw() => rt.raw());
        eqs!(slot.retire_hardirq(1, 1) => 1);
        assert!(tr.compute_local_blocker(2, pipe, true, 1, now).is_none());
    }

    #[test]
    fn test_classic_multibank_fault_ambiguity() {
        let mk = |asid: u64| 1u64 | (asid << 17);
        assert_eq!(fw::select_unambiguous_fault(&[(0, 0), (0, 0)]), (0, 0, false));
        assert_eq!(
            fw::select_unambiguous_fault(&[(0, 0), (mk(5), 0x1000)]),
            (mk(5), 0x1000, false),
        );
        assert_eq!(
            fw::select_unambiguous_fault(&[(mk(5), 0x1000), (mk(5), 0x2000)]),
            (mk(5), 0x1000, false),
        );
        assert_eq!(
            fw::select_unambiguous_fault(&[(mk(5), 0x1000), (mk(7), 0x2000)]),
            (0, 0, true),
        );
    }

    #[test]
    fn test_vm_bind_break_before_make_clear_count() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let va = 0x2000_0000u64;
        let page = chip::PAGE_SIZE as u64;
        let prot = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        ok!(pt.prepare(va, 2 * page));
        assert_eq!(pt.clear_range(va, 2 * page), 0);
        pt.write_user(va, 2 * page, prot, |i| 0x8_0000_0000 + (i as u64) * page);
        assert_eq!(pt.clear_range(va, 2 * page), 2);
        assert_eq!(pt.clear_range(va, 2 * page), 0);
        pt.write_user(va, 2 * page, prot, |i| 0x9_0000_0000 + (i as u64) * page);
        assert_eq!(pt.clear_range(va, 2 * page), 2);
    }

    #[test]
    fn test_fault_bank_inventory_and_persistent_kill_ack() {
        assert_eq!(ok!(chip::lookup_by_id(0x8132)).fault_banks, 8);
        assert_eq!(ok!(chip::lookup_by_id(0x6030)).fault_banks, 2);
        assert_eq!(ok!(chip::lookup_by_id(0x8140)).fault_banks, 0);
        for spec in chip::CHIPS.iter().filter(|s| s.is_m5_family()) {
            assert_eq!(spec.fault_banks, 0);
        }
        let acked = core::sync::atomic::AtomicBool::new(false);
        assert!(!queue::persist_kill_ack(&acked, 0x42, |_| false));
        assert!(queue::persist_kill_ack(&acked, 0x42, |c| c == 0x42));
        assert!(queue::persist_kill_ack(&acked, 0x42, |_| false));
        assert!(!queue::persist_kill_ack(&acked, 0, |_| true));
    }

    #[test]
    fn test_classic_query_access_ts_barrier() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{compute_needs_ts_barrier, ts_barrier, TsBarrier};
        let no_qa = uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS;
        checks!(
            compute_needs_ts_barrier(true, 0),
            !compute_needs_ts_barrier(true, no_qa),
            !compute_needs_ts_barrier(false, 0),
        );
        /* Exercise Classic attach_timestamps() -> host_timestamps_writer() -> ts_barrier(). */
        let slot = stamp_slot!(51);
        let (f_ts, s_ts) = ok!(slot.push(false));
        let ts = ok!(fence::TsDropNode::new(KVec::new()));
        checks!(slot.attach_timestamps(s_ts, Some(ts)).is_none());
        let (f_plain, _) = ok!(slot.push(false));
        let writer = slot.host_timestamps_writer();
        checks!(
            writer.as_ref().is_some_and(|w| w.raw() == f_ts.raw()),
            matches!(
                ts_barrier(true, core::slice::from_ref(&writer)),
                TsBarrier::Wait(x) if x.raw() == f_ts.raw()
            ),
            matches!(ts_barrier(false, core::slice::from_ref(&writer)), TsBarrier::Pass),
        );
        eqs!(slot.retire_hardirq(s_ts, 0) => 1);
        checks!(
            slot.host_timestamps_writer().is_none(),
            slot.latest_pending().as_ref().is_some_and(|f| f.raw() == f_plain.raw()),
            matches!(ts_barrier(true, &[None]), TsBarrier::Clear),
        );
        slot.abort_all(ECANCELED);
    }

    #[test]
    fn test_tier3_query_access_ts_barrier() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{tier3_compute_ts_barrier, ForeignTsWriters};
        let no_qa = uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS;
        let (comp_slot, rend_slot, foreign_slot) =
            (stamp_slot!(52), stamp_slot!(53), stamp_slot!(54));
        let (f_comp, s_comp) = ok!(comp_slot.push(true));
        let (f_rend, s_rend) = ok!(rend_slot.push(true));
        let (f_for, s_for) = ok!(foreign_slot.push(true));
        fence::export_source(&f_for, make_fw_src(54, 0x500, false, 7, 1, true));
        let mut rend_ts = Some(f_rend.clone());
        let mut comp_ts = Some(f_comp.clone());
        let mut foreign = ForeignTsWriters::new();
        let ext = [Some(f_for.clone()), None];
        checks!(foreign.can_record_fences(&ext));
        foreign.record_fences(&ext);

        /* NO_QUERY_ACCESS compute bypasses all host-TS barriers. */
        checks!(
            tier3_compute_ts_barrier(no_qa, 1, 1, &mut rend_ts, &mut comp_ts, &mut foreign)
                .is_none()
        );

        /* Query-access compute waits on prior render TS, then prior compute TS, then foreign TS. */
        checks!(
            tier3_compute_ts_barrier(0, 1, 1, &mut rend_ts, &mut comp_ts, &mut foreign)
                .as_ref().is_some_and(|f| f.raw() == f_rend.raw()),
            tier3_compute_ts_barrier(0, 0, 1, &mut rend_ts, &mut comp_ts, &mut foreign)
                .as_ref().is_some_and(|f| f.raw() == f_comp.raw()),
            tier3_compute_ts_barrier(0, 0, 0, &mut rend_ts, &mut comp_ts, &mut foreign)
                .as_ref().is_some_and(|f| f.raw() == f_for.raw()),
        );

        /* Retiring render clears rend_ts and advances barrier to comp_ts. */
        eqs!(rend_slot.retire_hardirq(s_rend, 0) => 1);
        checks!(
            tier3_compute_ts_barrier(0, 1, 1, &mut rend_ts, &mut comp_ts, &mut foreign)
                .as_ref().is_some_and(|f| f.raw() == f_comp.raw()),
            rend_ts.is_none(),
        );

        /* Retiring compute clears comp_ts and advances barrier to foreign TS. */
        eqs!(comp_slot.retire_hardirq(s_comp, 0) => 1);
        checks!(
            tier3_compute_ts_barrier(0, 1, 1, &mut rend_ts, &mut comp_ts, &mut foreign)
                .as_ref().is_some_and(|f| f.raw() == f_for.raw()),
            comp_ts.is_none(),
        );

        /* Retiring foreign TS clears the barrier completely. */
        eqs!(foreign_slot.retire_hardirq(s_for, 0) => 1);
        checks!(
            tier3_compute_ts_barrier(0, 1, 1, &mut rend_ts, &mut comp_ts, &mut foreign).is_none(),
            foreign.first_pending().is_none(),
        );
    }

    #[test]
    fn test_t8142_g17g_j813_j704() {
        let j813 = ok!(chip::select_t8142_for_opp_count(13));
        let j704 = ok!(chip::select_t8142_for_opp_count(14));
        for unsupported in [0, 1, 12, 15, 16] {
            assert!(chip::select_t8142_for_opp_count(unsupported).is_none());
        }
        let by_id = ok!(chip::lookup_by_id(0x8142));
        checks!(
            core::ptr::eq(by_id, j813),
            j813.is_m5_family(), j704.is_m5_family(),
            j813.is_j813_forms(), j704.is_j813_forms(),
            !j813.has_sksm_gtp_slices(), !j704.has_sksm_gtp_slices(),
            j813.firmware_cross_waits(), j813.firmware_render_cross_waits(),
            j704.firmware_cross_waits(), j704.firmware_render_cross_waits(),
            !ok!(chip::lookup_by_id(0x6050)).is_j813_forms(),
            !ok!(chip::lookup_by_id(0x8140)).is_j813_forms(),
            core::ptr::eq(ok!(j813.m5), &chip::M5_J813),
            core::ptr::eq(ok!(j704.m5), &chip::M5_J704),
        );
        eqs!(
            (j813.chip_id, j813.gpu_variant, j813.max_power_budget, j813.aon_ptd_records.len())
                => (0x8142, 'G' as u32, 24_240, 1),
            (j704.chip_id, j704.gpu_variant, j704.max_power_budget, j704.aon_ptd_records.len())
                => (0x8142, 'G' as u32, 38_110, 4),
            (j813.render_pairs(), j813.compute_channels()) => (1, 1),
            chip::m5_operand(1) => chip::M5Operand { bank: 0xf000, tail: 0x1f000, size: 0x20000 },
            abi::root_version_word(j813, &abi::PROFILE_HAL300_27_0) => abi::ROOT_VER_COMMON26_27_0,
            abi::root_version_word(j704, &abi::PROFILE_HAL300_27_2) => abi::ROOT_VER_COMMON26_27_2,
            abi::root_version_word(ok!(chip::lookup_by_id(0x6050)), &abi::PROFILE_HAL300_27_0)
                => abi::ROOT_VER_HAL300_27_0,
            abi::root_version_word(ok!(chip::lookup_by_id(0x8140)), &abi::PROFILE_HAL300_27_0)
                => abi::ROOT_VER_HAL200_26_6,
        );

        /* Pool geometry (2 MiB blocks, 0x8_0000 dir entries, 0x40 freelist stride) & 1x10 policy. */
        for b in [&chip::M5_J813, &chip::M5_J704] {
            eqs!(b.block_bytes() => 0x20_0000, b.dir_entries() => 0x8_0000);
            let geo = ok!(resources::PoolGeometry::g17s(b, 8));
            let lay = queue::SksmPoolLayout::m5_with_blocks(b, false, 0x70_0410_0000, 8);
            eqs!(lay.total => ok!(geo.backing_bytes()), lay.blocks => 8, lay.blk_bytes => 0x20_0000);
            checks!(resources::M5Policy::new(b, &[0x3ff], 10).is_ok());
        }
        let mut fl = [0u8; 0x100];
        cmd::encode_sksm_freelist_j813(
            &mut fl, 1, 0x10_0200_0000, 0x10_0210_0000, 0x10_0220_0000, 8, 0x8_0000, 0x20_0000,
            false,
        );
        check_words!(rd32, &fl;
            0x00 => 3, 0x08 => 1, 0x10 => 1, 0x1c => 0x8_0000, 0x24 => 0x1000, 0x2c => 0x1000,
            0x48 => 64, 0x54 => 0, 0x5c => 1, 0x60 => 1,
        );
        check_words!(rd64, &fl;
            0x14 => 0x10_0200_0000, 0x30 => 0x10_0210_0000, 0x4c => 0x10_0220_0000,
        );
        cmd::encode_sksm_freelist_j813(
            &mut fl, 2, 0x10_0200_0000, 0x10_0210_0000, 0x10_0220_0000, 8, 0x8_0000, 0x20_0000,
            true,
        );
        check_words!(rd32, &fl; 0x00 => 1, 0x08 => 2, 0x5c => 0, 0x60 => 2);

        /* Loader OPP validation: 13 rows on J813 (12 active), 14 rows on J704 (13 active). */
        let j813_tbl = ok!(chip::M5_J813.perf_states);
        let (mut hz13, mut core13, mut sram13) = (
            [0u64; 13], [[0u32; chip::M5_PERF_TABLES]; 13], [[0u32; chip::M5_PERF_TABLES]; 13],
        );
        for i in 0..13 {
            hz13[i] = u64::from(j813_tbl[i].0) * 1_000_000;
            core13[i][0] = j813_tbl[i].1[0] * 1000;
            sram13[i][0] = j813_tbl[i].2[0] * 1000;
        }
        core13[5][0] += 5_000;
        let cells13 = [1u32; 13];
        eqs!(
            ok!(m5_board_rows(&chip::M5_J813, 0, &hz13, &core13, &sram13, &cells13, None)).loader
                => Ok(1),
            ok!(m5_board_rows(&chip::M5_J704, 0, &hz13, &core13, &sram13, &cells13, None)).loader
                => Err(chip::LoaderOppError::Shape),
        );

        /* Common26 initdata bundle (27.0 & 27.2) on both J813 and J704. */
        let (bva, pva, ra_va, ks_va) = (
            0xffff_fc20_0020_0000u64, 0xffff_fc20_0030_0000u64,
            0xffff_fc20_0010_0000u64, 0xffff_fc20_0050_0000u64,
        );
        use core::ptr::null_mut as nul;
        let opp = chip::OppTable::load(nul(), false, 720);
        let mk = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va, size: v.len(),
        };
        let empty = initdata::FwBuf::empty;
        let va = |gpu_va| initdata::FwBuf { gpu_va, ..empty() };
        let run_bundle = |spec: &'static chip::ChipSpec, prof: &'static abi::AbiProfile| {
            let topo = chip::Topology::discover(spec, nul(), 0, false);
            let (mut root, mut reg_a, mut bundle, mut priv_c, mut policy) = (
                wire_buf(0xc000), wire_buf(0x4000), wire_buf(0x34000),
                wire_buf(0x180000), wire_buf(0x4000),
            );
            let mut data = initdata::InitData {
                profile: prof, root: mk(&mut root, 0xffff_fc20_0000_0000),
                region_a: mk(&mut reg_a, ra_va), fwctl: va(0xffff_fc20_0011_8000),
                log_buf: empty(), bundle: mk(&mut bundle, bva), priv_cluster: mk(&mut priv_c, pva),
                hwdata_b: empty(), policy: mk(&mut policy, 0xffff_fc20_0012_0000),
                qos: va(0xffff_fc20_0051_0000), zero_page: va(0xffff_fc20_0052_0000),
                pb_desc: empty(), page_pool_desc: empty(), comp_ring0: va(0xffff_fc20_0060_0000),
                comp_ring1: empty(), lower_uma: va(ks_va), lower_param: empty(),
                pri_ctrl_state: nul(), sec_ctrl_state: nul(), pri_devctl_ring: nul(),
                sec_devctl_ring: nul(), event_state: nul(), event_ring: nul(),
                sec_event_state: nul(), sec_event_ring: nul(), work_states: [nul(); 12],
                work_rings: [nul(); 12], ready_ctrl_word: nul(), pri_devctl_prod: 0,
            };
            initdata::populate_sksm_bundle(spec, &topo, None, &opp, &mut data);
            (root, bundle, priv_c, policy, reg_a)
        };
        let (r0, b0, p0, c0, a0) = run_bundle(j813, &abi::PROFILE_HAL300_27_0);
        check_words!(rd64, &r0;
            0x00 => abi::ROOT_VER_COMMON26_27_0,
            0x18 => bva + 0x1f4c0, 0xa8 => pva + 0x00f180,
            0x8018 => bva + 0x23980, 0x80a8 => pva + 0x0c3440,
            0x80b8 => pva + 0x00ea80, 0x80c0 => pva + 0x177740,
        );
        check_words!(rd32, &b0;
            0x2684 => 8, 0x26a8 => 0x18_0000, 0x2714 => 0x96, 0x2728 => 1, 0x2730 => 256,
            0x5380 + 0x64e0 => j813.aon_ptd_records[0][0],
        );
        check_words!(rd64, &b0;
            0x2734 => 0x72_0184_8000,
            0x27d4 => ks_va,
            0x5380 + 0x3d30 => pva + 0x1777c0,
            0x5380 + 0x64d8 => ra_va + 0x2000,
        );
        check_words!(rd32, &p0; 0x00ea80 + 0x6c4 => 1);
        check_words!(rd32, &c0; 0x038 => 1, 0x9b0 => 0x200, 0x9dc => 50, 0xe0c => 250);
        check_words!(rd32, &a0; 0x2000 => j813.aon_ptd_records[0][0]);

        let (r2, b2, p2, c2, a2) = run_bundle(j704, &abi::PROFILE_HAL300_27_2);
        check_words!(rd64, &r2; 0x00 => abi::ROOT_VER_COMMON26_27_2);
        check_words!(rd32, &b2;
            0x5380 + 0x2f28 => 5000, 0x5380 + 0x22b0 => 0x44a2_8000, 0x5380 + 0x22b4 => 1620,
            0x5380 + 0x64f8 => j704.aon_ptd_records[0][0],
        );
        check_words!(rd64, &b2;
            0x5380 + 0x3d30 => 0, 0x5380 + 0x3d48 => pva + 0x1777c0,
            0x5380 + 0x64d8 => 0, 0x5380 + 0x64f0 => ra_va + 0x2000,
        );
        check_words!(rd32, &p2; 0x00ea80 + 0x5b8 => 5000, 0x00ea80 + 0x6cc => 1);
        check_words!(rd32, &c2;
            0x088 => 38_110, 0x08c => 1300, 0x090 => 1300, 0x09c => 1300,
            0x9dc => 50, 0xe0c => 250,
        );
        check_words!(rd32, &a2; 0x2000 => j704.aon_ptd_records[0][0]);

        /* J813 compute descriptor + kick entry. */
        let mut cd = kbuf!(0x1000);
        let cargs = cmd::SksmComputeArgs {
            num_clusters: 1, kick_count: 3, j813: true,
            resource_control: 0x0104_054b, ..compute_args()
        };
        cmd::encode_sksm_compute_m5(&mut cd, &cargs);
        let reg_val = |d: &[u8], reg: u32| {
            (0..rd32(d, 0x748) as usize).map(|i| 0x40 + i * 12)
                .find(|&o| rd32(d, o) == reg).map(|o| rd64(d, o + 4))
        };
        let (pre, op) = (cargs.preempt_gva, cargs.operand_gva);
        for (r, v) in [
            (0x1a4d0, pre + 0x1480), (0x1a458, 0x14c0_8a60), (0x1a540, 0x0000_0001_0000_0001),
            (0x0a5c9, op + 0xf000), (0x140a8, op + 0x1f000), (0x0d4a1, 0x0104_054b),
        ] { eqs!(reg_val(&cd, r) => Some(v)); }
        check_words!(rd64, &cd;
            0x004 => 4, 0xfb2 => cargs.free_list_control_va,
            0xfcb => cargs.usage_fw_va, 0xfd3 => 0x0400_0000_0000_0002,
        );
        check_words!(rd32, &cd; 0xf70 => 3, 0xf20 => 1);
        eqs!(cd[0xfbd] => 0x55, cd[0xfbe] => 0x01, cd[0xfc5] => 0x85);
        let mut ke = [0u8; 0x200];
        cmd::encode_sksm_kick_entry_for(
            &mut ke, 32, 2, 9, 8, true, &[], 0xffff_fc20_0010_0000, 0x70_0404_0000,
            0xffff_fc20_0020_0000, 32, 6, true, false, true, false, false, false,
        );
        check_words!(rd64, &ke; 0x130 => 1u64 << 6, 0x180 => 1);

        /* J813 render descriptor (TA 0x1748/0x1740, no GTP/0x160a8, common26 +6 tail) & template. */
        let rpkt = uapi::drm_aurora_pkt_render {
            width_px: 1280, height_px: 720, layers: 1, samples: 1,
            utile_width_px: 32, utile_height_px: 32, sample_size_bytes: 16,
            vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
            ..Default::default()
        };
        let (mut ta, mut fs) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        let rargs = cmd::SksmRenderArgs {
            num_clusters: 1, j813: true, fs_aux_control: 3, ..render_args(&rpkt)
        };
        cmd::encode_sksm_render_m5(&mut ta, &mut fs, &rargs);
        let ta_regs = descriptor_regs(&ta, 0x60, rd32(&ta, 0x768) as usize);
        let fs_regs = descriptor_regs(&fs, 0xa0, rd32(&fs, 0x7a8) as usize);
        checks!(
            ta_regs.first() == Some(&(0x1748, 1)),
            ta_regs.iter().any(|&(r, v)| r == 0x1740 && v == 1),
            ta_regs.iter().all(|&(r, _)| r != 0x1c041 && r != 0x1c890),
            fs_regs.iter().all(|&(r, _)| r != 0x160a8),
            fs_regs.iter().all(|&(r, v)| r != 0x0a741 || v == 0),
            ta[0x92e..0x934] == [0; 6],
            fs[0x21c8..0x21ce] == [0; 6],
        );
        check_words!(rd64, &ta; 0x934 => rargs.fl_ctrl_va, 0x945 => rargs.ta_usage_fw_va);
        check_words!(rd64, &fs; 0x21ce => rargs.fl_ctrl_va, 0x21df => rargs.fs_usage_fw_va);
        let mut tpl = ok!(template::TemplateSlot::new());
        let (mut ta_t, mut fs_t) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        let _ = template::encode(
            ok!(ta_t.as_mut_slice().try_into()), ok!(fs_t.as_mut_slice().try_into()), 0, &rargs,
            &mut tpl,
        );
        let rargs2 = cmd::SksmRenderArgs {
            ordinal: 1, ta_kick_ts: 0x101, fs_kick_ts: 0x101, stamp_val: 0x101, ..rargs
        };
        let (mut ta_f2, mut fs_f2) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        cmd::encode_sksm_render_m5(&mut ta_f2, &mut fs_f2, &rargs2);
        let (mut ta_t2, mut fs_t2) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        let (_, path) = template::encode(
            ok!(ta_t2.as_mut_slice().try_into()), ok!(fs_t2.as_mut_slice().try_into()), 1, &rargs2,
            &mut tpl,
        );
        eqs!(path => template::Path::Verified);
        checks!(ta_t2[..] == ta_f2[..], fs_t2[..] == fs_f2[..]);

        /* /chosen/asahi,os-fw-version fallback parsing + HAL300 profile mapping. */
        eqs!(
            crate::fw_compat::parse_os_fw_version(b"27.2") => Some([27, 2, 0]),
            crate::fw_compat::parse_os_fw_version(b"27.2\0trailing") => Some([27, 2, 0]),
            crate::fw_compat::parse_os_fw_version(b"27.0") => Some([27, 0, 0]),
            crate::fw_compat::parse_os_fw_version(b"27.3.1") => Some([27, 3, 1]),
            crate::fw_compat::parse_os_fw_version(b"26.6.2\0") => Some([26, 6, 2]),
            crate::fw_compat::parse_os_fw_version(b"") => None,
            crate::fw_compat::parse_os_fw_version(b"\0") => None,
            crate::fw_compat::parse_os_fw_version(b"27") => None,
            crate::fw_compat::parse_os_fw_version(b"27.") => None,
            crate::fw_compat::parse_os_fw_version(b".2") => None,
            crate::fw_compat::parse_os_fw_version(b"27..2") => None,
            crate::fw_compat::parse_os_fw_version(b"27.2.0.1") => None,
            crate::fw_compat::parse_os_fw_version(b"27.2a") => None,
            crate::fw_compat::parse_os_fw_version(b"12345.0") => None,
            crate::fw_compat::parse_os_fw_version(b"0.0") => None,
            crate::fw_compat::parse_os_fw_version(b"0.0.0\0") => None,
        );
        eqs!(
            abi::hal300_profile_for_version([27, 0, 0]).abi_id => abi::FwAbiId::V27_0,
            abi::hal300_profile_for_version([27, 1, 0]).abi_id => abi::FwAbiId::V27_0,
            abi::hal300_profile_for_version([27, 2, 0]).abi_id => abi::FwAbiId::V27_2,
            abi::hal300_profile_for_version([27, 3, 0]).abi_id => abi::FwAbiId::V27_3,
            abi::hal300_profile_for_version([28, 0, 0]).abi_id => abi::FwAbiId::V27_3,
        );

        /* T8142 defers EP_FIRMWARE/EP_DOORBELL start until after EP_CRASHLOG buffer publication. */
        checks!(
            fw::sksm_j813_defer_eps(j813),
            fw::sksm_j813_defer_eps(j704),
            !fw::sksm_j813_defer_eps(ok!(chip::lookup_by_id(0x6050))),
            !fw::sksm_j813_defer_eps(ok!(chip::lookup_by_id(0x8140))),
        );

        /* T8142/J813 renders share the M5 work ring, ring pipe 0, and omit steady config reloads. */
        checks!(
            queue::sksm_render_uses_shared_work_ring(true),
            !queue::sksm_render_uses_shared_work_ring(false),
            queue::sksm_render_cfg_identity_update(true, false),
            queue::sksm_render_cfg_identity_update(false, true),
            !queue::sksm_render_cfg_identity_update(false, false),
        );
        eqs!(
            queue::sksm_render_doorbell_dm(true, true) => 0,
            queue::sksm_render_doorbell_dm(true, false) => 2,
            queue::sksm_render_doorbell_dm(false, false) => 0,
        );
        let mut cfg_first = [0u8; 0xc0];
        cmd::encode_sksm_queue_config(
            &mut cfg_first, 0x70_0400_0000, 0xffff_fc20_0001_0000, 32, true, 0, 1, 0, 2,
            0xffff_fc20_0002_0000, 1, 0, 0xffff_fc20_0003_0000, 0, true, 1234, 0, u64::MAX,
            u32::MAX, u32::MAX, Some(0x01_0000_0000_0042), true,
        );
        let mut cfg_steady = [0u8; 0xc0];
        cmd::encode_sksm_queue_config(
            &mut cfg_steady, 0x70_0400_0000, 0xffff_fc20_0001_0000, 32, false, 0, 1, 0, 2,
            0xffff_fc20_0002_0000, 1, 0, 0xffff_fc20_0003_0000, 0, false, 1234, 0, u64::MAX,
            u32::MAX, u32::MAX, None, false,
        );
        check_words!(rd16, &cfg_first; 0x1a => 1, 0x62 => 1);
        check_words!(rd32, &cfg_first; 0x26 => 1, 0x52 => 1);
        check_words!(rd64, &cfg_first; 0x2a => 0x01_0000_0000_0042);
        check_words!(rd16, &cfg_steady; 0x1a => 0, 0x62 => 0);
        check_words!(rd32, &cfg_steady; 0x26 => 0, 0x52 => 0);
        check_words!(rd64, &cfg_steady; 0x2a => 0);
    }

    #[test]
    fn test_unknown_firmware_is_refused() {
        use abi::FwAbiId::{V26_6_2, V27_0, V27_2, V27_3};

        /* What the boot loader writes for a release without a layout is not a version. */
        eqs!(
            crate::fw_compat::parse_os_fw_version(b"unknown\0") => None,
            crate::fw_compat::parse_os_fw_version(b"27.3 beta\0") => None,
        );
        /* Chip, parsed release, whether anything was reported, and the layout (None: refused). */
        for (id, ver, reported, want) in [
            /* Unknown, or a beta that is only named in text. */
            (0x6050, None, true, None),
            (0x8140, None, true, None),
            (0x8142, None, true, None),
            /* The 27.3 beta by number: runs on T6050 with the 27.2 layout. */
            (0x6050, Some([27, 2, 98]), true, Some(V27_2)),
            /* 27.3 has a layout on T6050 only. */
            (0x6050, Some([27, 3, 0]), true, Some(V27_3)),
            (0x8140, Some([27, 3, 0]), true, None),
            (0x8142, Some([27, 3, 0]), true, None),
            /* The releases in use. */
            (0x6050, Some([27, 0, 0]), true, Some(V27_0)),
            (0x6050, Some([27, 2, 0]), true, Some(V27_2)),
            (0x6050, Some([27, 2, 1]), true, Some(V27_2)),
            (0x8140, Some([26, 6, 2]), true, Some(V26_6_2)),
            (0x8140, Some([27, 0, 0]), true, Some(V26_6_2)),
            (0x8140, Some([27, 1, 0]), true, Some(V26_6_2)),
            (0x8140, Some([27, 2, 0]), true, Some(V27_2)),
            (0x8142, Some([27, 0, 0]), true, Some(V27_0)),
            (0x8142, Some([27, 2, 0]), true, Some(V27_2)),
            /* No version property at all keeps the default. */
            (0x6050, None, false, Some(V27_0)),
            (0x8140, None, false, Some(V26_6_2)),
            (0x8142, None, false, Some(V27_0)),
            /* Fixed layouts and T8152 do not depend on it. */
            (0x8132, None, true, Some(V27_2)),
            (0x6041, None, true, Some(V27_2)),
            (0x8152, None, true, Some(V27_2)),
        ] {
            let got = abi::select_firmware(ok!(chip::lookup_by_id(id)), ver, reported);
            eqs!(got.map(|(_, prof)| prof.abi_id) => want);
        }
    }

    #[test]
    fn test_sksm_gating_tables_and_tally() {
        let j813 = ok!(chip::select_t8142_for_opp_count(13));
        let j704 = ok!(chip::select_t8142_for_opp_count(14));
        let t6050_pro = ok!(chip::select_t6050(0x0b03_1100, 0x0011_020a));
        let t6050_max = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
        let t6050_ultra = ok!(chip::select_t6050(0x0b06_1100, 0x0002_040a));
        let t8140 = ok!(chip::lookup_by_id(0x8140));
        let t6040 = ok!(chip::lookup_by_id(0x6040));
        let t6041 = ok!(chip::lookup_by_id(0x6041));

        /* SGX_G17_GATING_CTRL clear stage matches drm/asahi across all SKSM families. */
        eqs!(
            fw::sksm_gating_clear_stage(j813) => fw::SksmGatingClear::PostAsc,
            fw::sksm_gating_clear_stage(j704) => fw::SksmGatingClear::PostAsc,
            fw::sksm_gating_clear_stage(t6050_pro) => fw::SksmGatingClear::PostInit,
            fw::sksm_gating_clear_stage(t6050_max) => fw::SksmGatingClear::PostInit,
            fw::sksm_gating_clear_stage(t6050_ultra) => fw::SksmGatingClear::PostInit,
            fw::sksm_gating_clear_stage(t8140) => fw::SksmGatingClear::PostInit,
            fw::sksm_gating_clear_stage(t6040) => fw::SksmGatingClear::None,
            fw::sksm_gating_clear_stage(t6041) => fw::SksmGatingClear::None,
        );

        /* Region C power-assert tally offsets match drm/asahi across all SKSM families. */
        eqs!(
            fw::sksm_power_assert_tally_off_for(j813) => 0x0e75,
            fw::sksm_power_assert_tally_off_for(j704) => 0x0e75,
            fw::sksm_power_assert_tally_off_for(t6050_pro) => 0x1c99,
            fw::sksm_power_assert_tally_off_for(t6050_max) => 0x1c99,
            fw::sksm_power_assert_tally_off_for(t6050_ultra) => 0x1c99,
            fw::sksm_power_assert_tally_off_for(t8140) => 0x0e51,
            fw::sksm_power_assert_tally_off_for(t6040) => 0x0e55,
            fw::sksm_power_assert_tally_off_for(t6041) => 0x0e55,
        );

        /* Common26 status_config 16x16 tables populated on T8142 (27.0 & 27.2), zero on T6050. */
        use core::ptr::null_mut as nul;
        let opp = chip::OppTable::load(nul(), false, 720);
        let mk = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va, size: v.len(),
        };
        let empty = initdata::FwBuf::empty;
        let va = |gpu_va| initdata::FwBuf { gpu_va, ..empty() };
        let run_priv = |spec: &'static chip::ChipSpec, prof: &'static abi::AbiProfile| {
            let topo = chip::Topology::discover(spec, nul(), 0, false);
            let (mut root, mut reg_a, mut bundle, mut priv_c, mut policy) = (
                wire_buf(0xc000), wire_buf(0x4000), wire_buf(0x34000),
                wire_buf(0x180000), wire_buf(0x4000),
            );
            let mut data = initdata::InitData {
                profile: prof, root: mk(&mut root, 0xffff_fc20_0000_0000),
                region_a: mk(&mut reg_a, 0xffff_fc20_0010_0000), fwctl: va(0xffff_fc20_0011_8000),
                log_buf: empty(), bundle: mk(&mut bundle, 0xffff_fc20_0020_0000),
                priv_cluster: mk(&mut priv_c, 0xffff_fc20_0030_0000), hwdata_b: empty(),
                policy: mk(&mut policy, 0xffff_fc20_0012_0000), qos: va(0xffff_fc20_0051_0000),
                zero_page: va(0xffff_fc20_0052_0000), pb_desc: empty(), page_pool_desc: empty(),
                comp_ring0: va(0xffff_fc20_0060_0000), comp_ring1: empty(),
                lower_uma: va(0xffff_fc20_0050_0000), lower_param: empty(),
                pri_ctrl_state: nul(), sec_ctrl_state: nul(), pri_devctl_ring: nul(),
                sec_devctl_ring: nul(), event_state: nul(), event_ring: nul(),
                sec_event_state: nul(), sec_event_ring: nul(), work_states: [nul(); 12],
                work_rings: [nul(); 12], ready_ctrl_word: nul(), pri_devctl_prod: 0,
            };
            initdata::populate_sksm_bundle(spec, &topo, None, &opp, &mut data);
            priv_c
        };
        let sc_off = 0x00ea80usize;
        for (spec, prof) in [
            (j813, &abi::PROFILE_HAL300_27_0),
            (j813, &abi::PROFILE_HAL300_27_2),
            (j704, &abi::PROFILE_HAL300_27_2),
        ] {
            let p = run_priv(spec, prof);
            eqs!(rd32(&p, sc_off + 0x4e8) => 0x0001_0001);
            for row in 0..16usize {
                for col in 0..16usize {
                    let active = row != 0 && col != 0;
                    let exp16 = if active { (col * 0x1000 - 1) as u16 } else { 0 };
                    let exp8 = if active { (col * 0x10 - 1) as u8 } else { 0 };
                    eqs!(
                        rd16(&p, sc_off + 0x1e8 + 2 * (row * 16 + col)) => exp16,
                        p[sc_off + 0x3e8 + row * 16 + col] => exp8,
                    );
                }
            }
        }
        for (spec, prof) in [
            (t6050_pro, &abi::PROFILE_HAL300_27_0),
            (t6050_max, &abi::PROFILE_HAL300_27_2),
        ] {
            let p = run_priv(spec, prof);
            eqs!(rd32(&p, sc_off + 0x4e8) => 0);
            checks!(p[sc_off + 0x1e8..sc_off + 0x4e8].iter().all(|&b| b == 0));
        }
    }

    #[test]
    fn test_uat_reserved_region_oas_bounds() {
        let oas = 42u32;
        let lim = 1u64 << oas;
        checks!(
            /* Valid extents up to 1u64 << uat_oas (including 32/64 GiB+ RAM addresses). */
            uat::validate_reserved_region_oas(0x100_0000_0000, 0x4000, oas).is_ok(),
            uat::validate_reserved_region_oas(0x106_0000_0000, 0xbc000, oas).is_ok(),
            uat::validate_reserved_region_oas(0x110_0000_0000, 0x8000, oas).is_ok(),
            uat::validate_reserved_region_oas(lim - 0x4000, 0x4000, oas).is_ok(),
            /* Zero size, misaligned start, out-of-OAS end, overflow, and invalid OAS width. */
            uat::validate_reserved_region_oas(0x100_0000_0000, 0, oas).is_err(),
            uat::validate_reserved_region_oas(0x100_0000_1000, 0x4000, oas).is_err(),
            uat::validate_reserved_region_oas(lim - 0x4000, 0x8000, oas).is_err(),
            uat::validate_reserved_region_oas(lim, 0x4000, oas).is_err(),
            uat::validate_reserved_region_oas(u64::MAX - 0x3fff, 0x4000, oas).is_err(),
            uat::validate_reserved_region_oas(0x100_0000_0000, 0x4000, 64).is_err(),
            /* Touching/disjoint extents pass; overlapping extents fail. */
            uat::validate_reserved_extents(
                &[(0x106_0000_0000, 0x4000), (0x106_0000_4000, 0x8000), (lim - 0x4000, 0x4000)],
                oas,
            )
            .is_ok(),
            /* Identical duplicate phandle alias and full nested containment pass. */
            uat::validate_reserved_extents(
                &[(0x106_0000_0000, 0x8000), (0x106_0000_0000, 0x8000)],
                oas,
            )
            .is_ok(),
            /* Parent before child and children before parent (e.g. gfx/gfx1 in fw-data). */
            uat::validate_reserved_extents(
                &[(0x106_0000_0000, 0x8000), (0x106_0000_4000, 0x4000)],
                oas,
            )
            .is_ok(),
            uat::validate_reserved_extents(
                &[
                    (0x100_0245_8000, 0x000c_0000),
                    (0x100_0252_0000, 0x000b_4000),
                    (0x100_0245_8000, 0x0018_4000),
                ],
                oas,
            )
            .is_ok(),
            uat::validate_reserved_extents(
                &[
                    (0x100_0245_8000, 0x0018_4000),
                    (0x100_0245_8000, 0x000c_0000),
                    (0x100_0252_0000, 0x000b_4000),
                ],
                oas,
            )
            .is_ok(),
            /* Partial/straddling overlaps fail in both orders, even inside a parent. */
            uat::validate_reserved_extents(
                &[(0x106_0000_0000, 0x8000), (0x106_0000_4000, 0x8000)],
                oas,
            )
            .is_err(),
            uat::validate_reserved_extents(
                &[(0x106_0000_4000, 0x8000), (0x106_0000_0000, 0x8000)],
                oas,
            )
            .is_err(),
            uat::validate_reserved_extents(
                &[
                    (0x106_0000_0000, 0x1_0000),
                    (0x106_0000_0000, 0x8000),
                    (0x106_0000_4000, 0x8000),
                ],
                oas,
            )
            .is_err(),
            uat::validate_reserved_extents(&[(lim - 0x4000, 0x8000)], oas).is_err(),
        );
    }

    #[test]
    fn test_m5_gating_idle_action() {
        let freq = 24_000_000u64;
        let ms = |n: u64| n * (freq / 1000);
        eqs!(
            fw::m5_gating_idle_action(true, ms(100), ms(0), freq) => fw::M5GatingIdleAction::Rearm(16),
            fw::m5_gating_idle_action(false, ms(10), ms(0), freq) => fw::M5GatingIdleAction::Rearm(7),
            fw::m5_gating_idle_action(false, ms(15), ms(0), freq) => fw::M5GatingIdleAction::Rearm(2),
            fw::m5_gating_idle_action(false, ms(16), ms(0), freq) => fw::M5GatingIdleAction::Release,
            fw::m5_gating_idle_action(false, ms(50), ms(0), freq) => fw::M5GatingIdleAction::Release,
            fw::m5_gating_idle_action(false, ms(10).wrapping_sub(1), u64::MAX, freq) => fw::M5GatingIdleAction::Rearm(7),
            fw::m5_gating_idle_action(false, ms(16).wrapping_sub(1), u64::MAX, freq) => fw::M5GatingIdleAction::Release,
            fw::m5_gating_idle_action(false, 0, 0, 0) => fw::M5GatingIdleAction::Release,
        );
    }

    #[test]
    fn test_idle_fl_slot_state_machine() {
        use fw::{IdleFlClaim, IdleFlEntry, IdleFlSlot, IdleFlTable};
        let (j813, j704) = (
            ok!(chip::select_t8142_for_opp_count(13)),
            ok!(chip::select_t8142_for_opp_count(14)),
        );
        checks!(
            fw::sksm_idle_render_freelist_release(j813),
            fw::sksm_idle_render_freelist_release(j704),
            fw::sksm_idle_render_freelist_release(ok!(chip::lookup_by_id(0x8142))),
            !fw::sksm_idle_render_freelist_release(ok!(chip::lookup_by_id(0x6050))),
            !fw::sksm_idle_render_freelist_release(ok!(chip::lookup_by_id(0x8140))),
            fw::is_sksm_render_qid(0), fw::is_sksm_render_qid(1),
            fw::is_sksm_render_qid(31), !fw::is_sksm_render_qid(32),
            !fw::is_sksm_render_qid(63), fw::is_sksm_render_qid(64),
            fw::is_sksm_render_qid(95), !fw::is_sksm_render_qid(96),
        );

        let entry = |ta_qid, fs_qid, fl_gen, fl_slot, ta_prod, fs_prod| IdleFlEntry {
            ta_qid, fs_qid, fl_gen, fl_slot, ta_prod, fs_prod,
        };

        /* Armed -> Queued -> Cancelled in place before worker starts posting. */
        let mut tbl = IdleFlTable::new();
        let e0 = entry(0, 1, 7, 3, 6, 6);
        tbl.arm(0, entry(0, 1, 0, 3, 6, 6));
        eqs!(tbl.slot(0) => IdleFlSlot::Inactive);
        tbl.arm(0, e0);
        checks!(!tbl.has_pending(), tbl.queue_armed_if(|q| q == 1), tbl.has_pending());
        eqs!(
            tbl.slot(0) => IdleFlSlot::Queued(e0),
            tbl.claim_fast(0) => IdleFlClaim::StillActive,
            tbl.slot(0) => IdleFlSlot::Inactive,
            tbl.begin_next_queued() => None,
        );
        checks!(!tbl.has_pending());

        /* Armed -> Queued -> Posting -> Posted(seq) -> Claimed(Released(seq)). */
        let e2 = entry(4, 5, 9, 4, 12, 12);
        let e3 = entry(6, 7, 11, 6, 18, 18);
        tbl.arm(2, e2);
        tbl.arm(3, e3);
        /* Busy fs_qid=7 stays Armed while idle fs_qid=5 transitions to Queued. */
        checks!(tbl.queue_armed_if(|q| q != 7));
        eqs!(
            tbl.slot(2) => IdleFlSlot::Queued(e2),
            tbl.slot(3) => IdleFlSlot::Armed(e3),
            tbl.begin_next_queued() => Some((2, e2)),
            tbl.slot(2) => IdleFlSlot::Posting,
            tbl.claim_fast(2) => IdleFlClaim::WaitPosting,
        );
        checks!(tbl.has_pending());
        tbl.finish_posting(2, Some(42));
        checks!(!tbl.has_pending());
        eqs!(
            tbl.slot(2) => IdleFlSlot::Posted { posted_seq: 42 },
            tbl.claim_fast(2) => IdleFlClaim::Released(42),
            tbl.slot(2) => IdleFlSlot::Inactive,
            tbl.claim_fast(2) => IdleFlClaim::StillActive,
        );

        /* Error or unconsumed inner queues roll Posting back to Inactive. */
        checks!(tbl.queue_armed_if(|_| true));
        eqs!(tbl.begin_next_queued() => Some((3, e3)));
        tbl.finish_posting(3, None);
        eqs!(
            tbl.slot(3) => IdleFlSlot::Inactive,
            tbl.claim_fast(3) => IdleFlClaim::StillActive,
        );

        /* Armed slot cancelled directly by claim_fast without queueing. */
        let e4 = entry(8, 9, 13, 5, 24, 24);
        tbl.arm(4, e4);
        eqs!(
            tbl.claim_fast(4) => IdleFlClaim::StillActive,
            tbl.slot(4) => IdleFlSlot::Inactive,
        );

        /* clear_slot and clear_all reset slots cleanly. */
        tbl.arm(1, entry(2, 3, 2, 1, 3, 3));
        tbl.arm(5, entry(10, 11, 15, 7, 9, 9));
        tbl.clear_slot(1);
        eqs!(tbl.slot(1) => IdleFlSlot::Inactive);
        tbl.clear_all();
        eqs!(tbl.slot(5) => IdleFlSlot::Inactive);
    }

    #[test]
    fn test_t8152_g18g_spec_and_27_2_initdata() {
        let g18 = ok!(chip::lookup_by_id(0x8152));
        checks!(
            g18.is_hal400(), g18.is_m5_family(), g18.is_j813_forms(),
            g18.has_flag(chip::CHIP_F_PSD_POWER),
            g18.firmware_cross_waits(), g18.firmware_render_cross_waits(),
            fw::sksm_j813_defer_eps(g18),
            !fw::sksm_idle_render_freelist_release(g18),
            core::ptr::eq(ok!(g18.m5), &chip::M5_J873),
        );
        eqs!(
            (g18.chip_id, g18.gpu_variant, g18.hal_gen) => (0x8152, 0x47, 400),
            (g18.render_pairs(), g18.compute_channels()) => (1, 1),
            chip::M5_J873.operand.bank => 0x18400,
            chip::M5_J873.operand.tail => 0x31800,
            chip::M5_J873.operand.size => 0x34000,
            chip::J873_STATE_MHZ[1] => 502,
            chip::J873_STATE_MHZ[13] => 1735,
            abi::root_version_word(g18, &abi::PROFILE_HAL300_27_0) => abi::ROOT_VER_COMMON26_27_0,
            abi::root_version_word(g18, &abi::PROFILE_HAL300_27_2) => abi::ROOT_VER_COMMON26_27_2,
            fw::sksm_power_assert_tally_off_for(g18) => 0x0e75,
            fw::sksm_gating_clear_stage(g18) => fw::SksmGatingClear::None,
            abi::parse_g18g_firmware_profile(b"G18G-RTKit-3514.41.1.release\0")
                .map(|p| p.abi_id) => Some(abi::FwAbiId::V27_2),
            abi::parse_g18g_firmware_profile(b"G18G-RTKit-3514.0.15.release")
                .map(|p| p.abi_id) => Some(abi::FwAbiId::V27_0),
            abi::parse_g18g_firmware_profile(b"G18G-RTKit-9999.0.0.release")
                .map(|p| p.abi_id) => None,
            abi::parse_g18g_firmware_profile(b"").map(|p| p.abi_id) => None,
        );

        use core::ptr::null_mut as nul;
        let opp = chip::OppTable::load(nul(), false, 720);
        let mut topo = chip::Topology::discover(g18, nul(), 0, true);
        topo.num_clusters_total = 2;
        topo.num_cores_per_cluster = 6;
        topo.num_cores_total = 12;
        topo.core_masks[0] = 0x3f;
        topo.core_masks[1] = 0x3f;
        let (bva, pva, ra_va, ks_va) = (
            0xffff_fc20_0100_0000u64, 0xffff_fc20_0200_0000u64,
            0xffff_fc20_0300_0000u64, 0xffff_fc20_0400_0000u64,
        );
        let mk = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va, size: v.len(),
        };
        let empty = initdata::FwBuf::empty;
        let va = |gpu_va| initdata::FwBuf { gpu_va, ..empty() };
        let run_bundle = |prof: &'static abi::AbiProfile| {
            let (mut root, mut reg_a, mut bundle, mut priv_c, mut policy) = (
                wire_buf(0xc000), wire_buf(0x4000), wire_buf(0x3_4000),
                wire_buf(0x18_0000), wire_buf(0x4000),
            );
            initdata::populate_mmio_regmap(g18, 0x5_8000_0000, None, &mut bundle);
            let mut data = initdata::InitData {
                profile: prof, root: mk(&mut root, 0xffff_fc20_0000_0000),
                region_a: mk(&mut reg_a, ra_va), fwctl: va(0xffff_fc20_0011_8000),
                log_buf: empty(), bundle: mk(&mut bundle, bva), priv_cluster: mk(&mut priv_c, pva),
                hwdata_b: empty(), policy: mk(&mut policy, 0xffff_fc20_0500_0000),
                qos: va(0xffff_fc20_0051_0000), zero_page: va(0xffff_fc20_0052_0000),
                pb_desc: empty(), page_pool_desc: empty(), comp_ring0: va(0xffff_fc20_0600_0000),
                comp_ring1: empty(), lower_uma: va(ks_va), lower_param: empty(),
                pri_ctrl_state: nul(), sec_ctrl_state: nul(), pri_devctl_ring: nul(),
                sec_devctl_ring: nul(), event_state: nul(), event_ring: nul(),
                sec_event_state: nul(), sec_event_ring: nul(), work_states: [nul(); 12],
                work_rings: [nul(); 12], ready_ctrl_word: nul(), pri_devctl_prod: 0,
            };
            initdata::populate_sksm_bundle(g18, &topo, None, &opp, &mut data);
            (root, bundle, priv_c, policy)
        };
        let (r2, b2, p2, c2) = run_bundle(&abi::PROFILE_HAL300_27_2);
        check_words!(rd64, &r2;
            0x00 => abi::ROOT_VER_COMMON26_27_2,
            0x18 => bva + 0x1f540, 0xa8 => pva + 0x00f180,
            0x8018 => bva + 0x23a00, 0x80a8 => pva + 0x0c3440,
            0x80b8 => pva + 0x00ea80, 0x80c0 => pva + 0x177740,
        );
        let regmap_off = 0x640usize;
        let reg_stride = 0x28usize;
        check_words!(rd64, &b2;
            regmap_off => 0x3_0101_4000,
            regmap_off + 3 * reg_stride => 0x2_2010_4000,
            regmap_off + 17 * reg_stride => 0x5_8000_0000,
            regmap_off + 41 * reg_stride => 0,
            regmap_off + 41 * reg_stride + 0x10 => 0,
            0x2734 => 0x70_0184_8000,
            0x27d4 => 0,
        );
        check_words!(rd32, &b2;
            regmap_off + 2 * reg_stride + 0x20 => 2,
            0x10a8 => 1,
            0x19e8 => chip::J873_RELATIVE_POWER[0][1],
            0x1a2c => chip::J873_PERF_RELATIVE_B[2],
            0x2714 => 0x96,
            0x2724 => 0,
            0x5380 + 0x2f28 => 0,
            0x5380 + 0x22b4 => 1735,
        );
        check_words!(rd16, &b2; 0x281c => 1, 0x281e => 1);
        check_words!(rd32, &p2; 0x00ea80 + 0x5b8 => 0, 0x00ea80 + 0x6cc => 1);
        check_words!(rd32, &c2; 0x030 => 1, 0x9a4 => 1000, 0x9ac => 0x232);
        let (r0, b0, p0, _) = run_bundle(&abi::PROFILE_HAL300_27_0);
        check_words!(rd64, &r0;
            0x00 => abi::ROOT_VER_COMMON26_27_0,
            0x18 => bva + 0x1f4c0, 0x8018 => bva + 0x23980,
        );
        check_words!(rd32, &b0; 0x2724 => 0, 0x5380 + 0x22b4 => 1735);
        check_words!(rd32, &p0; 0x00ea80 + 0x6c4 => 1);
    }

    #[test]
    fn test_t8152_hal400_execution_and_uma() {
        let g18 = ok!(chip::lookup_by_id(0x8152));
        checks!(g18.has_sksm_gtp_slices());
        eqs!(queue::sksm_render_doorbell_dm(true, !g18.is_hal400()) => 2);

        /* HAL400 UMA plan: sparse multi-cluster SMA lanes + single-cluster + strict EINVAL. */
        let sma = hal400::sma_masks_from_topology(&[0x3f, 0x3f], 2, 6);
        let sma_5 = hal400::sma_masks_from_topology(&[0x1f, 0x1f], 2, 5);
        let sma_4x10 = hal400::sma_masks_from_topology(&[0x3ff; 4], 4, 10);
        eqs!(
            hal400::sma_dir_lanes(sma) => 22,
            hal400::sma_dir_lanes(sma_5) => 21,
            hal400::sma_dir_lanes(sma_4x10) => 58,
            hal400::sma_dir_lanes([0x3ff, 0, 0, 0]) => 10,
            hal400::sma_dir_lanes([0; 4]) => 0,
        );

        let plan = ok!(hal400::UmaPlan::for_topology(12, 22));
        eqs!(
            plan.dir_stride => 0x15_8000,
            plan.dir_bytes => 0x1d9_0000,
            plan.dir_resv => 0x1d9_4000,
            plan.dir_gpu_off => 0x3c00,
            plan.block_count => 2048,
            plan.block_list_off => 0x1d9_4000,
            plan.table_bytes => 0x1e0_0000,
        );
        /* Cluster-1 SMA lanes (bits 16..21) must stay strictly below block_list_off. */
        checks!(
            plan.dir_gpu_off + 21 * plan.dir_stride + plan.dir_stride
                <= plan.block_list_off as u64,
        );
        let single_plan = ok!(hal400::UmaPlan::for_topology(12, 12));
        eqs!(
            single_plan.dir_bytes => 0x102_0000,
            single_plan.dir_resv => 0x102_4000,
            single_plan.table_bytes => 0x110_0000,
        );
        checks!(
            hal400::UmaPlan::for_topology(0, 0).is_err(),
            hal400::UmaPlan::for_topology(129, 129).is_err(),
            hal400::UmaPlan::for_topology(12, 11).is_err(),
            hal400::UmaPlan::for_topology(12, 257).is_err(),
            queue::SksmPoolLayout::g18_with_blocks(true, 0x82_0000_0000, 24, 0, 0).is_err(),
            queue::SksmPoolLayout::g18_with_blocks(true, 0x82_0000_0000, 24, 129, 129).is_err(),
            queue::SksmPoolLayout::g18_with_blocks(true, 0x82_0000_0000, 24, 12, 11).is_err(),
            queue::SksmPoolLayout::g18_with_blocks(true, 0x82_0000_0000, 0, 12, 22).is_err(),
            resources::PoolGeometry::g18(24, 0, 0).is_err(),
            resources::PoolGeometry::g18(24, 12, 11).is_err(),
            resources::PoolGeometry::g18(0, 12, 22).is_err(),
            queue::SksmComputeLayout::new_for_spec(true, false, true, 2, 0, 0, 0).is_err(),
            queue::SksmComputeLayout::new_for_spec(true, false, true, 2, 12, 11, 0).is_err(),
        );

        let g18_geom = ok!(resources::PoolGeometry::g18(hal400::DEFAULT_RENDER_BLOCKS, 12, 22));
        let g18_pool = ok!(queue::SksmPoolLayout::g18_with_blocks(
            true, 0x82_0000_0000, hal400::DEFAULT_RENDER_BLOCKS, 12, 22,
        ));
        eqs!(ok!(g18_geom.backing_bytes()) => g18_pool.total);

        eqs!(
            sma => [0x003f_003f, 0, 0, 0],
            sma_5 => [0x001f_001f, 0, 0, 0],
            hal400::encode_uma_block_slot(0x82_0110_0000, 0) => Some(0x8_2011),
            hal400::encode_uma_block_slot(0x82_0110_4000, 0) => None,
            hal400::encode_uma_block_slot(0, 0) => None,
            hal400::encode_uma_block_slot(1u64 << 42, 0) => None,
        );

        let mut pstate = hal400::encode_pool_ctrl(&hal400::PoolCtrl {
            stats_id: 1, grow_eng: 2, prio: 2,
            dir_gva: 0x82_0000_3c00, dir_stride: 0x15_8000,
            chunks: hal400::RENDER_CHUNK_COUNTERS,
            list_gva: 0x82_0102_4000, blocks: 24, units_64k: 16,
            sma_mode: 0, preempt_gva: 0xffff_fc20_0800_0000, preempt_val: 0,
            is_compute: false, policy: 1,
        });
        check_words!(rd32, &pstate;
            0x08 => u32::MAX, 0x0c => 2, 0x10 => 2, 0x44 => 1451, 0x48 => 0,
            0x54 => 24, 0x58 => 16, 0x98 => 0, 0x9c => 1,
        );
        check_words!(rd64, &pstate;
            0x00 => 1, 0x14 => 0x82_0000_3c00, 0x1c => 0x15_8000,
            0x4c => 0x82_0102_4000, 0x88 => 0xffff_fc20_0800_0000,
        );
        abi::put_u32(&mut pstate, 0x08, 3);
        let prefix: [u8; hal400::UMA_STATE_PREFIX_BYTES] =
            ok!(pstate[..hal400::UMA_STATE_PREFIX_BYTES].try_into());
        let desc = hal400::pack_uma_desc(&prefix, sma);
        eqs!(
            desc[0] => ((0x15_8000u64 << 40) & 0xfffc_0000_0000_0000) | (0x82_0000_3c00u64 >> 10),
            desc[3] => 0x003f_003f, desc[4] => 0, desc[5] => 0, desc[6] => 0,
            desc[10] => (16u64 << 44) | (0x82_0102_4000u64 >> 6),
            desc[11] => 24,
        );

        /* Parameter-buffer row: word 1 holds the VA's 64 GiB segment, less one, and VA bit 42. */
        let row = fw::Firmware::sksm_pb_row;
        eqs!(
            row([0; 4], 0x10_0200_2000, 0x880) => [0x0020_0200, 0x880, 0, 0],
            row([0; 4], 0x20_0200_2000, 1) => [0x0020_0200, 0x1000_0001, 0, 0],
            row([0; 4], (1u64 << 42) | 0x2000, 1) => [0x200, 0x8000_0001, 0, 0],
            row([0; 4], 0x50_0200_20f0, u32::MAX) => [0x0020_0208, 0x403f_ffff, 0, 0],
            row([u32::MAX; 4], 0x10_0200_2000, 0)
                => [0x0020_0206, 0x0fc0_0000, 0xffc0_0000, 0x7fc0_0000],
        );

        /* Tag-15 ChannelForm::M6 record layout (+0x6e/+0x72 extension, PB at +0x7a). */
        let mut cfg_m6 = [0u8; 0xc0];
        cmd::encode_sksm_queue_config_for(
            &mut cfg_m6, 0x81_0000_0000, 0xffff_fc20_0001_0000, 9, true, 2, 0, 2, 3,
            0xffff_fc20_0002_0000, 1, 129, 0xffff_fc20_0003_0000, 0, true, 42,
            0xffff_fc20_0004_0000, 7, 2, 10, None, true, true,
        );
        check_words!(rd32, &cfg_m6; 0x00 => 0x0f, 0x6e => 0, 0x8a => 2, 0x8e => 10);
        check_words!(rd64, &cfg_m6; 0x72 => 0, 0x7a => 0xffff_fc20_0004_0000, 0x82 => 7);

        /* HAL400 compute command (0x1020 B) + kick entry (+0x138 event mask & exact ckpt0). */
        let mut cd = kbuf!(hal400::COMPUTE_CMD_BYTES);
        let cargs = cmd::SksmComputeArgs {
            num_clusters: 2, kick_count: 1, j813: true, ..compute_args()
        };
        let ckpt = cmd::encode_sksm_compute_m5_for(&mut cd, &cargs, true, 6);
        eqs!(ckpt => 36, rd16(&cd, 0x018) => 36, rd16(&cd, 0x01a) => 38, rd16(&cd, 0xe68) => 4);
        let reg_val = |d: &[u8], base: usize, count: usize, reg: u32| {
            (0..count).map(|i| base + i * 12)
                .find(|&o| rd32(d, o) == reg).map(|o| rd64(d, o + 4))
        };
        let n_main = rd16(&cd, 0x748) as usize;
        eqs!(
            reg_val(&cd, 0x40, n_main, 0xa5e1) => Some(hal400::DEFAULT_RESOURCE_WORD),
            reg_val(&cd, 0x40, n_main, 0xa111) => Some(0xffff_0000_0000),
            reg_val(&cd, 0x40, n_main, 0x11209) => Some(0x0000_0001_0000_0001),
            reg_val(&cd, 0x40, n_main, 0x10241) => Some(u64::from(cargs.free_list_slot)),
            reg_val(&cd, 0x40, n_main, 0xa611) => Some(0),
            reg_val(&cd, 0x40, n_main, 0x10229)
                => Some(((cargs.operand_gva + 2 * 0x18400) & 0x7ff_ffff_ffc0) | (1u64 << 60)),
            reg_val(&cd, 0x40, n_main, 0x107a1) => Some(0x00ff_0000),
        );
        check_words!(rd64, &cd; 0xfac => cargs.free_list_control_va, 0x1006 => 0x00ff_0000);
        eqs!(cd[0xfb4] => 1, rd64(&cd, 0xfb5) => 0);

        /* HAL400 compute ray-query SCS encoding + UMA pool planning. */
        let rq_layout = 0x0080_0000_4001_00e8u64;
        let rq_scratch = ok!(rt::Gen2Scratch::new(rq_layout));
        eqs!(rt::Gen2Scratch::NONE.levels() => 0, rq_scratch.levels() => 1);
        let rq_tables = ok!(rt::Tables::new(&uapi::drm_aurora_ray_query {
            intersection_pool: 0x10_0000_0000,
            intersection_pool_bytes: 0x4000,
            intersection_first: 1,
            intersection_count: 127,
            intersection_default_program: 0x10_0001_0040,
            intersection_default_control: 0x0000_0160_0000_0000,
            ..Default::default()
        }));
        let mut cd_rt = kbuf!(hal400::COMPUTE_CMD_BYTES);
        let cargs_rt = cmd::SksmComputeArgs {
            ray: rt::ComputeRay { tables: rq_tables, gen2: rq_scratch, auxiliary: 12, ..Default::default() },
            ..cargs
        };
        let ckpt_rt = cmd::encode_sksm_compute_m5_for(&mut cd_rt, &cargs_rt, true, 6);
        let n_rt = rd16(&cd_rt, 0x748) as usize;
        eqs!(
            ckpt_rt => 38,
            rd16(&cd_rt, 0x018) => 38,
            rd16(&cd_rt, 0x01a) => 40,
            reg_val(&cd_rt, 0x40, n_rt, 0x81e9) => Some(1),
            reg_val(&cd_rt, 0x40, n_rt, 0x81e1) => Some(1),
            reg_val(&cd_rt, 0x40, n_rt, 0x101d1)
                => Some((rq_scratch.size_word() & 0xffff_ffff_c00f_ffff) | (12u64 << 20)),
            reg_val(&cd_rt, 0x40, n_rt, 0x1a0d9) => Some(rq_scratch.stack_word() & 0xffff_fff8),
            reg_val(&cd_rt, 0x40, n_rt, 0x1a109) => Some(2),
            reg_val(&cd_rt, 0x40, n_rt, 0x107a1) => Some(rq_scratch.window_word()),
        );
        check_words!(rd64, &cd_rt; 0x1006 => rq_scratch.window_word());

        let base_res = uapi::drm_aurora_g18_compute_resources {
            version: 2, flags: 1, registers_16: 64, local_size: [32, 1, 1],
            ..Default::default()
        };
        let mut rt_plan = ok!(hal400::plan_compute_uapi(&base_res, 12, 22));
        let base_blocks = rt_plan.geometry.blocks;
        ok!(hal400::add_compute_scs_to_plan(&mut rt_plan, 0, 0, 12, 22));
        eqs!(rt_plan.geometry.blocks => base_blocks);
        ok!(hal400::add_compute_scs_to_plan(&mut rt_plan, rq_scratch.pages(), 12, 12, 22));
        checks!(
            rt_plan.geometry.blocks > base_blocks,
            rt_plan.minimum_bytes >= u64::from(rq_scratch.pages()) * 4096 * 12,
            hal400::add_compute_scs_to_plan(&mut rt_plan, rq_scratch.pages(), 0x400, 12, 22).is_err(),
            hal400::add_compute_scs_to_plan(&mut rt_plan, rq_scratch.pages(), 12, 0, 22).is_err(),
        );
        let mut scs_3840 = ok!(hal400::plan_compute_uapi(&base_res, 12, 22));
        ok!(hal400::add_compute_scs_to_plan(&mut scs_3840, 3840, 12, 12, 22));
        let mut scs_3841 = ok!(hal400::plan_compute_uapi(&base_res, 12, 22));
        eqs!(
            hal400::add_compute_scs_to_plan(&mut scs_3841, 3841, 12, 12, 22).err() => Some(EINVAL),
        );
        let mut ke = [0u8; 0x200];
        cmd::encode_sksm_kick_entry_g18(
            &mut ke, 11, 2, 2, 1, &[], 0xffff_fc20_0010_0000, 0x80_0404_0000,
            0xffff_fc20_0020_0000, 0, 5, false, false, ckpt,
        );
        check_words!(rd64, &ke; 0x130 => 0, 0x138 => 1u64 << 5, 0x180 => 1);
        eqs!((rd64(&ke, 0x150) >> 43) => 36);

        /* HAL400 deflake (+0x2c00 viewport) + TA (0x980) / 3D (0x2240) render encoders. */
        let mut deflake = wire_buf(hal400::DEFLAKE_BYTES);
        deflake[0] = 0x5a;
        checks!(
            hal400::write_deflake_viewport(&mut deflake, 256, 256, true),
            deflake[0] == 0,
            !hal400::write_deflake_viewport(&mut deflake, 20000, 256, false),
            !hal400::write_deflake_viewport(&mut deflake, 0, 256, false),
        );
        check_words!(rd32, &deflake; 0x2c00 => 0x3000, 0x2c04 => 0x8000_0007, 0x2c08 => 7);
        deflake[0] = 0xa5;
        checks!(
            hal400::write_deflake_viewport(&mut deflake, 128, 64, false),
            deflake[0] == 0xa5,
        );
        check_words!(rd32, &deflake; 0x2c04 => 0x8000_0003, 0x2c08 => 1);

        let rpkt = uapi::drm_aurora_pkt_render {
            width_px: 256, height_px: 256, layers: 1, samples: 4,
            utile_width_px: 32, utile_height_px: 16, sample_size_bytes: 8,
            vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
            depth_base: 0x10_2000_0000, depth_comp_base: 0x10_2100_0000,
            stencil_base: 0x10_2200_0000, stencil_comp_base: 0x10_2300_0000,
            ..Default::default()
        };
        let (mut ta, mut fs) = (kbuf!(0x1000), kbuf!(0x3000));
        let rargs = cmd::SksmRenderArgs { num_clusters: 2, j813: true, ..render_args(&rpkt) };
        let (ta_rce, fs_rce) = cmd::encode_sksm_render_m5_for(&mut ta, &mut fs, &rargs, true);
        eqs!(
            ta_rce[0] => Some((0x060, 88)),
            fs_rce => [Some((0x0a0, 88)), Some((0x7c0, 17)), Some((0xee0, 24)), Some((0x1600, 12))],
        );
        let ta_regs = descriptor_regs(&ta, 0x60, rd16(&ta, 0x768) as usize);
        let fs_regs = descriptor_regs(&fs, 0xa0, rd32(&fs, 0x7a8) as usize);
        let load_regs = descriptor_regs(&fs, 0x1600, rd32(&fs, 0x1d08) as usize);
        let store_regs = descriptor_regs(&fs, 0x7c0, rd32(&fs, 0xec8) as usize);
        let store_mask: u64 = (1 << 19) | (1 << 6) | (1 << 18) | (1 << 8);
        let load_mask: u64 = (1 << 15) | (1 << 2) | (1 << 14);
        let msaa4_rw = hal400::MSAA4_FRAGMENT_RESOURCE_WORD;
        checks!(
            ta_regs.len() == 91, fs_regs.len() == 92,
            ta_regs.iter().any(|&(r, v)| r == 0xa5e9 && v == hal400::DEFAULT_RESOURCE_WORD),
            ta_regs.iter().any(|&(r, v)| r == 0x10121 && (v & 0x200) != 0),
            ta_regs.iter().any(|&(r, _)| r == 0x1c041),
            ta_regs.iter().any(|&(r, v)| r == 0x0a619 && v == 0),
            fs_regs.first() == Some(&(0x8139, 1)),
            fs_regs.iter().any(|&(r, v)| r == 0xa5f1 && v == msaa4_rw),
            fs_regs.iter().any(|&(r, v)| r == 0x10791 && v == 0x2000_00ff_03ef),
            fs_regs.iter().any(|&(r, v)| r == 0x160a8 && v == 0),
            fs_regs.iter().any(|&(r, v)| r == 0x160a8 && v == 0x20),
            fs_regs.iter().any(|&(r, v)| r == 0x0a621 && v == 0),
            store_regs.iter().any(|&(r, v)| r == 0x15319 && (v & store_mask) == store_mask),
            load_regs.iter().any(|&(r, v)| r == 0x15319 && (v & load_mask) == load_mask),
            load_regs.iter().any(|&(r, v)| r == 0x10039 && (v & (1 << 16)) != 0),
        );
        check_words!(rd64, &ta; 0x92e => rargs.fl_ctrl_va);
        check_words!(rd64, &fs; 0x21c8 => rargs.fl_ctrl_va, 0x1f38 => 0x4_0000);
        check_words!(rd32, &ta; 0x892 => 1);
        check_words!(rd32, &fs; 0x21f9 => 1);
        eqs!(fs[0x21fd] => 1);

        /* HAL400 MSAA partition scaling (0x10051 / +0x1f38) and 0xa5f1 resource word. */
        for (samples, uw, uh, ssz, want_ctrl, want_rw) in [
            (4u16, 32u8, 16u8, 48u16, 0x8_0000u64, msaa4_rw),
            (2u16, 32u8, 32u8, 48u16, 0x4_0000u64, msaa4_rw),
            (2u16, 32u8, 32u8, 16u16, 0x2_0000u64, msaa4_rw),
            (1u16, 32u8, 32u8, 128u16, 0u64, hal400::DEFAULT_RESOURCE_WORD),
        ] {
            let mpkt = uapi::drm_aurora_pkt_render {
                samples, utile_width_px: uw, utile_height_px: uh, sample_size_bytes: ssz, ..rpkt
            };
            let margs = cmd::SksmRenderArgs { num_clusters: 2, j813: true, ..render_args(&mpkt) };
            cmd::encode_sksm_render_m5_for(&mut ta, &mut fs, &margs, true);
            let mregs = descriptor_regs(&fs, 0xa0, rd32(&fs, 0x7a8) as usize);
            checks!(
                mregs.iter().any(|&(r, v)| r == 0x10051 && v == want_ctrl),
                mregs.iter().any(|&(r, v)| r == 0xa5f1 && v == want_rw),
            );
            check_words!(rd64, &fs; 0x1f38 => want_ctrl);
            check_words!(rd32, &fs; 0x1fb0 => u32::from(ssz));
        }
    }

    #[test]
    fn test_classic_t6031_128m_render_uma_pool() {
        let g15g = ok!(chip::lookup_by_id(0x8122));
        let g15s = ok!(chip::lookup_by_id(0x6030));
        let g16g = ok!(chip::lookup_by_id(0x8132));
        let g15c = ok!(chip::lookup_by_id(0x6031));
        let g15d = ok!(chip::lookup_by_id(0x6032));
        eqs!(
            g15g.classic_render_seeds() => 8192,
            g15s.classic_render_seeds() => 8192,
            g16g.classic_render_seeds() => 8192,
            g15c.classic_render_seeds() => 32768,
            g15d.classic_render_seeds() => 32768,
            vm::classic_render_client_ranges(8192) => vm::CLASSIC_RENDER_CLIENT_RANGES,
            vm::classic_render_base_bytes(8192) => vm::CLASSIC_RENDER_BASE_BYTES,
            vm::classic_render_pool_bytes(8192) => vm::CLASSIC_RENDER_POOL_BYTES,
        );
        let r128 = vm::classic_render_client_ranges(32768);
        eqs!(
            r128[1] => (0x70_1000_0000, 0x0800_0000),
            r128[2] => (0x70_1800_0000, 0x0040_0000),
            r128[3] => (0x70_1840_0000, 0x0000_4000),
            r128[4] => (0x70_1841_0000, 0x0000_4000),
            r128[5] => (0x70_1842_0000, 0x0000_8000),
            vm::classic_render_base_bytes(32768) =>
                vm::CLASSIC_RENDER_BASE_BYTES + (96 << 20) + (4096 - 128) * 1024,
            vm::classic_render_pool_bytes(32768) =>
                vm::CLASSIC_RENDER_POOL_BYTES + (96 << 20) + (4096 - 128) * 1024,
        );
        let mut desc = [0u8; 0xa0];
        vm::Vm::encode_classic_uma_manager_sized(
            &mut desc,
            0xffff_fc20_0010_0000,
            33,
            r128[2].0,
            r128[3].0,
            0xffff_fc20_0010_4000,
            32768,
            rt::classic::freelist_records(32768),
        );
        check_words!(rd64, &desc; 0x14 => r128[2].0, 0x30 => r128[3].0);
        check_words!(rd32, &desc;
            0x1c => rt::classic::SCS_FREELIST_RECORDS,
            0x24 => 32768,
            0x2c => 32768,
            0x48 => 512,
        );
    }

    #[test]
    fn test_coexistence_default_binding_policy() {
        let mut g13_g14 = 0usize;
        let mut g15_plus = 0usize;
        for spec in chip::CHIPS.iter() {
            if spec.gpu_gen < 15 {
                g13_g14 += 1;
                checks!(
                    /* Coexistence default: drm/asahi owns M1/M2 (G13/G14). */
                    !driver::should_bind_generation(spec.gpu_gen, true, -1, -1),
                    !driver::should_bind_generation(spec.gpu_gen, true, -2, -1),
                    /* Coexistence explicit opt-in via drm_aurora.g13_g14_support=1. */
                    driver::should_bind_generation(spec.gpu_gen, true, 1, -1),
                    driver::should_bind_generation(spec.gpu_gen, true, 2, 0),
                    /* Standalone CONFIG_DRM_AURORA=m, CONFIG_DRM_ASAHI=n binds G13/G14. */
                    driver::should_bind_generation(spec.gpu_gen, false, -1, -1),
                    /* Explicit disable overrides standalone default. */
                    !driver::should_bind_generation(spec.gpu_gen, false, 0, -1),
                );
            } else {
                g15_plus += 1;
                checks!(
                    /* Coexistence and standalone default: drm/aurora owns M3+ (G15-G18). */
                    driver::should_bind_generation(spec.gpu_gen, true, -1, -1),
                    driver::should_bind_generation(spec.gpu_gen, true, -1, -2),
                    driver::should_bind_generation(spec.gpu_gen, false, -1, -1),
                    /* Coexistence explicit opt-out via drm_aurora.g15_plus_support=0. */
                    !driver::should_bind_generation(spec.gpu_gen, true, -1, 0),
                    !driver::should_bind_generation(spec.gpu_gen, false, 1, 0),
                    /* Explicit enable works in both modes. */
                    driver::should_bind_generation(spec.gpu_gen, true, 0, 1),
                );
            }
        }
        eqs!(g13_g14 => 8, g15_plus => 16);
    }

    #[test]
    fn test_hal400_compute_resources() {
        let base_res = uapi::drm_aurora_g18_compute_resources {
            version: 2,
            flags: 1,
            registers_16: 128,
            scratch_bytes: 384,
            spectpr_scratch_bytes: 384,
            staging_16: 16,
            constant_registers_16: 0,
            constant_scratch_bytes: 0,
            constant_staging_16: 0,
            local_bytes: 0,
            imageblock_stride: 0,
            variable_shared_bytes: 0,
            local_size: [64, 1, 1],
            reserved: 0,
        };
        let plan = ok!(hal400::plan_compute_uapi(&base_res, 12, 22));
        checks!(
            plan.geometry.blocks >= 24,
            plan.geometry.blocks % 2 == 0,
            plan.ideal_bytes == (plan.geometry.blocks as u64) * (hal400::UMA_BLOCK_BYTES as u64),
            plan.g18.chunk_demand > hal400::COMPUTE_CHUNK_COUNTERS[1],
            plan.g18.sma_units >= 128 + 4 + 32 + 10,
            plan.resource_control()
                == (u64::from(plan.g18.register_pair[0])
                    | (u64::from(plan.g18.register_pair[1]) << 16)),
        );
        let pool_lay = ok!(queue::SksmPoolLayout::g18_with_blocks(
            false, 0x86_0000_0000, plan.geometry.blocks, 12, 22
        ));
        eqs!(ok!(plan.geometry.backing_bytes()) => pool_lay.total);

        /* Version 1 scales shared storage by 4x; version 2 uses raw byte footprints. */
        let mut sh_v1 = uapi::drm_aurora_g18_compute_resources {
            version: 1,
            registers_16: 32,
            scratch_bytes: 0,
            spectpr_scratch_bytes: 0,
            local_bytes: 8192,
            ..base_res
        };
        let p_v1 = ok!(hal400::plan_compute_uapi(&sh_v1, 12, 22));
        sh_v1.local_bytes = 8193;
        eqs!(hal400::plan_compute_uapi(&sh_v1, 12, 22).err() => Some(EINVAL));
        let sh_v2 = uapi::drm_aurora_g18_compute_resources {
            version: 2,
            local_bytes: 32768,
            ..sh_v1
        };
        let p_v2 = ok!(hal400::plan_compute_uapi(&sh_v2, 12, 22));
        eqs!(p_v1 => p_v2);

        /* Unknown local geometry requires local_size == [0; 3]. */
        let unk_ok = uapi::drm_aurora_g18_compute_resources {
            flags: 1 | 8,
            local_size: [0; 3],
            ..base_res
        };
        checks!(hal400::plan_compute_uapi(&unk_ok, 12, 22).is_ok());
        let unk_bad = uapi::drm_aurora_g18_compute_resources {
            flags: 1 | 8,
            local_size: [1, 1, 1],
            ..base_res
        };
        eqs!(hal400::plan_compute_uapi(&unk_bad, 12, 22).err() => Some(EINVAL));

        /* Constant scratch is rejected with EOPNOTSUPP; malformed metadata with EINVAL. */
        let const_scratch = uapi::drm_aurora_g18_compute_resources {
            flags: 1 | 2 | 4,
            constant_registers_16: 16,
            constant_scratch_bytes: 64,
            constant_staging_16: 8,
            ..base_res
        };
        eqs!(hal400::plan_compute_uapi(&const_scratch, 12, 22).err() => Some(EOPNOTSUPP));
        for bad in [
            uapi::drm_aurora_g18_compute_resources { version: 0, ..base_res },
            uapi::drm_aurora_g18_compute_resources { version: 3, ..base_res },
            uapi::drm_aurora_g18_compute_resources { flags: 0, ..base_res },
            uapi::drm_aurora_g18_compute_resources { flags: 0x11, ..base_res },
            uapi::drm_aurora_g18_compute_resources { reserved: 1, ..base_res },
            uapi::drm_aurora_g18_compute_resources { registers_16: 0, ..base_res },
            uapi::drm_aurora_g18_compute_resources { registers_16: 257, ..base_res },
            uapi::drm_aurora_g18_compute_resources { imageblock_stride: 16, ..base_res },
            uapi::drm_aurora_g18_compute_resources { local_size: [32, 32, 2], ..base_res },
        ] {
            eqs!(hal400::plan_compute_uapi(&bad, 12, 22).err() => Some(EINVAL));
        }

        /* Monotonic high-water-mark union expands blocks when combined demand + SMA grows. */
        let a = hal400::ComputePoolHwm { blocks: 10, chunk_demand: 600, sma_units: 180, header: 7 };
        let b = hal400::ComputePoolHwm { blocks: 10, chunk_demand: 100, sma_units: 700, header: 7 };
        checks!(!a.covers(&b), !b.covers(&a));
        let u = ok!(a.union(b, 12));
        checks!(u.covers(&a), u.covers(&b), u.blocks >= 16, u.chunk_demand == 600, u.sma_units == 700);

        /* Packet decode: accepted on HAL400 compute, refused EOPNOTSUPP on M5 or render. */
        let g18_spec = ok!(chip::lookup_by_id(0x8152));
        let g18_lim = ring::RenderLimits::for_queue_uscs(g18_spec, 1, 12, 22);
        let m5_spec = ok!(chip::lookup_by_id(0x8142));
        let m5_lim = ring::RenderLimits::for_queue_uscs(m5_spec, 1, 10, 10);
        let hdr_sz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let comp_sz = core::mem::size_of::<uapi::drm_aurora_pkt_compute>();
        let sub_sz = core::mem::size_of::<uapi::drm_aurora_sub_hdr>();
        let res_sz = core::mem::size_of::<uapi::drm_aurora_g18_compute_resources>();
        let pkt_sz = hdr_sz + comp_sz + sub_sz + res_sz;
        let mut pkt = wire_buf(pkt_sz);
        let phdr = uapi::drm_aurora_pkt_hdr {
            type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
            flags: 0,
            size_bytes: pkt_sz as u32,
        };
        let body = uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x10_1000_0000,
            cdm_ctrl_stream_end: 0x10_1000_0100,
            ..Default::default()
        };
        let shdr = uapi::drm_aurora_sub_hdr {
            type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_G18_COMPUTE_RESOURCES as u16,
            count: 1,
            size_bytes: (sub_sz + res_sz) as u32,
        };
        put_pod(&mut pkt, 0, &phdr);
        put_pod(&mut pkt, hdr_sz, &body);
        put_pod(&mut pkt, hdr_sz + comp_sz, &shdr);
        put_pod(&mut pkt, hdr_sz + comp_sz + sub_sz, &base_res);
        let dec = ok!(ring::decode_packet(&pkt, &g18_lim, None));
        checks!(dec.has_resources);
        eqs!(dec.compute_plan => plan);
        eqs!(ring::decode_packet(&pkt, &m5_lim, None).err() => Some(EOPNOTSUPP));

        /* Ray-query scratch beside the resources: refused unless the parameter allows it, and the
         * feature bit follows the same condition. No other chip gets it from the parameter. */
        let rq_sz = rt::RAY_QUERY_SIZE;
        let ray_pkt = |layout: u64| {
            let mut p = wire_buf(pkt_sz + sub_sz + rq_sz);
            p[..pkt_sz].copy_from_slice(&pkt);
            put_pod(&mut p, 0, &uapi::drm_aurora_pkt_hdr {
                size_bytes: (pkt_sz + sub_sz + rq_sz) as u32, ..phdr
            });
            put_pod(&mut p, pkt_sz, &uapi::drm_aurora_sub_hdr {
                type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RAY_QUERY as u16,
                count: 1,
                size_bytes: (sub_sz + rq_sz) as u32,
            });
            put_pod(&mut p, pkt_sz + sub_sz, &mesa_ray_query(layout, 0x10_0040_0000));
            p
        };
        let rays = ray_pkt(0x0080_0000_4001_00e8);
        checks!(!g18_lim.g18_ray_query);
        eqs!(ring::decode_packet(&rays, &g18_lim, None).err() => Some(EINVAL));
        let mut dev_lim = ring::RenderLimits::for_queue_uscs(g18_spec, 1, 12, 22);
        dev_lim.g18_ray_query = ring::g18_ray_query(g18_spec, true);
        let dec = ok!(ring::decode_packet(&rays, &dev_lim, None));
        checks!(dec.compute_ray.gen2.enabled(), dec.compute_plan != plan);
        for s in chip::CHIPS.iter() {
            eqs!(ring::g18_ray_query(s, false) => false,
                 ring::g18_ray_query(s, true) => s.is_hal400());
        }

        /* HAL400 compute descriptor encodes 0xa5e1 and 0x10241 from planned words. */
        let mut cd = kbuf!(hal400::COMPUTE_CMD_BYTES);
        let cargs = cmd::SksmComputeArgs {
            num_clusters: 2,
            kick_count: 1,
            j813: true,
            free_list_slot: 7,
            g18_resource_word: plan.resource_control(),
            g18_sma_units: u64::from(plan.g18.sma_units),
            ..compute_args()
        };
        let _ = cmd::encode_sksm_compute_m5_for(&mut cd, &cargs, true, 6);
        let n_main = rd16(&cd, 0x748) as usize;
        let reg_val = |reg: u32| {
            (0..n_main)
                .map(|i| 0x40 + i * 12)
                .find(|&o| rd32(&cd, o) == reg)
                .map(|o| rd64(&cd, o + 4))
        };
        eqs!(
            reg_val(0xa5e1) => Some(plan.resource_control()),
            reg_val(0x10241) => Some(7u64 | (u64::from(plan.g18.sma_units) << 16)),
        );
    }

    #[test]
    fn test_hal400_graphics_scratch() {
        let rpkt = uapi::drm_aurora_pkt_render {
            width_px: 256,
            height_px: 256,
            layers: 1,
            samples: 1,
            utile_width_px: 32,
            utile_height_px: 32,
            sample_size_bytes: 8,
            vdm_ctrl_stream_base: 0x10_1000_0000,
            isp_scissor_base: 0x10_1000_1000,
            ..Default::default()
        };
        let base_res = uapi::drm_aurora_g18_render_resources {
            version: 1,
            flags: 3,
            vertex_registers_16: 48,
            vertex_scratch_bytes: 0,
            vertex_staging_16: 8,
            fragment_registers_16: 96,
            fragment_scratch_bytes: 256,
            fragment_staging_16: 16,
            tile_registers_16: [16, 16, 0, 0],
            tile_staging_16: [4, 4, 0, 0],
            reserved: [0; 4],
        };
        let plan = ok!(hal400::plan_render_scratch_uapi(&base_res, &rpkt, 12));
        checks!(
            plan.stages[0].resource_flags != 0,
            plan.stages[1].resource_flags != 0,
            plan.stages[1].resource_flags != hal400::DEFAULT_RESOURCE_WORD,
            plan.ideal_bytes <= (hal400::DEFAULT_RENDER_BLOCKS as u64) * (hal400::UMA_BLOCK_BYTES as u64),
        );

        /* Larger fragment scratch falls back to native minimum within 24 MiB pool. */
        let heavy = uapi::drm_aurora_g18_render_resources {
            fragment_registers_16: 128,
            fragment_scratch_bytes: 1024,
            ..base_res
        };
        let heavy_plan = ok!(hal400::plan_render_scratch_uapi(&heavy, &rpkt, 12));
        checks!(
            heavy_plan.stages[1].resource_flags != 0,
            heavy_plan.ideal_bytes <= (hal400::DEFAULT_RENDER_BLOCKS as u64) * (hal400::UMA_BLOCK_BYTES as u64),
        );

        /* Envelope outside single-sample, single-layer 32x32 is refused EOPNOTSUPP. */
        let msaa_pkt = uapi::drm_aurora_pkt_render { samples: 4, ..rpkt };
        eqs!(hal400::plan_render_scratch_uapi(&base_res, &msaa_pkt, 12).err() => Some(EOPNOTSUPP));
        let layered_pkt = uapi::drm_aurora_pkt_render { layers: 2, ..rpkt };
        eqs!(hal400::plan_render_scratch_uapi(&base_res, &layered_pkt, 12).err() => Some(EOPNOTSUPP));
        let utile16_pkt = uapi::drm_aurora_pkt_render { utile_width_px: 16, ..rpkt };
        eqs!(hal400::plan_render_scratch_uapi(&base_res, &utile16_pkt, 12).err() => Some(EOPNOTSUPP));

        /* Malformed metadata or zero scratch on both stages is refused EINVAL. */
        let zero_tile = uapi::drm_aurora_pkt_render { sample_size_bytes: 0, ..rpkt };
        eqs!(hal400::plan_render_scratch_uapi(&base_res, &zero_tile, 12).err() => Some(EINVAL));
        for bad in [
            uapi::drm_aurora_g18_render_resources { version: 2, ..base_res },
            uapi::drm_aurora_g18_render_resources { flags: 1, ..base_res },
            uapi::drm_aurora_g18_render_resources { reserved: [1, 0, 0, 0], ..base_res },
            uapi::drm_aurora_g18_render_resources { fragment_scratch_bytes: 0, ..base_res },
            uapi::drm_aurora_g18_render_resources { fragment_scratch_bytes: 8, ..base_res },
            uapi::drm_aurora_g18_render_resources { vertex_registers_16: 0, ..base_res },
            uapi::drm_aurora_g18_render_resources { tile_staging_16: [0, 0, 4, 0], ..base_res },
        ] {
            eqs!(hal400::plan_render_scratch_uapi(&bad, &rpkt, 12).err() => Some(EINVAL));
        }

        /* Packet decode: accepted on HAL400 render, refused EOPNOTSUPP on M5. */
        let g18_spec = ok!(chip::lookup_by_id(0x8152));
        let g18_lim = ring::RenderLimits::for_queue_uscs(g18_spec, 1, 12, 22);
        let m5_spec = ok!(chip::lookup_by_id(0x8142));
        let m5_lim = ring::RenderLimits::for_queue_uscs(m5_spec, 1, 10, 10);
        let hdr_sz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rend_sz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let sub_sz = core::mem::size_of::<uapi::drm_aurora_sub_hdr>();
        let res_sz = core::mem::size_of::<uapi::drm_aurora_g18_render_resources>();
        let pkt_sz = hdr_sz + rend_sz + sub_sz + res_sz;
        let mut pkt = wire_buf(pkt_sz);
        put_pod(
            &mut pkt,
            0,
            &uapi::drm_aurora_pkt_hdr {
                type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16,
                flags: 0,
                size_bytes: pkt_sz as u32,
            },
        );
        put_pod(&mut pkt, hdr_sz, &rpkt);
        put_pod(
            &mut pkt,
            hdr_sz + rend_sz,
            &uapi::drm_aurora_sub_hdr {
                type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_G18_RENDER_RESOURCES as u16,
                count: 1,
                size_bytes: (sub_sz + res_sz) as u32,
            },
        );
        put_pod(&mut pkt, hdr_sz + rend_sz + sub_sz, &base_res);
        let dec = ok!(ring::decode_packet(&pkt, &g18_lim, None));
        checks!(dec.has_resources);
        eqs!(dec.render_plan => plan);
        eqs!(ring::decode_packet(&pkt, &m5_lim, None).err() => Some(EOPNOTSUPP));

        /* HAL400 TA/3D encoder programs 0xa5e9 and 0xa5f1 from planned words. */
        let (mut ta, mut fs) = (kbuf!(0x1000), kbuf!(0x3000));
        let rargs = cmd::SksmRenderArgs {
            num_clusters: 2,
            j813: true,
            stages: plan.stages,
            g18_has_resources: true,
            ..render_args(&rpkt)
        };
        let _ = cmd::encode_sksm_render_m5_for(&mut ta, &mut fs, &rargs, true);
        let ta_regs = descriptor_regs(&ta, 0x60, rd16(&ta, 0x768) as usize);
        let fs_regs = descriptor_regs(&fs, 0xa0, rd32(&fs, 0x7a8) as usize);
        checks!(
            ta_regs.iter().any(|&(r, v)| r == 0xa5e9 && v == plan.stages[0].resource_flags),
            fs_regs.iter().any(|&(r, v)| r == 0xa5f1 && v == plan.stages[1].resource_flags),
        );
    }

    #[test]
    fn test_m5_thermal_profile_fan_curves() {
        use fw::{M5FanRequest, M5PowerProfile, M5ThermalState};

        const T: u64 = 1_000_000_000;
        const TARGET: Option<i32> = Some(100_000);
        const MAX_MW: u32 = 120_000;

        let apply = |st: &mut M5ThermalState,
                     profile: M5PowerProfile,
                     temp: Option<i32>,
                     clamped: bool,
                     idle: bool,
                     now: u64| {
            let (bud, req) = st.step(
                TARGET, MAX_MW, MAX_MW, 70_000, clamped, 0, profile, temp, idle, now,
            );
            if let Some(r) = req {
                st.fans_active = r.permille != 0;
                st.fans_profile = st.fans_active.then_some(profile);
            }
            (bud, req)
        };

        /* M5PowerProfile raw ABI mapping. */
        eqs!(
            M5PowerProfile::from_raw(0) => M5PowerProfile::Balanced,
            M5PowerProfile::from_raw(1) => M5PowerProfile::LowPower,
            M5PowerProfile::from_raw(2) => M5PowerProfile::Performance,
            M5PowerProfile::from_raw(99) => M5PowerProfile::Balanced,
        );

        /* Performance: 84..96 C -> 1..1000 permille (100% right at PI engage), release < 81 C. */
        let mut st = M5ThermalState::new();
        eqs!(apply(&mut st, M5PowerProfile::Performance, Some(83_000), false, false, T).1 => None);
        eqs!(
            apply(&mut st, M5PowerProfile::Performance, Some(84_000), false, false, 2 * T).1
                => Some(M5FanRequest { permille: 1, immediate: false }),
            apply(&mut st, M5PowerProfile::Performance, Some(90_000), false, false, 3 * T).1
                => Some(M5FanRequest { permille: 500, immediate: false }),
            apply(&mut st, M5PowerProfile::Performance, Some(96_000), false, false, 4 * T).1
                => Some(M5FanRequest { permille: 1000, immediate: false }),
            apply(&mut st, M5PowerProfile::Performance, Some(98_000), false, false, 5 * T).1
                => Some(M5FanRequest { permille: 1000, immediate: false }),
            /* Hysteresis deadband [81, 84) keeps fans active; < 81 C releases. */
            apply(&mut st, M5PowerProfile::Performance, Some(82_000), false, false, 6 * T).1
                => None,
            apply(&mut st, M5PowerProfile::Performance, Some(80_000), false, false, 7 * T).1
                => Some(M5FanRequest { permille: 0, immediate: true }),
        );
        checks!(!st.fans_active);

        /* Balanced: 90..100 C -> 1..800 permille, 100..102 C -> 800..1000 permille. */
        let mut st = M5ThermalState::new();
        eqs!(
            apply(&mut st, M5PowerProfile::Balanced, Some(89_000), false, false, T).1 => None,
            apply(&mut st, M5PowerProfile::Balanced, Some(90_000), false, false, 2 * T).1
                => Some(M5FanRequest { permille: 1, immediate: false }),
            apply(&mut st, M5PowerProfile::Balanced, Some(95_000), false, false, 3 * T).1
                => Some(M5FanRequest { permille: 400, immediate: false }),
            apply(&mut st, M5PowerProfile::Balanced, Some(100_000), false, false, 4 * T).1
                => Some(M5FanRequest { permille: 800, immediate: false }),
            apply(&mut st, M5PowerProfile::Balanced, Some(101_000), false, false, 5 * T).1
                => Some(M5FanRequest { permille: 900, immediate: false }),
            apply(&mut st, M5PowerProfile::Balanced, Some(102_000), false, false, 6 * T).1
                => Some(M5FanRequest { permille: 1000, immediate: false }),
            apply(&mut st, M5PowerProfile::Balanced, Some(88_000), false, false, 7 * T).1 => None,
            apply(&mut st, M5PowerProfile::Balanced, Some(86_000), false, false, 8 * T).1
                => Some(M5FanRequest { permille: 0, immediate: true }),
        );

        /* LowPower: SMC auto through target (100 C), 102..106 C -> 1..1000, release < 99 C. */
        let mut st = M5ThermalState::new();
        eqs!(
            apply(&mut st, M5PowerProfile::LowPower, Some(100_000), false, false, T).1 => None,
            apply(&mut st, M5PowerProfile::LowPower, Some(101_000), false, false, 2 * T).1 => None,
            apply(&mut st, M5PowerProfile::LowPower, Some(102_000), false, false, 3 * T).1
                => Some(M5FanRequest { permille: 1, immediate: false }),
            apply(&mut st, M5PowerProfile::LowPower, Some(104_000), false, false, 4 * T).1
                => Some(M5FanRequest { permille: 500, immediate: false }),
            apply(&mut st, M5PowerProfile::LowPower, Some(106_000), false, false, 5 * T).1
                => Some(M5FanRequest { permille: 1000, immediate: false }),
            apply(&mut st, M5PowerProfile::LowPower, Some(100_000), false, false, 6 * T).1 => None,
            apply(&mut st, M5PowerProfile::LowPower, Some(98_000), false, false, 7 * T).1
                => Some(M5FanRequest { permille: 0, immediate: true }),
        );

        /* Profile switch inside Balanced hysteresis band [87, 90) releases immediately. */
        let mut st = M5ThermalState::new();
        eqs!(
            apply(&mut st, M5PowerProfile::Performance, Some(88_000), false, false, T).1
                => Some(M5FanRequest { permille: 333, immediate: false }),
            apply(&mut st, M5PowerProfile::Balanced, Some(88_000), false, false, 2 * T).1
                => Some(M5FanRequest { permille: 0, immediate: true }),
        );
        checks!(!st.fans_active);

        /* Profile switch while active bypasses step deadband (immediate = true), then clears. */
        let mut st = M5ThermalState::new();
        eqs!(
            apply(&mut st, M5PowerProfile::Balanced, Some(94_000), false, false, T).1
                => Some(M5FanRequest { permille: 320, immediate: false }),
            apply(&mut st, M5PowerProfile::Performance, Some(94_000), false, false, 2 * T).1
                => Some(M5FanRequest { permille: 833, immediate: true }),
            apply(&mut st, M5PowerProfile::Performance, Some(94_000), false, false, 3 * T).1
                => Some(M5FanRequest { permille: 833, immediate: false }),
            apply(&mut st, M5PowerProfile::LowPower, Some(94_000), false, false, 4 * T).1
                => Some(M5FanRequest { permille: 0, immediate: true }),
        );

        /* Performance preserves converged_mw across idle gaps, even if idle passes Balanced. */
        let mut st = M5ThermalState::new();
        let _ = apply(&mut st, M5PowerProfile::Performance, Some(98_000), false, false, T);
        let learned = st.converged_mw();
        checks!(learned > 0);
        let _ = apply(&mut st, M5PowerProfile::Balanced, None, false, true, 2 * T);
        eqs!(st.converged_mw() => learned);
        let _ = apply(&mut st, M5PowerProfile::Performance, Some(98_000), false, false, 3 * T);
        checks!(st.converged_mw() >= learned);

        /* Stepping up from Balanced to Performance clears stale converged_mw. */
        let mut st = M5ThermalState::new();
        let _ = apply(&mut st, M5PowerProfile::Balanced, Some(98_000), false, false, T);
        checks!(st.converged_mw() > 0);
        let _ = apply(&mut st, M5PowerProfile::Performance, Some(85_000), false, false, 2 * T);
        eqs!(st.converged_mw() => 0);

        /* Emergency clamp lowers effective target by 1 C, shifting the fan curve with it. */
        let mut st = M5ThermalState::new();
        let _ = apply(&mut st, M5PowerProfile::Performance, Some(96_000), false, false, T);
        let _ = apply(&mut st, M5PowerProfile::Performance, Some(96_000), true, false, 2 * T);
        /* Effective target is now 99 C, so Performance reaches 100% at 95 C. */
        eqs!(
            apply(&mut st, M5PowerProfile::Performance, Some(95_000), false, false, 3 * T).1
                => Some(M5FanRequest { permille: 1000, immediate: false }),
        );

        /* Idle immediately releases active fans. */
        eqs!(
            apply(&mut st, M5PowerProfile::Performance, Some(95_000), false, true, 4 * T).1
                => Some(M5FanRequest { permille: 0, immediate: true }),
        );
        checks!(!st.fans_active);
    }

    #[test]
    fn test_m5_thermal_t8142_capability_and_budget_control() {
        use fw::{M5PowerProfile, M5ThermalState};

        const T: u64 = 1_000_000_000;
        const TARGET: Option<i32> = Some(100_000);

        let j813 = ok!(chip::select_t8142_for_opp_count(13));
        let j704 = ok!(chip::select_t8142_for_opp_count(14));
        let m5_pro = ok!(chip::lookup_by_id(0x6050));
        let g18 = ok!(chip::lookup_by_id(0x8152));
        let g17p_26 = chip::select_sksm_for_fw(ok!(chip::lookup_by_id(0x8140)), [16, 4, 0]);
        checks!(
            j813.has_m5_thermal_governor(),
            j704.has_m5_thermal_governor(),
            m5_pro.has_m5_thermal_governor(),
            g18.has_m5_thermal_governor(),
            !g17p_26.has_m5_thermal_governor(),
            !j813.has_m5_policy_gpu_power(),
            !j704.has_m5_policy_gpu_power(),
            !g18.has_m5_policy_gpu_power(),
            m5_pro.has_m5_policy_gpu_power(),
        );

        /* T8142 passes power_mw = 0 (common26 policy omits 0xad4); ceiling clamps cleanly to
         * the board's live Region C budget (24,240 mW J813/J815, 38,110 mW J704). */
        for max_mw in [j813.max_power_budget, j704.max_power_budget] {
            let mut st = M5ThermalState::new();
            let mut live = max_mw;

            /* Below engage (target - 4 C = 96 C): Region C stays untouched. */
            let (pub_mw, _) = st.step(
                TARGET, live, max_mw, 0, false, 0, M5PowerProfile::Balanced, Some(95_000), false, T,
            );
            eqs!(pub_mw => None);

            /* At engage (96 C): PI engages below max_mw in 250 mW steps. */
            let (pub_mw, _) = st.step(
                TARGET, live, max_mw, 0, false, 0, M5PowerProfile::Balanced, Some(96_000), false,
                2 * T,
            );
            let engaged = ok!(pub_mw);
            checks!(engaged >= 10_000 && engaged < max_mw && engaged % 250 == 0);
            live = engaged;

            /* Sustained heat above target drives budget further down, never below 10 W floor. */
            let (pub_mw, _) = st.step(
                TARGET, live, max_mw, 0, false, 0, M5PowerProfile::Balanced, Some(103_000), false,
                3 * T,
            );
            let hot = ok!(pub_mw);
            checks!(hot >= 10_000 && hot < engaged && hot % 250 == 0);
            live = hot;

            /* Firmware emergency clamp holds the live budget steady without releasing. */
            let (pub_mw, _) = st.step(
                TARGET, live, max_mw, 0, true, 0, M5PowerProfile::Balanced, Some(101_000), false,
                4 * T,
            );
            eqs!(pub_mw => None);

            /* CLPC low-power cap below current budget clamps further. */
            let (pub_mw, _) = st.step(
                TARGET, live, max_mw, 0, false, 11_000, M5PowerProfile::LowPower, Some(92_000),
                false, 5 * T,
            );
            let capped = ok!(pub_mw);
            checks!(capped <= 11_000 && capped % 250 == 0);
            live = capped;

            /* Idle restores exact calibrated maximum budget. */
            let (pub_mw, _) = st.step(
                TARGET, live, max_mw, 0, false, 0, M5PowerProfile::Balanced, None, true, 6 * T,
            );
            eqs!(pub_mw => Some(max_mw));
        }
    }

    #[test]
    fn test_debugfs_power_offsets_and_buffer_helpers() {
        eqs!(
            fw::m5_status_cfg_target_offsets(true) => [0x128, 0x12c, 0x144],
            fw::m5_status_cfg_target_offsets(false) => [0x150, 0x154, 0x16c],
            fw::debugfs_used_len(&[]) => 0,
            fw::debugfs_used_len(&[0, 0, 0, 0]) => 0,
            fw::debugfs_used_len(&[0xaa, 0, 0, 0]) => 1,
            fw::debugfs_used_len(&[0, 0x12, 0, 0x34, 0, 0]) => 4,
            fw::debugfs_used_len(&[1, 2, 3]) => 3,
        );
        // The debugfs `power` file shows the effort word the driver publishes.
        for id in [0x6050, 0x8142, 0x8152] {
            let spec = ok!(chip::lookup_by_id(id));
            eqs!(fw::debugfs_effort_offset(spec) => fw::region_c_effort_offset(spec));
        }
        let mut bufs = fw::DebugfsBuffers::empty();
        checks!(!bufs.online);
        bufs.online = true;
        bufs.clear();
        checks!(!bufs.online);
    }

    #[test]
    fn test_hal400_compute_pool_scrub_rebuilds_uma_block_list() {
        for (uscs, dir_lanes, qid, want_list_off) in [
            (12u32, 22u32, 34u32, 0x1d9_4000usize),
            (20, 26, 35, 0x152_4000),
            (12, 12, 34, 0x102_4000),
        ] {
            let plan = ok!(hal400::UmaPlan::for_topology(uscs, dir_lanes));
            eqs!(plan.block_list_off => want_list_off);
            let lay = ok!(queue::SksmComputeLayout::new_for_spec(
                true, false, true, 2, uscs, dir_lanes, qid,
            ));
            let pool = lay.pool();
            let (pool_gva, pool_bytes) = lay.range(queue::CompObj::Pool);
            eqs!(
                pool.table_bytes => plan.table_bytes,
                pool.blocks => hal400::DEFAULT_COMPUTE_BLOCKS,
                pool.blk_bytes => hal400::UMA_BLOCK_BYTES,
                pool_bytes => pool.total as u64,
            );
            let mem = ok!(kernel::sync::Arc::new(
                ok!(shim::PinnedPages::new_mapped(core::ptr::null_mut(), pool.total)),
                GFP_KERNEL,
            ));
            checks!(pool.seed_tables(&mem).is_ok());

            let p = ok!(mem.cpu());
            // SAFETY: `mem` is mapped whole at `p` for `pool.total` bytes while alive.
            let rd_u32 = |off: usize| unsafe {
                u32::from_le(core::ptr::read_volatile(p.add(off).cast::<u32>()))
            };
            // SAFETY: `mem` is mapped whole at `p` for `pool.total` bytes while alive.
            let rd_u64 = |off: usize| unsafe {
                u64::from_le(core::ptr::read_volatile(p.add(off).cast::<u64>()))
            };

            /* Dirty directory, M5-layout table offsets, UMA block list, and block data. */
            let dirty = [0x5au8; 64];
            for off in [
                0,
                plan.dir_gpu_off as usize,
                0x20_0000,
                0x80_0000,
                want_list_off,
                plan.table_bytes,
                pool.total - 64,
            ] {
                checks!(mem.write(off, &dirty).is_ok());
            }

            let mut scrub = queue::BulkScrub::default();
            scrub.mapped();
            checks!(!scrub.usable(), scrub.pending());
            let job = ok!(queue::BulkScrubJob::begin_compute(&mut scrub, mem.clone(), &lay));
            checks!(!scrub.usable(), !scrub.pending(), job.run().is_ok());
            scrub.finish(job.gen(), true);
            checks!(scrub.usable());

            /* Directory and M5 freelist offsets must remain zeroed (no M5 table rebuilt). */
            for off in [
                0,
                8,
                plan.dir_gpu_off as usize,
                0x20_0000,
                0x20_0040,
                0x80_0000,
                0x80_0040,
                plan.dir_bytes as usize,
                plan.table_bytes,
                pool.total - 8,
            ] {
                eqs!(rd_u64(off) => 0);
            }

            /* Rebuilt HAL400 UMA block list at `block_list_off` must match every seeded slot. */
            let blocks_gva = pool_gva + plan.table_bytes as u64;
            for blk in 0..pool.blocks {
                let va = blocks_gva + (blk as u64) * (hal400::UMA_BLOCK_BYTES as u64);
                let want = ok!(hal400::encode_uma_block_slot(va, 0));
                eqs!(rd_u32(want_list_off + blk * 4) => want);
            }
            eqs!(rd_u32(want_list_off + pool.blocks * 4) => 0);
        }

        /* Non-HAL400 M5 compute layout still rebuilds its M5 tables via the same scrub path. */
        let m5_lay = ok!(queue::SksmComputeLayout::new_for_spec(true, false, false, 2, 20, 20, 34));
        let m5_pool = m5_lay.pool();
        let m5_mem = ok!(kernel::sync::Arc::new(
            ok!(shim::PinnedPages::new_mapped(core::ptr::null_mut(), m5_pool.total)),
            GFP_KERNEL,
        ));
        let mut scrub = queue::BulkScrub::default();
        scrub.mapped();
        let job = ok!(queue::BulkScrubJob::begin_compute(&mut scrub, m5_mem.clone(), &m5_lay));
        checks!(job.run().is_ok());
        scrub.finish(job.gen(), true);
        checks!(scrub.usable());
        let p = ok!(m5_mem.cpu());
        // SAFETY: `m5_mem` is mapped whole at `p` for `m5_pool.total` bytes while alive.
        let rd_u64 = |off: usize| unsafe {
            u64::from_le(core::ptr::read_volatile(p.add(off).cast::<u64>()))
        };
        for (off, len) in m5_pool.table_spans() {
            if len >= 8 {
                eqs!(rd_u64(off) => m5_pool.table_qword(off / 8));
            }
        }
    }

    #[test]
    fn test_classic_power_schedule_first_busy_after_idle() {
        // First submit after idle with a due sample brings forward an unsettled 250 ms backstop
        // timer immediately via ModMs(0) and sets force_sample off the submit path.
        eqs!(
            power::classic_power_schedule(
                true, false, true, false, true, true, Some(power::ZONE_POLL_FAST_NS),
            ) => (power::ClassicPowerSchedule::ModMs(0), true),
            // First submit after idle with only CLPC attached and a due sample refreshes at 0 ms.
            power::classic_power_schedule(
                true, false, false, true, true, false, Some(power::SAMPLE_NS),
            ) => (power::ClassicPowerSchedule::ModMs(0), false),
            // Rapid submit-wait-repeat (< SAMPLE_NS since last sample, no long idle poll queued)
            // stays on ArmMs so small depth-1 jobs never wake the worker on every submit.
            power::classic_power_schedule(
                true, false, true, true, false, false, Some(power::SAMPLE_NS),
            ) => (power::ClassicPowerSchedule::ArmMs(5), false),
            // If an idle worker sampled < SAMPLE_NS ago and armed a 250 ms backstop poll, the
            // first submit still brings that long poll forward to the next sample deadline.
            power::classic_power_schedule(
                true, false, true, false, false, true, Some(4_000_000),
            ) => (power::ClassicPowerSchedule::ModMs(4), false),
            // Subsequent submits while already busy keep ArmMs.
            power::classic_power_schedule(
                true, true, true, true, true, false, Some(power::SAMPLE_NS),
            ) => (power::ClassicPowerSchedule::ArmMs(5), false),
            // Worker reschedules with ModMs when cooling or CLPC is attached.
            power::classic_power_schedule(
                false, true, true, false, false, false, Some(power::SAMPLE_NS),
            ) => (power::ClassicPowerSchedule::ModMs(5), false),
            power::classic_power_schedule(
                false, true, false, true, false, false, Some(power::SAMPLE_NS),
            ) => (power::ClassicPowerSchedule::ModMs(5), false),
            // First submit after idle with neither cooling nor CLPC brings forward a long decay
            // timer without churning when no long poll is queued.
            power::classic_power_schedule(
                true, false, false, false, false, true, Some(power::RAMP_WINDOW_NS),
            ) => (power::ClassicPowerSchedule::ModMs(5), false),
            // Idle worker with no next deadline schedules nothing.
            power::classic_power_schedule(
                false, false, false, false, false, false, None,
            ) => (power::ClassicPowerSchedule::None, false)
        );
    }

    #[test]
    fn test_ksm_slot_descriptor_matches_masks_hw_state() {
        eqs!(
            fw::KSM_SLOT_STATE_MASK => 0x1f,
            fw::KSM_SLOT_ADDRESS_MASK & fw::KSM_SLOT_STATE_MASK => 0,
            fw::KSM_SLOT_ADDRESS_MASK | fw::KSM_SLOT_STATE_MASK => 0x0000_07ff_ffff_ffff,
        );

        /* Exact live J616C post-recovery readback on TA qid=6 (dm=0, prio=2). */
        let live_expected = fw::ksm_slot_descriptor(0x70_6060_0000, 0, 2);
        let live_readback = 0x1100_0070_6060_000c;
        eqs!(live_expected => 0x1100_0070_6060_0000);
        /* Negative control: raw equality fails on hardware-owned low-5-bit state 0x0c. */
        checks!(
            live_readback != live_expected,
            fw::ksm_slot_descriptor_matches(live_expected, live_readback),
        );

        /* All low-5-bit hardware slot state values match across all valid (dm, prio, gva). */
        for dm in 0u64..=2 {
            for prio in 0u8..=3 {
                for gva in [0x20u64, 0x70_6060_0000, fw::KSM_SLOT_ADDRESS_MASK] {
                    let expected = fw::ksm_slot_descriptor(gva, dm, prio);
                    eqs!(expected & fw::KSM_SLOT_STATE_MASK => 0);
                    for state in 0u64..=fw::KSM_SLOT_STATE_MASK {
                        checks!(fw::ksm_slot_descriptor_matches(expected, expected | state));
                    }
                }
            }
        }

        /* Every software-defined bit [63:5] (kick_gva, reserved, prio, dm) must match. */
        for state in [0u64, 0x0c, fw::KSM_SLOT_STATE_MASK] {
            for bit in 5u32..64 {
                let flipped = (live_expected | state) ^ (1u64 << bit);
                checks!(!fw::ksm_slot_descriptor_matches(live_expected, flipped));
            }
        }

        /* Cross-dm and cross-prio mismatches must still fail even with low-5-bit state. */
        for dm in 0u64..=2 {
            for prio in 0u8..=3 {
                let other = fw::ksm_slot_descriptor(0x70_6060_0000, dm, prio) | 0x0c;
                eqs!(
                    fw::ksm_slot_descriptor_matches(live_expected, other) => (dm == 0 && prio == 2),
                );
            }
        }

        /* Bus-fault, zero, and misaligned expected values must be rejected. */
        checks!(
            !fw::ksm_slot_descriptor_matches(live_expected, 0),
            !fw::ksm_slot_descriptor_matches(live_expected, 0x0c),
            !fw::ksm_slot_descriptor_matches(live_expected, u64::MAX),
            !fw::ksm_slot_descriptor_matches(live_expected | 1, live_expected | 1),
            !fw::ksm_slot_descriptor_matches(live_expected | 0x0c, live_expected | 0x0c),
        );
    }

    #[test]
    fn test_classic_tx_remaining_mask_order() {
        let all = (1u32 << 1) | (1u32 << 0) | (1u32 << 2);
        let render = (1u32 << 1) | (1u32 << 0);
        eqs!(
            // Failure on FS (1) keeps FS, TA, and Compute in strict [1, 0, 2] retry order.
            fw::classic_tx_remaining_mask(all, 1) => all,
            // Failure on TA (0) assumes FS already rang and retries TA + Compute.
            fw::classic_tx_remaining_mask(all, 0) => (1u32 << 0) | (1u32 << 2),
            // Failure on Compute (2) retries only Compute.
            fw::classic_tx_remaining_mask(all, 2) => 1u32 << 2,
            // Render pair failing at FS retries both FS and TA; failing at TA retries only TA.
            fw::classic_tx_remaining_mask(render, 1) => render,
            fw::classic_tx_remaining_mask(render, 0) => 1u32 << 0
        );
    }

    #[test]
    fn test_ksm_program_slot_descriptor_poll_and_fallback() {
        use core::cell::Cell;

        struct MockKsm {
            running: [Cell<u64>; 2],
            clear_hi: Cell<u64>,
            clear_polls_left: Cell<u32>,
            stuck_running: bool,
            mbox_tag: Cell<u64>,
            mbox_takes: bool,
            direct_takes: bool,
            hw_state: u64,
            slot_desc: Cell<u64>,
            select: Cell<u64>,
            direct_writes: Cell<u32>,
            run_sets: Cell<u32>,
            barriers: Cell<u32>,
            delays: Cell<u32>,
            clear_before_mbox: Cell<bool>,
            saw_mbox_write: Cell<bool>,
        }

        impl MockKsm {
            fn new(
                running: [u64; 2], clear_polls_left: u32, stuck_running: bool, mbox_takes: bool,
                direct_takes: bool, hw_state: u64, initial_desc: u64,
            ) -> Self {
                Self {
                    running: [Cell::new(running[0]), Cell::new(running[1])],
                    clear_hi: Cell::new(0),
                    clear_polls_left: Cell::new(clear_polls_left),
                    stuck_running,
                    mbox_tag: Cell::new(0),
                    mbox_takes,
                    direct_takes,
                    hw_state,
                    slot_desc: Cell::new(initial_desc),
                    select: Cell::new(u64::MAX),
                    direct_writes: Cell::new(0),
                    run_sets: Cell::new(0),
                    barriers: Cell::new(0),
                    delays: Cell::new(0),
                    clear_before_mbox: Cell::new(false),
                    saw_mbox_write: Cell::new(false),
                }
            }

            fn run(&self, qid: u32, desc: u64) -> core::result::Result<(), u64> {
                let desc_tag = regs::KSM_SLOT_DESCRIPTOR | regs::KSM_MAILBOX_FLAGS
                    | (u64::from(qid) << 43);
                fw::ksm_program_slot_descriptor(
                    qid,
                    desc,
                    |off| {
                        if off == regs::KSM_RUNNING[0] {
                            self.running[0].get()
                        } else if off == regs::KSM_RUNNING[1] {
                            self.running[1].get()
                        } else if off == regs::KSM_MAILBOX_DATA {
                            if self.mbox_tag.get() == desc_tag {
                                self.slot_desc.get()
                            } else {
                                0
                            }
                        } else if off == regs::KSM_SLOT_DESCRIPTOR as usize {
                            self.slot_desc.get()
                        } else {
                            0
                        }
                    },
                    |off, val| {
                        if off == regs::KSM_RUN_CLEAR + 8 {
                            self.clear_hi.set(val);
                        } else if off == regs::KSM_RUN_CLEAR {
                            if !self.saw_mbox_write.get() {
                                self.clear_before_mbox.set(true);
                            }
                            if !self.stuck_running && self.clear_polls_left.get() == 0 {
                                self.running[0].set(self.running[0].get() & !val);
                                self.running[1].set(self.running[1].get() & !self.clear_hi.get());
                            }
                        } else if off == regs::KSM_MAILBOX_TAG {
                            self.mbox_tag.set(val);
                        } else if off == regs::KSM_MAILBOX_DATA {
                            self.saw_mbox_write.set(true);
                            if self.mbox_tag.get() == desc_tag && self.mbox_takes {
                                self.slot_desc.set(val | self.hw_state);
                            }
                        } else if off == regs::KSM_SELECT {
                            self.select.set(val);
                        } else if off == regs::KSM_SLOT_DESCRIPTOR as usize {
                            self.direct_writes.set(self.direct_writes.get() + 1);
                            if self.direct_takes {
                                self.slot_desc.set(val | self.hw_state);
                            }
                        } else if off == regs::KSM_RUN_SET + 8 {
                            self.running[1].set(self.running[1].get() | val);
                        } else if off == regs::KSM_RUN_SET {
                            self.run_sets.set(self.run_sets.get() + 1);
                            self.running[0].set(self.running[0].get() | val);
                        }
                    },
                    || self.barriers.set(self.barriers.get() + 1),
                    || {
                        self.delays.set(self.delays.get() + 1);
                        let left = self.clear_polls_left.get();
                        if !self.stuck_running && left > 0 {
                            self.clear_polls_left.set(left - 1);
                            if left == 1 {
                                self.running[0].set(0);
                                self.running[1].set(0);
                            }
                        }
                    },
                )
            }
        }

        let desc = fw::ksm_slot_descriptor(0x70_6060_0000, 0, 2);

        /* 1. Running slot stops after 3 us poll; mailbox readback retains 0x0c and succeeds. */
        let m1 = MockKsm::new([1u64 << 6, 0], 3, false, true, true, 0x0c, desc | 0x0c);
        checks!(m1.run(6, desc).is_ok(), m1.clear_before_mbox.get());
        eqs!(
            m1.delays.get() => 3,
            m1.barriers.get() => 2,
            m1.direct_writes.get() => 0,
            m1.run_sets.get() => 1,
            m1.running[0].get() => 1u64 << 6,
        );

        /* 2. Mailbox ignored -> direct KSM_SELECT fallback accepts descriptor | 0x0c. */
        let m2 = MockKsm::new([0, 0], 0, false, false, true, 0x0c, 0);
        checks!(m2.run(6, desc).is_ok());
        eqs!(
            m2.select.get() => 6,
            m2.direct_writes.get() => 1,
            m2.run_sets.get() => 1,
            m2.running[0].get() => 1u64 << 6,
        );

        /* 3. Genuine refusal (upper bits wrong) returns Err(readback) without KSM_RUN_SET. */
        let wrong = (desc ^ (1u64 << 5)) | 0x0c;
        let m3 = MockKsm::new([0, 0], 0, false, false, false, 0x0c, wrong);
        eqs!(m3.run(6, desc) => Err(wrong), m3.direct_writes.get() => 1, m3.run_sets.get() => 0);

        /* 4. High qid >= 64 with stuck KSM_RUNNING bounds poll to KSM_RUN_CLEAR_POLL_US. */
        let m4 = MockKsm::new([0, 1u64 << 6], 0, true, true, true, 0x0c, 0);
        checks!(m4.run(70, desc).is_ok());
        eqs!(
            m4.clear_hi.get() => 1u64 << 6,
            m4.delays.get() => fw::KSM_RUN_CLEAR_POLL_US,
            m4.barriers.get() => 2,
            m4.run_sets.get() => 0,
        );
    }
}
