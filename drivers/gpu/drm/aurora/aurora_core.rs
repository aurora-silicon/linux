// SPDX-License-Identifier: GPL-2.0-only

//! Clean-slate, lean, lock-minimal Rust DRM GPU driver for Apple Silicon AGX
//! (G15S, G16G, G16S, G17P, G17S, and G17C).

mod abi;
mod admission;
mod chip;
mod cmd;
mod driver;
mod fence;
mod file;
mod fw;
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
            description: "Soft fault mode (0=disabled, 1=enabled, 2=auto: enabled on G16+)",
        },
        hang_timeout_ms: u32 {
            default: 5000,
            description: "Hardware hang timeout in milliseconds",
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

    /// The value of `$e`, an `Option` or a `Result`. Without one the case fails through KUnit's
    /// assertion, which ends it, instead of panicking the kernel; outside a KUnit task the
    /// failure is logged and the enclosing case, closure or helper returns its default.
    macro_rules! ok {
        ($e:expr) => {
            match Value::value($e) {
                Some(v) => v,
                None => {
                    let has_value = false;
                    kernel::kunit_assert!("aurora_gpu", c"aurora_core.rs", 0, has_value);
                    return Default::default();
                }
            }
        };
    }

    /// What `ok!` takes a value from.
    trait Value<T> {
        fn value(self) -> Option<T>;
    }

    impl<T> Value<T> for Option<T> {
        fn value(self) -> Option<T> {
            self
        }
    }

    impl<T, E> Value<T> for Result<T, E> {
        fn value(self) -> Option<T> {
            self.ok()
        }
    }

    #[test]
    fn test_sksm_event_consumer() {
        #[repr(align(8))]
        struct Slot(abi::FwEventRecord);

        let words = core::array::from_fn(|i| 0x1234_0000 + i as u32);
        let mut slot = Slot(abi::FwEventRecord {
            tag: abi::EVENT_TAG_FAULT.to_le(),
            words: words.map(u32::to_le),
        });
        let mut cons = 255u32;
        let mut consumer = cons.to_le();
        // SAFETY: this test owns the aligned, initialized slot and cursor.
        let event =
            ok!(unsafe { fw::take_event(&slot.0, &mut consumer, &mut cons, false, |_| true) });
        assert_eq!(u32::from_le(consumer), 0);
        assert_eq!(cons, 0);
        /* Firmware can overwrite the slot before dispatch, including the final word. */
        slot.0.tag = abi::EVENT_TAG_STAMP.to_le();
        slot.0.words = [0; 17];
        assert_eq!(event, (abi::EVENT_TAG_FAULT, words));
        // SAFETY: the new record is complete and the test still owns both objects.
        let stamp =
            ok!(unsafe { fw::take_event(&slot.0, &mut consumer, &mut cons, false, |_| true) });
        assert_eq!(stamp, (abi::EVENT_TAG_STAMP, [0; 17]));
        assert_eq!(u32::from_le(consumer), 1);
        assert_eq!(cons, 1);

        /* Classic advances locally and leaves publication to the end of the batch. */
        // SAFETY: same initialized test slot and cursor.
        let classic =
            ok!(unsafe { fw::take_event(&slot.0, &mut consumer, &mut cons, true, |_| true) });
        assert_eq!(classic, stamp);
        assert_eq!(cons, 2);
        assert_eq!(u32::from_le(consumer), 1);
    }

    #[test]
    fn test_devctl_release_only_progress() {
        let (mut prod, mut posted) = (1, 1);
        for expected in 2..=16 {
            let fence = fw::devctl_fence(posted);
            let cons = prod;
            (prod, posted) = ok!(fw::devctl_try_advance(prod, cons, posted));
            assert_eq!(posted, expected);
            assert_eq!(fw::devctl_witnessed(prod, cons, posted), fence - 1);
            assert_eq!(fw::devctl_witnessed(prod, prod, posted), fence);
            assert_eq!(fw::devctl_fence(posted), fence + 1);
        }
    }

    #[test]
    fn test_devctl_release_wrap() {
        let fence = fw::devctl_fence(255);
        let (prod, posted) = ok!(fw::devctl_try_advance(255, 255, 255));
        assert_eq!((prod, posted), (0, 256));
        assert_eq!(fw::devctl_witnessed(prod, 255, posted), 255);
        assert_eq!(fw::devctl_witnessed(prod, 0, posted), fence);
    }

    #[test]
    fn test_devctl_release_full() {
        assert_eq!(fw::devctl_try_advance(255, 256, 255), Err(EBUSY));
        assert_eq!(fw::devctl_try_advance(1, 2, 257), Err(EBUSY));
    }

    #[test]
    fn test_ctx_return_mark() {
        let mark = queue::CtxReturnMark::new();
        mark.note_released(7);
        assert_eq!(mark.fence(|| 10), 0);
        mark.expose();
        assert_eq!(mark.fence(|| 10), 10);
        mark.note_released(8);
        assert_eq!(mark.fence(|| 11), 8);
        mark.note_retained();
        mark.expose();
        mark.note_released(9);
        assert_eq!(mark.fence(|| 12), 12);

        for (witness, expected) in [(0, 1), (u64::MAX, u64::MAX - 2)] {
            let mark = queue::CtxReturnMark::new();
            mark.expose();
            mark.note_released(witness);
            assert_eq!(mark.fence(|| 99), expected);
        }
    }

    #[test]
    fn test_render_qrec_ptes() {
        let g17p = ok!(chip::lookup_by_id(0x8140));
        assert_eq!(chip::PAGE_SIZE, 0x4000);
        assert_eq!(fw::SKSM_RENDER_QUEUE_SIZE, 7 * chip::PAGE_SIZE);
        let base = 0x1_0000_0000;
        let pages: [u64; 7] = core::array::from_fn(|i| 0x4000_0000 + i as u64 * 0x4000);
        let m5 = chip::CHIPS.iter().filter(|s| s.is_m5_family());
        for spec in Iterator::chain(core::iter::once(g17p), m5) {
            let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
            ok!(pt.map_fw_pages_with(base, &pages, |i| fw::render_queue_pte(spec, i)));
            for (i, phys) in pages.into_iter().enumerate() {
                let expected = if spec.chip_id == 0x8140 && !spec.is_m5_family() && i < 2 {
                    uat::PTE_FW_CACHED_RW
                } else {
                    uat::PTE_FW_SHARED_RW
                };
                assert_eq!(
                    pt.lookup(base + i as u64 * 0x4000),
                    uat::encode_fw_pte(phys, expected)
                );
            }
        }
    }

    #[test]
    fn test_cached_qrec_release_fence() {
        let mut pool = fw::FwPoolInner::default();
        let family = CachedFamily::Qrec;
        let fence = fw::devctl_fence(255);
        for poisoned in [true, false] {
            assert!(pool.reserve_cached(family, fw::SKSM_RENDER_QUEUE_SIZE));
            pool.retain(fw::RetainedFwObj::kunit_entry(family, fence, poisoned));
        }
        assert!(pool.take_ctx(u64::MAX).is_none());
        // Even a later release cannot substitute for observing the return fence.
        assert!(pool.take_qrec(fence - 1, fence + 1).is_none());
        // A release before or at the fence, or a later post still in flight, is insufficient.
        assert!(pool.take_qrec(fence + 1, fence - 1).is_none());
        assert!(pool.take_qrec(fence + 1, fence).is_none());
        let (prod, posted) = ok!(fw::devctl_try_advance(0, 0, fence));
        let consumed = fw::devctl_witnessed(prod, prod, posted);
        assert_eq!(ok!(pool.take_qrec(consumed, posted)).kunit_fence(), fence);
        assert!(pool.take_qrec(u64::MAX, u64::MAX).is_none());
        assert_eq!(pool.stats.qrec_retained, 1);
    }

    #[test]
    fn test_cached_qrec_churn() {
        let mut pool = fw::FwPoolInner::default();
        let family = CachedFamily::Qrec;
        let size = fw::SKSM_RENDER_QUEUE_SIZE;
        assert!(pool.reserve_cached(family, size));
        pool.stats.allocated(family, true);
        for cycle in 0..128 {
            let fence = fw::devctl_fence(cycle * 2);
            pool.retain(fw::RetainedFwObj::kunit_entry(family, fence, false));
            assert!(pool.take_qrec(fence, fence).is_none());
            let entry = ok!(pool.take_qrec(fence + 1, fence + 1));
            assert_eq!(entry.kunit_fence(), fence);
            assert_eq!(pool.cached.total_objs, 1);
            assert_eq!(pool.stats.qrec_retained, 0);
        }
        assert_eq!(pool.stats.qrec_fresh, 1);
        assert_eq!(pool.stats.qrec_reused, 128);
        assert_eq!(pool.stats.qrec_uncached, 0);

        // With no flush even a full pool can retain every outstanding object.
        for _ in 1..fw::FW_CACHED_QREC_MAX {
            assert!(pool.reserve_cached(family, size));
        }
        for _ in 0..fw::FW_CACHED_QREC_MAX {
            pool.retain(fw::RetainedFwObj::kunit_entry(family, 300, false));
        }
        assert!(!pool.reserve_cached(family, size));
        assert!(pool.take_qrec(400, 300).is_none());
        assert_eq!(pool.stats.qrec_retained, fw::FW_CACHED_QREC_MAX);
        assert_eq!(pool.cached.desc_bytes, 0);
        assert_eq!(pool.cached.ctx_count, 0);
        pool.cached.mark_released();
        assert!(!pool.reserve_cached(family, size));
        assert!(pool.take_qrec(400, 400).is_none());
    }

    #[test]
    fn test_cached_ctx_churn() {
        let mut pool = fw::FwPoolInner::default();
        for _ in 0..128 {
            let entry = match pool.take_ctx(0) {
                Some(entry) => entry,
                None => {
                    let cached = pool.reserve_cached(CachedFamily::Context, 0xc000);
                    pool.stats.allocated(CachedFamily::Context, cached);
                    assert!(cached);
                    fw::RetainedFwObj::kunit_entry(CachedFamily::Context, 0, false)
                }
            };
            assert_eq!(pool.stats.ctx_retained, 0);
            pool.retain(entry);
            assert_eq!(pool.stats.ctx_retained, 1);
            assert_eq!(pool.cached.ctx_count, 1);
            assert_eq!(pool.cached.total_objs, 1);
        }
        assert_eq!(pool.stats.ctx_fresh, 1);
        assert_eq!(pool.stats.ctx_reused, 127);
        assert_eq!(pool.stats.ctx_uncached, 0);
    }

    #[test]
    fn test_cached_ctx_fence_order() {
        let mut pool = fw::FwPoolInner::default();
        for fence in [12, 10, 9] {
            assert!(pool.reserve_cached(CachedFamily::Context, 0xc000));
            pool.retain(fw::RetainedFwObj::kunit_entry(
                CachedFamily::Context,
                fence,
                false,
            ));
        }
        assert!(pool.take_ctx(8).is_none());
        assert_eq!(pool.stats.ctx_fence_pending, 1);
        // The oldest ready entry wins, even if a newer entry has a lower fence.
        assert_eq!(ok!(pool.take_ctx(10)).kunit_fence(), 10);
        assert_eq!(pool.stats.ctx_fence_pending, 1);
        assert_eq!(ok!(pool.take_ctx(12)).kunit_fence(), 12);
        assert_eq!(ok!(pool.take_ctx(12)).kunit_fence(), 9);
        assert_eq!(pool.cached.total_objs, 3);
        assert_eq!(pool.stats.ctx_retained, 0);
    }

    #[test]
    fn test_cached_ctx_poison() {
        let mut pool = fw::FwPoolInner::default();
        assert!(pool.reserve_cached(CachedFamily::Context, 0xc000));
        let killed = fw::RetainedFwObj::kunit_entry(CachedFamily::Context, 0, true);
        assert_eq!(killed.kunit_fence(), u64::MAX);
        pool.retain(killed);
        assert!(pool.take_ctx(u64::MAX).is_none());
        assert_eq!(pool.stats.ctx_poisoned, 1);
        assert_eq!(pool.stats.ctx_retained, 1);
        assert_eq!(pool.stats.ctx_fence_pending, 0);
    }

    #[test]
    fn test_cached_ctx_excludes_descriptors() {
        let mut pool = fw::FwPoolInner::default();
        // A descriptor of exactly the context size still cannot be reused.
        let cached = pool.reserve_cached(CachedFamily::Descriptor, 0xc000);
        assert!(cached);
        pool.stats.allocated(CachedFamily::Descriptor, cached);
        pool.retain(fw::RetainedFwObj::kunit_entry(
            CachedFamily::Descriptor,
            0,
            false,
        ));
        let cached = pool.reserve_cached(CachedFamily::Descriptor, fw::FW_CACHED_DESC_MAX_BYTES);
        assert!(!cached);
        pool.stats.allocated(CachedFamily::Descriptor, cached);
        assert!(pool.take_ctx(u64::MAX).is_none());
        assert_eq!(pool.stats.desc_fresh, 1);
        assert_eq!(pool.stats.desc_uncached, 1);
        assert_eq!(pool.stats.desc_retained, 1);
        assert_eq!(pool.stats.ctx_reused, 0);
        assert_eq!(pool.stats.ctx_uncached, 0);
        assert_eq!(pool.cached.ctx_count, 0);
    }

    /// PRIME exports what stock exports (asahi/gem.rs:395, 676-684): a GEM_CREATE object only
    /// when it is not private to its VM. Kernel and user-memory objects are never exportable.
    #[test]
    fn test_gem_export_refuses_vm_private() {
        let private = uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE;
        let writeback = uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_WRITEBACK;
        assert!(gem::user_bo_exportable(0));
        assert!(gem::user_bo_exportable(writeback));
        assert!(!gem::user_bo_exportable(private));
        assert!(!gem::user_bo_exportable(private | writeback));
    }

    /// The J714s's integ-2 watchdog row (2026-12-10, results 20261210T112809Z): each M5 restart's
    /// event words (`fw event tag=4 w=[..]`, the generation's two words, then the stamp) and the
    /// queues it found, as `m5_restart_blame` names them. The recovery records beside them
    /// (reason, slots walked, slot mask) are only logged, as stock logs them, and steer nothing.
    /// A blamed render pair with work in flight is a suspect now, no longer guilty at once: the
    /// progress rule convicts it only when it was a suspect at the previous restart too.
    #[test]
    fn test_m5_restart_blame() {
        use fw::{m5_restart_blame, progress_verdict, restart_blamed_qid, M5Blame, Progress};
        const NONE: u32 = u32::MAX;
        /* render-alone, gen 1, w=[0x0,0x0,0x7,0x0], record reason 0, slots walked 1, slot mask
         * 0x2: the hang client (asid 8) alone, its render pair 6/7 in flight. A suspect, and a
         * first one: collateral; its next restart convicts it (integ-2 convicted it here). */
        let alone = [(7, 6, 8, 1usize), (35, NONE, 8, 0)];
        assert_eq!(restart_blamed_qid(0x7), 7);
        assert_eq!(m5_restart_blame(7, alone), M5Blame::Render(8));
        assert_eq!(
            progress_verdict([(8, false, false)]),
            Some(Progress {
                suspects: 1 << 8,
                guilty: 0,
                failed: 0,
            })
        );
        assert_eq!(
            progress_verdict([(8, true, false)]),
            Some(Progress {
                suspects: 1 << 8,
                guilty: 1 << 8,
                failed: 0,
            })
        );
        /* render-shared: the innocent (asid 8) started first, on compute QIDs 35-37 and pair
         * 6/7; the hang client (asid 9) 3 s later, on compute QID 38 and pair 8/9. */
        let shared = [
            (35, NONE, 8, 1usize),
            (36, NONE, 8, 1),
            (37, NONE, 8, 1),
            (7, 6, 8, 1),
            (38, NONE, 9, 0),
            (9, 8, 9, 1),
        ];
        /* gen 2, w=[0x1,0x0,0x24,0x0], record reason 2, slots walked 3, slot mask 0x441: the
         * firmware blamed the innocent's compute QID 36. A restart fails no compute command and
         * the blame makes nobody a suspect, so the innocent keeps its device (integ-2 failed its
         * VM here). Pairs running then are first suspects: nobody is convicted. */
        assert_eq!(restart_blamed_qid(0x24), 36);
        assert_eq!(m5_restart_blame(36, shared), M5Blame::Compute);
        assert_eq!(
            progress_verdict([(8, false, false), (9, false, false)]).map(|p| p.guilty),
            Some(0)
        );
        /* gen 3, w=[0x2,0x0,0x9,0x0], record reason 2, slots walked 1, slot mask 0x2: the hang
         * client's render, in flight, by its 3D or its TA QID: a suspect. */
        assert_eq!(restart_blamed_qid(0x9), 9);
        assert_eq!(m5_restart_blame(9, shared), M5Blame::Render(9));
        assert_eq!(m5_restart_blame(8, shared), M5Blame::Render(9));
        /* A blamed render with nothing in flight, a QID nobody holds, and a restart that names
         * no queue (stamp -1) or an impossible one: no suspect. */
        assert_eq!(m5_restart_blame(9, [(9, 8, 9, 0usize)]), M5Blame::Idle);
        assert_eq!(m5_restart_blame(40, shared), M5Blame::Unowned);
        assert_eq!(restart_blamed_qid(u32::MAX), -1);
        assert_eq!(restart_blamed_qid(128), -1);
        assert_eq!(m5_restart_blame(-1, shared), M5Blame::Unowned);
        /* A compute slot's TA QID is u32::MAX: a restart naming no queue never matches one. */
        assert_eq!(
            m5_restart_blame(restart_blamed_qid(u32::MAX), shared),
            M5Blame::Unowned
        );
    }

    /// The J714s's integ-7 watchdog row (2026-12-10, results 20261210T164847Z), render-shared:
    /// the innocent client (asid 8) started first, on compute QIDs 40-42 and render pair 6/7;
    /// the hang client (asid 9) at 215.6 s, on compute QID 43 and pair 8/9 (the verdicts placed
    /// QIDs 6 and 9 in their VMs). Gen 2, `w=[0x1,0x0,0x6,0x0]`, record reason 0, slots walked
    /// 2, slot word 0x2c6e, slot mask 0x3: the firmware blamed the innocent's TA queue 6, its
    /// frames in flight, while the hang client's render, submitted 60 ms before, was in flight
    /// too (the restart discarded it). integ-7 convicted the innocent there. Gen 3,
    /// `w=[0x2,0x0,0x9,0x0]`, reason 0, slots walked 1, slot word 0x2c93, slot mask 0x2: the
    /// hang client's 3D queue 9, its resubmitted hang in flight. The log has no M5 pass records:
    /// the running render's words, `[tiler start, tiler end, fragment start, fragment end]`, are
    /// `test_fw_times_charge_engine_time`'s with the fragment end unwritten.
    #[test]
    fn test_m5_progress_rule_j714s_integ7() {
        use fence::FwTimes;
        use fw::{m5_restart_blame, progress_verdict, restart_blamed_qid, M5Blame, Progress};
        const NONE: u32 = u32::MAX;
        let freq = fence::COMMAND_TIMESTAMP_HZ;
        let new_slot = |qid| {
            kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(qid, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            )
        };
        let (inn, hang) = (ok!(new_slot(7)), ok!(new_slot(9)));
        let push = |slot: &fence::StampSlot, p: *const u64| {
            Value::value(slot.push_full(
                &mut Value::value(slot.prepare(false))?,
                None,
                FwTimes::M5Render(p),
            ))
        };
        let queues = |inn: usize, hang: usize| {
            [
                (40, NONE, 8, 1usize),
                (41, NONE, 8, 1),
                (42, NONE, 8, 1),
                (7, 6, 8, inn),
                (43, NONE, 9, 1),
                (9, 8, 9, hang),
            ]
        };
        let queued: [u64; 4] = [0, 0, 0, 0];
        let running: [u64; 4] = [5000, 0, 6000, 0];
        let done: [u64; 4] = [5000, 0, 6000, 6000 + freq];
        /* Gen 2: the innocent's frame waits, blamed; the hang runs. Both are first suspects. */
        let (_i1, _) = ok!(push(&inn, queued.as_ptr()));
        let (_h1, _) = ok!(push(&hang, running.as_ptr()));
        assert_eq!(restart_blamed_qid(0x6), 6);
        assert_eq!(
            m5_restart_blame(6, queues(inn.in_flight(), hang.in_flight())),
            M5Blame::Render(8)
        );
        assert_eq!(
            (inn.running_start(), hang.running_start()),
            (None, Some(5000))
        );
        let v2 = progress_verdict([
            (8, inn.running_before(2), inn.vm_failed()),
            (9, hang.running_before(2), hang.vm_failed()),
        ]);
        let both = (1u64 << 8) | (1u64 << 9);
        assert_eq!(
            v2,
            Some(Progress {
                suspects: both,
                guilty: 0,
                failed: 0,
            })
        );
        inn.note_running(2);
        hang.note_running(2);
        /* The restart cancels both VMs' work in flight, as before; the innocent's next frame
         * runs to its end and retires, and the hang client submits its hang again. */
        inn.abort_all(ECANCELED);
        hang.abort_all(ECANCELED);
        let (_i2, si2) = ok!(push(&inn, done.as_ptr()));
        assert_eq!(inn.retire_hardirq(si2, 1), 1);
        let (_i3, _) = ok!(push(&inn, running.as_ptr()));
        let (_h2, _) = ok!(push(&hang, running.as_ptr()));
        /* Gen 3: the hang's pair is a suspect again with nothing retired: guilty. The innocent's
         * running pair retired a frame since: collateral again. */
        assert_eq!(restart_blamed_qid(0x9), 9);
        assert_eq!(
            m5_restart_blame(9, queues(inn.in_flight(), hang.in_flight())),
            M5Blame::Render(9)
        );
        let v3 = progress_verdict([
            (8, inn.running_before(3), inn.vm_failed()),
            (9, hang.running_before(3), hang.vm_failed()),
        ]);
        assert_eq!(
            v3,
            Some(Progress {
                suspects: both,
                guilty: 1 << 9,
                failed: 0,
            })
        );
        /* Had the hang's render not started by gen 2 (neither running nor blamed), gen 3 would
         * have been its first suspicion: collateral, convicted at its next restart. */
        let late = ok!(new_slot(9));
        let (_l1, _) = ok!(push(&late, queued.as_ptr()));
        assert!(late.running_start().is_none());
        late.abort_all(ECANCELED);
        let (_l2, _) = ok!(push(&late, running.as_ptr()));
        assert!(!late.running_before(3));
        late.note_running(3);
        assert!(late.running_before(4));
    }

    #[test]
    fn test_chip_table_coverage() {
        /* The families of driver.rs `OF_TABLE`; T6050 has three boards, T8140 has 26.6.2 and 27.2. */
        assert_eq!(chip::CHIPS.len(), 8);
        for id in [0x6030, 0x8132, 0x6040, 0x8140, 0x6050] {
            assert!(chip::lookup_by_id(id).is_some());
        }
        assert!(chip::lookup_by_id(0x8103).is_none());
        assert_eq!(ok!(chip::lookup_by_id(0x6050)).gpu_variant, 'S' as u32);

        /* T6050 boards by ID register (stock hw/t6050.rs `config`): family 0xb, variant 3 (M5
         * Pro) or 4 (M5 Max) on one die, variant 6 (M5 Ultra) on two. */
        /* id and counts as a J714s reads them (lean kit probe log). */
        let pro = ok!(chip::select_t6050(0x0b03_1100, 0x0011_020a));
        assert_eq!(pro.gpu_variant, 'S' as u32);
        assert!(core::ptr::eq(ok!(pro.m5), &chip::M5_J714));
        let max = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
        assert_eq!((max.chip_id, max.gpu_variant), (0x6050, 'C' as u32));
        assert!(core::ptr::eq(ok!(max.m5), &chip::M5_J716C));
        let ultra = ok!(chip::select_t6050(0x0b06_1100, 0x0002_040a));
        assert_eq!((ultra.chip_id, ultra.gpu_variant), (0x6050, 'D' as u32));
        assert!(core::ptr::eq(ok!(ultra.m5), &chip::M5_J775D));
        assert!(ok!(ultra.m5).g17d_forms);

        /* Querying another spec must not depend on the board selected at probe. */
        let compute = |spec: &chip::ChipSpec| {
            (
                spec.compute_channels(),
                spec.firmware_cross_waits(),
                spec.compute_visible_completion(),
                spec.firmware_render_cross_waits(),
            )
        };
        assert_eq!(compute(pro), (3, true, true, true));
        assert_eq!(compute(max), (1, true, true, true));
        assert_eq!(compute(ultra), (1, false, false, false));
        for spec in chip::CHIPS.iter().filter(|spec| spec.m5.is_none()) {
            assert_eq!(compute(spec), (1, !spec.is_classic(), false, false));
        }

        assert!(chip::select_t6050(0x0b06_1100, 0x0001_040a).is_none());
        assert!(chip::select_t6050(0x0b04_1100, 0x0002_040a).is_none());
        assert!(chip::select_t6050(0x0a04_1100, 0x0001_040a).is_none());

        let m3p = ok!(chip::lookup_by_id(0x6030));
        assert!(m3p.vm_start <= 0x1_0000_0000);
    }

    /// A CS/AFR loader table for [`m5_board_rows`]: its frequencies, core voltages (one cell a
    /// lane) and SRAM floor (µV).
    type AuxTable<'a> = (&'a [u64], &'a [[u32; chip::M5_PERF_TABLES]], u32);

    /// `with_loader_voltages` on the M5 Max over the main table `hz`, `core`, `sram`, `cells`
    /// and, where `aux` gives one, the CS/AFR table of one lane, all µV.
    fn m5_max_rows(
        hz: &[u64],
        core: &[[u32; chip::M5_PERF_TABLES]],
        sram: &[[u32; chip::M5_PERF_TABLES]],
        cells: &[u32],
        aux: Option<AuxTable<'_>>,
    ) -> Option<chip::M5PerfRows> {
        m5_board_rows(&chip::M5_J716C, 1, hz, core, sram, cells, aux)
    }

    /// `with_loader_voltages` on `board` over the main table `hz`, `core`, `sram`, `cells` (as
    /// many SRAM cells a state as the board has tables) and, where `aux` gives one, the CS/AFR
    /// table with `aux_lanes` core cells a state, all µV.
    fn m5_board_rows(
        board: &chip::M5Board,
        aux_lanes: u32,
        hz: &[u64],
        core: &[[u32; chip::M5_PERF_TABLES]],
        sram: &[[u32; chip::M5_PERF_TABLES]],
        cells: &[u32],
        aux: Option<AuxTable<'_>>,
    ) -> Option<chip::M5PerfRows> {
        let sram_cells = [board.perf_tables as u32; 14];
        let aux_cells = [aux_lanes; 14];
        let aux_zero = [[0u32; chip::M5_PERF_TABLES]; 14];
        let main = chip::LoaderOpps {
            hz,
            core_uv: core,
            sram_uv: sram,
            cells,
            sram_cells: &*ok!(sram_cells.get(..cells.len())),
        };
        static NO_SRAM_CELLS: [u32; 14] = [0; 14];
        let aux = match aux {
            Some((hz, core, floor)) => {
                let n = hz.len();
                Some((
                    chip::LoaderOpps {
                        hz,
                        core_uv: core,
                        sram_uv: &*ok!(aux_zero.get(..n)),
                        cells: &*ok!(aux_cells.get(..n)),
                        sram_cells: &*ok!(NO_SRAM_CELLS.get(..n)),
                    },
                    floor,
                ))
            }
            None => None,
        };
        Some(chip::M5PerfRows::with_loader_voltages(
            board,
            board.perf_states?,
            main,
            aux,
        ))
    }

    #[test]
    fn test_m5_max_loader_voltages() {
        let board = &chip::M5_J716C;
        let table = ok!(board.perf_states);
        let aux_table = ok!(board.aux_perf_states);
        let mut hz = [0u64; 14];
        let mut core = [[0u32; chip::M5_PERF_TABLES]; 14];
        let mut sram = [[0u32; chip::M5_PERF_TABLES]; 14];
        let mut cells = [4u32; 14];
        let mut aux_hz = [0u64; 14];
        let mut aux_core = [[0u32; chip::M5_PERF_TABLES]; 14];
        /* The DT's zero placeholders: the board's tables, both domains'. */
        let r = ok!(m5_max_rows(&hz, &core, &sram, &cells, None));
        assert_eq!(r.loader, Err(chip::LoaderOppError::NotFilled));
        assert_eq!((r.states, r.aux), (*table, Some(*aux_table)));
        /* A filled table: this part's voltages, here 5 mV above the board's on table 2, and its
         * CS/AFR states, 10 mV above the board's at state 12. */
        for (i, st) in table.iter().enumerate() {
            *ok!(hz.get_mut(i)) = u64::from(st.0) * 1_000_000;
            for t in 0..4 {
                *ok!((*ok!(core.get_mut(i))).get_mut(t)) =
                    *ok!(st.1.get(t)) * 1000 + if t == 2 { 5000 } else { 0 };
                *ok!((*ok!(sram.get_mut(i))).get_mut(t)) = *ok!(st.2.get(t)) * 1000;
            }
        }
        for (i, st) in aux_table.iter().enumerate() {
            *ok!(aux_hz.get_mut(i)) = u64::from(st.0) * 1_000_000;
            (*ok!(aux_core.get_mut(i)))[0] = st.1[0] * 1000 + if i == 12 { 10_000 } else { 0 };
        }
        let r = ok!(m5_max_rows(
            &hz,
            &core,
            &sram,
            &cells,
            Some((&aux_hz, &aux_core, 775_000)),
        ));
        assert_eq!(r.loader, Ok(15));
        assert_eq!(r.states[5].1, [740, 725, 730, 740, 0, 0, 0, 0]);
        assert_eq!(r.states[13].2, table[13].2);
        /* State 12: 985 mV core, so 985 mV SRAM by the floor rule; the others the board's. */
        assert_eq!(ok!(r.aux)[12], (1578, [985, 0], [985, 0]));
        assert_eq!(ok!(r.aux)[3], aux_table[3]);
        /* No CS/AFR table, a floor that is not whole mV, a CS/AFR state short of a state or
         * 55 mV off: the board's tables whole, both domains'. */
        let r = ok!(m5_max_rows(&hz, &core, &sram, &cells, None));
        assert_eq!(r.loader, Err(chip::LoaderOppError::Shape));
        assert_eq!(r.states, *table);
        let r = ok!(m5_max_rows(
            &hz,
            &core,
            &sram,
            &cells,
            Some((&aux_hz, &aux_core, 775_500)),
        ));
        assert_eq!(r.loader, Err(chip::LoaderOppError::Shape));
        let r = ok!(m5_max_rows(
            &hz,
            &core,
            &sram,
            &cells,
            Some((&aux_hz[..13], &aux_core[..13], 775_000)),
        ));
        assert_eq!(r.loader, Err(chip::LoaderOppError::Shape));
        aux_core[4][0] += 55_000;
        let r = ok!(m5_max_rows(
            &hz,
            &core,
            &sram,
            &cells,
            Some((&aux_hz, &aux_core, 775_000)),
        ));
        assert_eq!(r.loader, Err(chip::LoaderOppError::Voltage(4)));
        assert_eq!((r.states, r.aux), (*table, Some(*aux_table)));
        aux_core[4][0] -= 55_000;
        /* Three cells on a four-table board, a missing state, a frequency that is not the
         * board's, a voltage 55 mV off: the board's tables whole. */
        let full = Some((&aux_hz[..], &aux_core[..], 775_000));
        cells[7] = 3;
        let r = ok!(m5_max_rows(&hz, &core, &sram, &cells, full));
        assert_eq!(r.loader, Err(chip::LoaderOppError::Shape));
        assert_eq!(r.states, *table);
        cells[7] = 4;
        let r = ok!(m5_max_rows(
            &hz[..13],
            &core[..13],
            &sram[..13],
            &cells[..13],
            full
        ));
        assert_eq!(r.loader, Err(chip::LoaderOppError::Shape));
        hz[3] += 1_000_000;
        let r = ok!(m5_max_rows(&hz, &core, &sram, &cells, full));
        assert_eq!(r.loader, Err(chip::LoaderOppError::State(3)));
        assert_eq!(r.states, *table);
        hz[3] -= 1_000_000;
        core[9][1] += 55_000;
        let r = ok!(m5_max_rows(&hz, &core, &sram, &cells, full));
        assert_eq!(r.loader, Err(chip::LoaderOppError::Voltage(9)));
    }

    /// The M5 Ultra's CS/AFR table has a voltage lane per die (stock `J775D_AUX_PERF_STATES`,
    /// g17/fw/m5/initdata.rs:1637-1646): the loader's states are taken lane by lane, a cell a
    /// lane, and anything else keeps the board's tables whole, both domains' (stock
    /// `M5PerfRows::with_loader_voltages`, :1765-1795).
    #[test]
    fn test_m5_ultra_loader_voltages() {
        let board = &chip::M5_J775D;
        let table = ok!(board.perf_states);
        let aux_table = ok!(board.aux_perf_states);
        assert_eq!(chip::aux_lanes(aux_table), 2);
        assert_eq!(chip::aux_lanes(ok!(chip::M5_J716C.aux_perf_states)), 1);
        assert_eq!(aux_table[2], (486, [660, 655], [775, 775]));
        assert_eq!(aux_table[13], (1620, [1075, 1085], [1075, 1085]));
        let mut hz = [0u64; 14];
        let mut core = [[0u32; chip::M5_PERF_TABLES]; 14];
        let mut sram = [[0u32; chip::M5_PERF_TABLES]; 14];
        let cells = [board.perf_tables as u32; 14];
        let mut aux_hz = [0u64; 14];
        let mut aux_core = [[0u32; chip::M5_PERF_TABLES]; 14];
        for (i, st) in table.iter().enumerate() {
            *ok!(hz.get_mut(i)) = u64::from(st.0) * 1_000_000;
            for t in 0..board.perf_tables {
                *ok!((*ok!(core.get_mut(i))).get_mut(t)) = *ok!(st.1.get(t)) * 1000;
                *ok!((*ok!(sram.get_mut(i))).get_mut(t)) = *ok!(st.2.get(t)) * 1000;
            }
        }
        /* The second die's lane 10 mV above the board's at state 11. */
        for (i, st) in aux_table.iter().enumerate() {
            *ok!(aux_hz.get_mut(i)) = u64::from(st.0) * 1_000_000;
            (*ok!(aux_core.get_mut(i)))[0] = st.1[0] * 1000;
            (*ok!(aux_core.get_mut(i)))[1] = st.1[1] * 1000 + if i == 11 { 10_000 } else { 0 };
        }
        let aux = Some((&aux_hz[..], &aux_core[..], 775_000));
        let r = ok!(m5_board_rows(board, 2, &hz, &core, &sram, &cells, aux));
        assert_eq!(r.loader, Ok(1));
        assert_eq!(r.states, *table);
        assert_eq!(ok!(r.aux)[11], (1470, [945, 965], [945, 965]));
        assert_eq!(ok!(r.aux)[6], aux_table[6]);
        /* One cell a state on the two-lane board: the board's tables whole. */
        let r = ok!(m5_board_rows(board, 1, &hz, &core, &sram, &cells, aux));
        assert_eq!(r.loader, Err(chip::LoaderOppError::Shape));
        assert_eq!((r.states, r.aux), (*table, Some(*aux_table)));
        /* The second lane 55 mV off at state 6: the board's tables whole. */
        aux_core[6][1] += 55_000;
        let aux = Some((&aux_hz[..], &aux_core[..], 775_000));
        let r = ok!(m5_board_rows(board, 2, &hz, &core, &sram, &cells, aux));
        assert_eq!(r.loader, Err(chip::LoaderOppError::Voltage(6)));
        assert_eq!((r.states, r.aux), (*table, Some(*aux_table)));
    }

    #[test]
    fn test_m5_submission_history() {
        use fw::m5_history_slot as slot;

        let hz = 1_000_000_000;
        assert_eq!(qos::firmware_time(hz, hz), 24_000_000);
        assert_eq!(slot(1_041_666, hz, 100_000, 4), Some(0));
        assert_eq!(slot(1_041_667, hz, 100_000, 4), Some(1));
        assert_eq!(slot(4_166_667, hz, 100_000, 4), Some(0));
        assert_eq!(slot(25_000, 24_000_000, 100_000, 4), Some(1));
        assert_eq!(slot(25_000, 0, 100_000, 4), None);
        assert_eq!(slot(hz, hz, 0, 4), None);
        assert_eq!(slot(1_041_667, hz, 100_000, 1), None);
    }

    #[test]
    fn test_sksm_ring_ptes() {
        let single = ok!(chip::lookup_by_id(0x6040));
        assert_eq!(
            fw::sksm_ring_ptes(single),
            (uat::PTE_FW_SHARED_RW, uat::PTE_GPU_FW_SHARED_RW)
        );
        assert_eq!(fw::render_queue_pte(single, 0), uat::PTE_FW_SHARED_RW);
        let g17p = ok!(chip::lookup_by_id(0x8140));
        assert_eq!(
            fw::sksm_ring_ptes(g17p),
            (uat::PTE_FW_CACHED_RW, uat::PTE_FW_CACHED_RW)
        );
        for spec in chip::CHIPS.iter().filter(|s| s.is_m5_family()) {
            assert_eq!(
                fw::sksm_ring_ptes(spec),
                (uat::PTE_FW_CACHED_RW, uat::PTE_GPU_FW_SHARED_RW)
            );
        }
    }

    #[test]
    fn test_uat_pte_encoding_and_slc() {
        let rw = uat::encode_user_pte(
            0x4000_0000,
            uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
                | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE
                | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED,
        );
        let ro = uat::encode_user_pte(
            0x4000_0000,
            uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
                | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED,
        );
        let uc = uat::encode_user_pte(
            0x4000_0000,
            uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ,
        );
        /* Cached uses MEMATTR_CACHED = 0 (AttrIndx bits [4:2] == 0) for full SLC bandwidth */
        assert_eq!((rw >> 2) & 7, 0);
        assert_eq!((uc >> 2) & 7, 2);
        /* RW sets UXN (bit 54) and clears PXN (bit 53); RO clears both */
        assert_ne!(rw & (1u64 << 54), 0);
        assert_eq!(ro & (1u64 << 54), 0);
        assert_eq!(ro & (1u64 << 53), 0);
    }

    #[test]
    fn test_ring_wrap_and_decode() {
        let mut buf = [0u8; 256];
        let hdr = uapi::drm_aurora_pkt_hdr {
            type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
            flags: 0,
            size_bytes: (core::mem::size_of::<uapi::drm_aurora_pkt_hdr>()
                + core::mem::size_of::<uapi::drm_aurora_pkt_compute>())
                as u32,
        };
        let body = uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x10_0000_4000,
            cdm_ctrl_stream_end: 0x10_0000_8000,
            ..Default::default()
        };
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let bsz = core::mem::size_of::<uapi::drm_aurora_pkt_compute>();
        let mut pkt = [0u8; 256];
        // SAFETY: POD UAPI structs copied into byte buffer.
        unsafe {
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_pkt_hdr>(&hdr).cast::<u8>(),
                pkt.as_mut_ptr(),
                hsz,
            );
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_pkt_compute>(&body).cast::<u8>(),
                pkt.as_mut_ptr().add(hsz),
                bsz,
            );
        }
        /* Write wrapped across end of 256-byte ring starting at offset 240 */
        let total = hdr.size_bytes as usize;
        for i in 0..total {
            *ok!(buf.get_mut((240 + i) & 255)) = *ok!(pkt.get(i));
        }
        let mut cons = 240u32;
        let mut pkt_buf = [0u8; 256];
        let res = ok!(ring::read_next(
            ring::RingView::from_slice(&buf),
            255,
            &mut cons,
            240 + hdr.size_bytes,
            &mut pkt_buf,
            &ring::RenderLimits::KUNIT,
            None,
        ));
        assert!(res.is_some());
        let (decoded, is_nop) = ok!(res);
        assert!(!is_nop);
        assert_eq!(decoded.compute.cdm_ctrl_stream_base, 0x10_0000_4000);
        assert_eq!(cons, 240 + hdr.size_bytes);
    }

    #[test]
    fn test_cmd_encoders() {
        let mut buf: KVec<u8> = ok!(KVec::with_capacity(0x1000, GFP_KERNEL));
        ok!(buf.resize(0x1000, 0, GFP_KERNEL));
        let p = cmd::ComputeEncodeParams {
            desc_low_va: 0x70_0000_0000,
            desc_fw_va: 0xffff_fc20_0010_0000,
            cdm_base_va: 0x10_0000_4000,
            cdm_end_va: 0x10_0000_8000,
            usc_exec_base: 0x10_0000_0000,
            preempt_va: 0xffff_fc20_0020_0000,
            stamp_va: 0xffff_fc20_0030_0000,
            context_id: 5,
            stamp_val: 0x100,
            event_slot: 15,
            uma_slot: 1,
            ..Default::default()
        };
        cmd::encode_classic_compute(&mut buf, None, &p);
        assert_eq!(
            u32::from_le_bytes([
                *ok!(buf.first()),
                *ok!(buf.get(1)),
                *ok!(buf.get(2)),
                *ok!(buf.get(3))
            ]),
            3
        );
        assert_eq!(
            u32::from_le_bytes([
                *ok!(buf.get(12)),
                *ok!(buf.get(13)),
                *ok!(buf.get(14)),
                *ok!(buf.get(15))
            ]),
            5
        );
    }

    #[test]
    fn test_vm_bind_break_before_make() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let mut breaks = vm::BindBreaks::default();
        let prot = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ;
        let pg = 0x4000;
        let va = 0x200_0000 - pg;
        ok!(pt.prepare(va, 3 * pg));
        assert_eq!(breaks.clear(&mut pt, va, 3 * pg, false), None);
        pt.write_user(va, 3 * pg, prot, |_| 0x4000_0000);
        assert_eq!(breaks.clear(&mut pt, va, 2 * pg, false), Some((va, 2 * pg)));
        assert_eq!(pt.lookup(va), 0);
        assert_eq!(pt.lookup(va + pg), 0);
        assert_ne!(pt.lookup(va + 2 * pg), 0);
        pt.write_user(va, 2 * pg, prot, |_| 0x5000_0000);
        assert_eq!(pt.lookup(va) & uat::PTE_ADDR_MASK, 0x5000_0000);
        assert_eq!(breaks.clear(&mut pt, va, pg, true), None);
        assert_eq!(breaks.clear(&mut pt, va, pg, false), Some((va, pg)));
        assert_eq!(breaks.clear(&mut pt, va, pg, false), None);
    }

    #[test]
    fn test_uat_batch_map_and_unmap() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let prot = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        /* Span across an L3 table boundary (32 MiB = 0x200_0000) */
        let base_va = 0x1ffe_c000u64;
        let pages = [
            0x4000_0000u64,
            0x4000_4000,
            0x4000_8000,
            0x4000_c000,
            0x4001_0000,
            0x4001_4000,
            0x4001_8000,
            0x4001_c000,
        ];
        ok!(pt.map_user_pages(base_va, &pages, prot));
        for (i, &pa) in pages.iter().enumerate() {
            let pte = pt.lookup(base_va + (i as u64) * 16384);
            assert_eq!(pte & uat::PTE_ADDR_MASK, pa);
            assert_eq!((pte >> 2) & 7, 0);
        }
        let unmapped = pt.unmap_range(base_va + 16384, 5 * 16384);
        assert_eq!(unmapped, 5);
        assert_ne!(pt.lookup(base_va), 0);
        assert_eq!(pt.lookup(base_va + 16384), 0);
        assert_eq!(pt.lookup(base_va + 5 * 16384), 0);
        assert_ne!(pt.lookup(base_va + 6 * 16384), 0);
    }

    /// Rewriting GPU-cached user leaves to uncached (`PgTable::reprot_user`) keeps every page and
    /// permission, changes only the cache policy, crosses L2 boundaries, and skips holes.
    #[test]
    fn test_pt_reprot_user_keeps_pages() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let rw = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let cached = rw | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let va = 0x1_0200_0000u64 - 2 * 16384;
        let size = 4 * 16384u64;
        let phys = |i: u64| 0x4000_0000 + i * 16384;
        ok!(pt.prepare(va, size));
        pt.write_user(va, size, cached, |i| phys(i as u64));
        assert_eq!(pt.clear_range(va + 16384, 16384), 1);
        assert_ne!(
            uat::encode_user_pte(phys(0), cached),
            uat::encode_user_pte(phys(0), rw)
        );
        assert_eq!(pt.reprot_user(va, size, rw), 3);
        for i in [0u64, 2, 3] {
            assert_eq!(pt.lookup(va + i * 16384), uat::encode_user_pte(phys(i), rw));
        }
        assert_eq!(pt.lookup(va + 16384), 0);
        assert_eq!(pt.reprot_user(va + size, 16384, rw), 0);
        assert_eq!(pt.reprot_user(0x2_0000_0000, 16384, rw), 0);
        assert_eq!(pt.unmap_range(va, size), 3);
        uat::PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());
    }

    /// `VM_BIND` unmap/overwrite downgrades ONLY overlapping GPU-cached subranges to uncached,
    /// preserving cached PTEs on surviving split pieces and returning `None` (zero extra work) on
    /// uncached or empty/sparse ranges.
    #[test]
    fn test_vm_downgrade_cached_overlaps() {
        const PG: u64 = 0x4000;
        let rw = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let ro = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ;
        let cached_rw = rw | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let cached_ro = ro | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let mut maps = vm::Mappings::new();
        ok!(maps.reserve(8, GFP_KERNEL));
        let phys = |i: u64| 0x4000_0000 + i * PG;

        /* Unmapped range: count 0, not cached, downgrade is a no-op. */
        let base = 0x1_0000_0000u64;
        assert_eq!(maps.count_overlapping_cached(base, 8 * PG), (0, false));
        assert_eq!(
            vm::downgrade_cached_range(&mut pt, &mut maps, base, 8 * PG),
            None
        );

        /* Map [0..4 PG) cached RW, [6..8 PG) uncached RW, [10..12 PG) cached RO. */
        ok!(pt.prepare(base, 12 * PG));
        pt.write_user(base, 4 * PG, cached_rw, |i| phys(i as u64));
        maps.insert(
            base,
            vm::VmMapping {
                size: 4 * PG,
                bo_offset: 0,
                prot: cached_rw,
                single_page: false,
                _bo: None,
            },
        );
        pt.write_user(base + 6 * PG, 2 * PG, rw, |i| phys(6 + i as u64));
        maps.insert(
            base + 6 * PG,
            vm::VmMapping {
                size: 2 * PG,
                bo_offset: 0,
                prot: rw,
                single_page: false,
                _bo: None,
            },
        );
        pt.write_user(base + 10 * PG, 2 * PG, cached_ro, |i| phys(10 + i as u64));
        maps.insert(
            base + 10 * PG,
            vm::VmMapping {
                size: 2 * PG,
                bo_offset: 0,
                prot: cached_ro,
                single_page: false,
                _bo: None,
            },
        );

        /* Uncached mapping reports any_cached=false and downgrade returns None. */
        assert_eq!(
            maps.count_overlapping_cached(base + 5 * PG, 4 * PG),
            (1, false)
        );
        assert_eq!(
            vm::downgrade_cached_range(&mut pt, &mut maps, base + 5 * PG, 4 * PG),
            None
        );

        /* Punching a hole [1..3 PG) in cached [0..4 PG) downgrades ONLY [1..3 PG). */
        assert_eq!(maps.count_overlapping_cached(base + PG, 2 * PG), (1, true));
        assert_eq!(
            vm::downgrade_cached_range(&mut pt, &mut maps, base + PG, 2 * PG),
            Some((base + PG, base + 3 * PG))
        );
        assert_eq!(pt.lookup(base), uat::encode_user_pte(phys(0), cached_rw));
        assert_eq!(pt.lookup(base + PG), uat::encode_user_pte(phys(1), rw));
        assert_eq!(pt.lookup(base + 2 * PG), uat::encode_user_pte(phys(2), rw));
        assert_eq!(
            pt.lookup(base + 3 * PG),
            uat::encode_user_pte(phys(3), cached_rw)
        );

        /* Range spanning uncached [6..8 PG) and cached RO [10..12 PG) downgrades only RO to RO. */
        assert_eq!(
            maps.count_overlapping_cached(base + 6 * PG, 5 * PG),
            (2, true)
        );
        assert_eq!(
            vm::downgrade_cached_range(&mut pt, &mut maps, base + 6 * PG, 5 * PG),
            Some((base + 10 * PG, base + 11 * PG))
        );
        assert_eq!(
            pt.lookup(base + 10 * PG),
            uat::encode_user_pte(phys(10), ro)
        );
        assert_eq!(
            pt.lookup(base + 11 * PG),
            uat::encode_user_pte(phys(11), cached_ro)
        );

        assert_eq!(pt.unmap_range(base, 12 * PG), 8);
        uat::PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());
    }

    /// `MAP_ZERO`/`MAP_SCRATCH` over whole 32 MiB slots link one constant table per kind and
    /// write no leaf; a partial slot, or one an op clears in part, gets a table of its own with
    /// the same leaves; clearing a whole slot drops the link and frees nothing; and in a batch an
    /// empty slot an unmap clears in part gets a table first, so a constant write fills it.
    #[test]
    fn test_pt_const_slots() {
        const PG: u64 = 0x4000;
        const SLOT: u64 = 1 << 25;
        let ro = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ;
        let rw = ro | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let zero = uat::encode_user_pte(0x4000_0000, ro);
        let scratch = uat::encode_user_pte(0x4000_4000, rw);
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let base = 0x10_0000_0000u64;
        let size = 2 * SLOT + 2 * PG;
        let before = pt.pt_pages;
        ok!(pt.prepare_const(base, size, uat::CONST_ZERO, zero));
        pt.write_const(base, size, uat::CONST_ZERO);
        /* One L2, the constant table and the third slot's own table. */
        assert_eq!(pt.pt_pages, before + 3);
        let c = pt.l3_dma_of(base);
        assert_ne!(c, 0);
        assert_eq!(pt.l3_dma_of(base + SLOT), c);
        assert_ne!(pt.l3_dma_of(base + 2 * SLOT), c);
        assert_eq!(pt.lookup(base + 5 * PG), zero);
        assert_eq!(pt.lookup(base + 2 * SLOT + PG), zero);
        assert_eq!(pt.lookup(base + 2 * SLOT + 2 * PG), 0);

        /* Clearing part of a constant slot first gives it its own copy. */
        ok!(pt.prepare_clear(base + SLOT + PG, PG, false));
        assert_ne!(pt.l3_dma_of(base + SLOT), c);
        assert_eq!(pt.pt_pages, before + 4);
        assert_eq!(pt.lookup(base + SLOT), zero);
        assert_eq!(pt.clear_range(base + SLOT + PG, PG), 1);
        assert_eq!(pt.lookup(base + SLOT + PG), 0);
        assert_eq!(pt.lookup(base + SLOT + 2 * PG), zero);

        /* A whole constant slot drops its link; nothing is freed. */
        assert_eq!(pt.clear_range(base, SLOT), 2048);
        assert_eq!(pt.l3_dma_of(base), 0);
        assert_eq!(pt.lookup(base), 0);
        pt.reclaim_empty(base, 3 * SLOT);
        assert!(pt.take_freed_pt().is_empty());

        /* Another kind relinks a whole slot; a kind keeps its leaf. */
        ok!(pt.prepare_const(base, SLOT, uat::CONST_SCRATCH, scratch));
        pt.write_const(base, SLOT, uat::CONST_SCRATCH);
        assert_eq!(pt.lookup(base + PG), scratch);
        ok!(pt.prepare_const(base, SLOT, uat::CONST_ZERO, zero));
        pt.write_const(base, SLOT, uat::CONST_ZERO);
        assert_eq!(pt.l3_dma_of(base), c);
        assert!(pt
            .prepare_const(base, SLOT, uat::CONST_ZERO, scratch)
            .is_err());

        /* In a batch, an unmap clearing part of an empty slot owns it first. */
        let b2 = base + 8 * SLOT;
        ok!(pt.prepare_clear(b2 + PG, PG, true));
        let own = pt.l3_dma_of(b2);
        assert_ne!(own, 0);
        ok!(pt.prepare_const(b2, SLOT, uat::CONST_ZERO, zero));
        pt.write_const(b2, SLOT, uat::CONST_ZERO);
        assert_eq!(pt.l3_dma_of(b2), own);
        assert_eq!(pt.clear_range(b2 + PG, PG), 1);
        assert_eq!(pt.lookup(b2), zero);
        assert_eq!(pt.lookup(b2 + PG), 0);

        /* 2048 linked, 2047 and 2 in the second and third slots, 2047 in the fourth. */
        assert_eq!(pt.unmap_range(base, 16 * SLOT), 3 * 2048);
        uat::PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());
    }

    /// The SG cursor a `VM_BIND` map reads its pages through starts within an entry, crosses
    /// entries, resumes between reads, and refuses a range the table does not hold.
    #[test]
    fn test_sg_cursor() {
        assert_eq!(shim::sg_cursor_selftest(), 0);
    }

    #[test]
    fn test_pt_prepare_write_clear_reclaim() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let rw = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        /* Two pages on each side of a 32 MiB L3 boundary: two L3 tables (and one L2). */
        let va = 0x1_0200_0000u64 - 2 * 16384;
        let size = 4 * 16384u64;
        let base = pt.pt_pages;
        ok!(pt.prepare(va, size));
        assert_eq!(pt.pt_pages, base + 3);
        assert_eq!(pt.lookup(va), 0);
        pt.write_user(va, size, rw, |i| 0x4000_0000 + (i as u64) * 16384);
        for i in 0..4u64 {
            assert_eq!(
                pt.lookup(va + i * 16384) & uat::PTE_ADDR_MASK,
                0x4000_0000 + i * 16384
            );
        }
        /* Clearing keeps the tables: a later op of the same batch may write into them. */
        assert_eq!(pt.clear_range(va, size), 4);
        assert_eq!(pt.pt_pages, base + 3);
        pt.write_user(va, 16384, rw, |_| 0x5000_0000);
        assert_eq!(pt.lookup(va) & uat::PTE_ADDR_MASK, 0x5000_0000);
        /* Only the table that maps nothing is reclaimed, and only once asked. */
        pt.reclaim_empty(va, size);
        assert_eq!(pt.pt_pages, base + 2);
        let freed = pt.take_freed_pt();
        assert_eq!(freed.len(), 1);
        uat::PgTable::free_pt_pages(core::ptr::null_mut(), freed);
        assert_ne!(pt.lookup(va), 0);
        assert_eq!(pt.unmap_range(va, size), 1);
        assert_eq!(pt.pt_pages, base + 1);
        uat::PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());

        /* A client VM keeps its emptied tables for the next map, zeroed and clean. */
        let mut pt = ok!(uat::PgTable::new_user(core::ptr::null_mut()));
        ok!(pt.prepare(va, size));
        pt.write_user(va, size, rw, |i| 0x4000_0000 + (i as u64) * 16384);
        let tables = pt.pt_pages;
        assert_eq!(pt.unmap_range(va, size), 4);
        let freed = pt.take_freed_pt();
        assert_eq!(freed.len(), 2);
        let kept: [u64; 2] = [ok!(freed.first()).1, ok!(freed.get(1)).1];
        assert!(pt.keep_spare(freed).is_empty());
        assert_eq!(pt.pt_pages, tables - 2);
        ok!(pt.prepare(va, size));
        assert_eq!(pt.pt_pages, tables);
        assert_eq!(pt.lookup(va), 0);
        pt.write_user(va, size, rw, |_| 0x5000_0000);
        assert_eq!(pt.lookup(va + 3 * 16384) & uat::PTE_ADDR_MASK, 0x5000_0000);
        assert!(kept.contains(&pt.l3_dma_of(va)));
        assert_eq!(pt.unmap_range(va, size), 4);
        let freed = pt.take_freed_pt();
        assert!(pt.keep_spare(freed).is_empty());
    }

    #[test]
    fn test_vm_mapping_trim_and_split() {
        const PG: u64 = 0x4000;
        let rw = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let mk = |size: u64, bo_offset: u64, single_page: bool| vm::VmMapping {
            size,
            bo_offset,
            prot: rw,
            single_page,
            _bo: None,
        };
        let mut maps = vm::Mappings::new();
        let mut dead: KVVec<kernel::sync::aref::ARef<gem::AuroraBo>> = KVVec::new();
        /* Callers reserve the nodes; clearing and inserting never allocate. */
        ok!(maps.reserve(8, GFP_KERNEL));
        maps.insert(4 * PG, mk(16 * PG, 0, false));
        maps.insert(24 * PG, mk(8 * PG, 0, false));
        let span = |m: Option<(u64, &vm::VmMapping)>| m.map(|(s, m)| (s, m.size, m.bo_offset));
        assert_eq!(span(maps.find(4 * PG)), Some((4 * PG, 16 * PG, 0)));
        assert_eq!(span(maps.find(20 * PG - 8)), Some((4 * PG, 16 * PG, 0)));
        assert!(maps.find(20 * PG).is_none());
        assert!(maps.find(4 * PG - 8).is_none());
        assert!(maps.find(32 * PG).is_none());
        /* A range overlapping nothing changes nothing. */
        assert_eq!(maps.count_overlapping(36 * PG, 4 * PG), 0);
        assert!(!maps.clear(36 * PG, 4 * PG, &mut dead));
        /* A hole in the middle splits the first mapping; the right part keeps its BO offset. */
        assert_eq!(maps.count_overlapping(8 * PG, 4 * PG), 1);
        assert!(maps.clear(8 * PG, 4 * PG, &mut dead));
        assert_eq!(span(maps.find(4 * PG)), Some((4 * PG, 4 * PG, 0)));
        assert_eq!(span(maps.find(12 * PG)), Some((12 * PG, 8 * PG, 8 * PG)));
        /* Remove one mapping whole and trim the front of the next one. */
        assert_eq!(maps.count_overlapping(12 * PG, 16 * PG), 2);
        assert!(maps.clear(12 * PG, 16 * PG, &mut dead));
        assert!(maps.find(12 * PG).is_none());
        assert_eq!(span(maps.find(28 * PG)), Some((28 * PG, 4 * PG, 4 * PG)));
        /* Trim the back of the first mapping. */
        assert!(maps.clear(6 * PG, 2 * PG, &mut dead));
        assert_eq!(span(maps.find(4 * PG)), Some((4 * PG, 2 * PG, 0)));
        /* A single-page mapping keeps its one page in every part. */
        maps.insert(40 * PG, mk(8 * PG, 3 * PG, true));
        assert!(maps.clear(42 * PG, PG, &mut dead));
        assert_eq!(span(maps.find(43 * PG)), Some((43 * PG, 5 * PG, 3 * PG)));
        assert!(maps.clear(0, 64 * PG, &mut dead));
        assert!(maps.is_empty());
        /* None of these mappings held a BO. */
        assert!(dead.is_empty());
    }

    #[test]
    fn test_vm_mappings_match_page_model() {
        const PG: u64 = 0x4000;
        const PAGES: usize = 96;
        /* Per page: the id of the mapping that holds it and its offset in the mapping's BO. */
        let mut model = [None::<(u32, u64)>; PAGES];
        let mut maps = vm::Mappings::new();
        let mut dead: KVVec<kernel::sync::aref::ARef<gem::AuroraBo>> = KVVec::new();
        let mut seed = 0x2545_f491_4f6c_dd1du64;
        let mut rand = |n: u64| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed % n
        };
        for id in 1..=3000u32 {
            let first = rand(PAGES as u64);
            let len = 1 + rand((PAGES as u64 - first).min(24));
            let (va, size) = (first * PG, len * PG);
            let removable = maps.count_overlapping(va, size);
            let covered = (first..first + len).any(|p| (*ok!(model.get(p as usize))).is_some());
            let overlaps = removable != 0;
            assert_eq!(overlaps, covered);
            ok!(dead.reserve(removable + 2, GFP_KERNEL));
            ok!(maps.reserve(2, GFP_KERNEL));
            assert_eq!(maps.clear(va, size, &mut dead), covered);
            for p in first..first + len {
                *ok!(model.get_mut(p as usize)) = None;
            }
            if rand(3) != 0 {
                let bo_offset = rand(64) * PG;
                maps.insert(
                    va,
                    vm::VmMapping {
                        size,
                        bo_offset,
                        prot: id,
                        single_page: false,
                        _bo: None,
                    },
                );
                for p in first..first + len {
                    *ok!(model.get_mut(p as usize)) = Some((id, bo_offset + (p - first) * PG));
                }
            }
            maps.trim();
        }
        for (p, want) in model.iter().enumerate() {
            let va = p as u64 * PG;
            let got = maps
                .find(va + 8)
                .map(|(s, m)| (m.prot, m.bo_offset + (va - s)));
            assert_eq!(got, *want);
        }
        /* Mappings never overlap, and come in VA order. */
        let mut end = 0u64;
        for (s, m) in maps.iter() {
            assert!(s >= end && m.size != 0);
            end = s + m.size;
        }
    }

    /// A VM's ASID is the one given back longest ago that firmware's control-ring progress is
    /// past and that no pooled graph's queue record still names; else the one with the oldest
    /// fence (`uat::pick_asid`), as stock takes a G17 application context (`pick_returned` with
    /// `effective_fences`, mmu.rs:5196-5222, 2347-2357). The lowest free ASID went straight to
    /// the next VM before: in the J700 4-way rounds asids 5 to 7 carried every client in turn.
    #[test]
    fn test_asid_pick_stock_order() {
        use uat::pick_asid;
        const N: usize = chip::MAX_ASIDS;
        let put = |a: &mut [u64; N], i: usize, v: u64| {
            if let Some(x) = a.get_mut(i) {
                *x = v;
            }
        };
        let mut returns = [0u64; N];
        let mut fences = [0u64; N];
        /* J700: user ASIDs 5..=62. */
        let all = (5..=62u32).fold(0u64, |m, a| m | (1u64 << a));
        /* Never given back: the lowest goes first. */
        assert_eq!(pick_asid(all, &returns, &fences, 0, 0), Some((5, true)));
        /* Asid 5 given back (first, fenced at 10): every one never used goes before it. */
        put(&mut returns, 5, 1);
        put(&mut fences, 5, 10);
        assert_eq!(pick_asid(all, &returns, &fences, 0, 99), Some((6, true)));
        /* Of 5 and 7, 7 given back later with no fence: 5 waits for firmware's progress. */
        put(&mut returns, 7, 2);
        let two = (1u64 << 5) | (1u64 << 7);
        assert_eq!(pick_asid(two, &returns, &fences, 0, 9), Some((7, true)));
        /* Firmware passed 5's fence: given back longest ago, 5 goes first. */
        assert_eq!(pick_asid(two, &returns, &fences, 0, 10), Some((5, true)));
        /* A pooled graph's queue record still names 5: 7 instead. */
        assert_eq!(
            pick_asid(two, &returns, &fences, 1u64 << 5, 10),
            Some((7, true))
        );
        /* Named, and nothing else free: it is still handed out, flagged as not met. */
        assert_eq!(
            pick_asid(1u64 << 5, &returns, &fences, 1u64 << 5, 10),
            Some((5, false))
        );
        /* No fence met: the oldest fence goes, then the one given back longest ago. */
        put(&mut fences, 7, 20);
        assert_eq!(pick_asid(two, &returns, &fences, 0, 9), Some((5, false)));
        put(&mut fences, 7, 10);
        assert_eq!(pick_asid(two, &returns, &fences, 0, 9), Some((5, false)));
        assert_eq!(
            pick_asid(two, &returns, &fences, 1u64 << 5, 9),
            Some((7, false))
        );
        assert_eq!(pick_asid(0, &returns, &fences, 0, 99), None);
    }

    /// Every owner change of an idle G17P compute queue clears its record's work slot word
    /// (+0x38) with the new context, as stock's `set_compute_owner` does
    /// (g17/fw/queue.rs:351-366). It was cleared only when the new owner's ASID differed from the
    /// last one's, and with the lowest free ASID handed out first the next owner often had the
    /// same one. M5's word there is a profile word and stays.
    #[test]
    fn test_owner_change_clears_work_slot() {
        use cmd::put_sksm_queue_record_new_owner;
        let u32_at = |r: &[u8; 0xc0], o: usize| -> u32 {
            u32::from_le_bytes(ok!(ok!(r.get(o..o + 4)).try_into()))
        };
        let u64_at = |r: &[u8; 0xc0], o: usize| -> u64 {
            u64::from_le_bytes(ok!(ok!(r.get(o..o + 8)).try_into()))
        };
        /* A pooled queue's record: its last owner's context, and the work slot firmware wrote
         * for it. The new owner has the same ASID; the record names none. */
        let mut rec = [0u8; 0xc0];
        ok!(rec.get_mut(0x38..0x3c)).copy_from_slice(&2u32.to_le_bytes());
        ok!(rec.get_mut(0x10..0x18)).copy_from_slice(&0x1111_0000u64.to_le_bytes());
        put_sksm_queue_record_new_owner(&mut rec, false, 0x2222_8100, 0x2222_0000);
        assert_eq!(u32_at(&rec, 0x38), 0);
        assert_eq!(u64_at(&rec, 0x10), 0x2222_8100);
        assert_eq!(u64_at(&rec, 0x9c), 0x2222_0000);
        /* M5: its profile word stays; its scheduler page is at +0x70. */
        let mut m5 = [0u8; 0xc0];
        ok!(m5.get_mut(0x38..0x3c)).copy_from_slice(&2u32.to_le_bytes());
        put_sksm_queue_record_new_owner(&mut m5, true, 0x2222_8100, 0x2222_0000);
        assert_eq!(u32_at(&m5, 0x38), 2);
        assert_eq!(u64_at(&m5, 0x70), 0x2222_0000);
    }

    #[test]
    fn test_asid_bound_with_first_queue() {
        use vm::AsidBinding;
        const VMS: usize = 100;
        /* User ASIDs 1..=63, taken lowest first: the order does not matter here. */
        const ALL: u64 = !1u64;
        let mut free = ALL;
        let take = |free: &mut u64| -> Result<u32> {
            if *free == 0 {
                return Err(ENOSPC);
            }
            let a = free.trailing_zeros();
            *free &= !(1u64 << a);
            Ok(a)
        };
        let mut vms: KVec<AsidBinding> = KVec::new();
        for _ in 0..VMS {
            ok!(vms.push(AsidBinding::new(), GFP_KERNEL));
        }
        let mut queues = [0u32; VMS];
        let mut total = 0u32;
        let mut seed = 0x9e37_79b9_7f4a_7c15u64;
        let mut rand = |n: u64| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed % n
        };
        /* At most the device's queues are attached at once: they never use up the ASIDs, and
         * only VMs with a queue hold one. */
        for _ in 0..20_000 {
            let i = rand(VMS as u64) as usize;
            if (*ok!(queues.get(i)) == 0 || rand(2) == 0) && total < chip::MAX_QUEUE_POOL {
                let got = (*ok!(vms.get_mut(i))).attach(|| take(&mut free));
                assert!(got.is_ok());
                *ok!(queues.get_mut(i)) += 1;
                total += 1;
            } else if *ok!(queues.get(i)) > 0 {
                (*ok!(vms.get_mut(i))).detach(false, |a| {
                    free |= 1u64 << a;
                    true
                });
                *ok!(queues.get_mut(i)) -= 1;
                total -= 1;
            }
            let mut held = 0u64;
            for (b, &q) in vms.iter().zip(queues.iter()) {
                let bound = b.asid() != 0;
                let attached = q != 0;
                assert_eq!(bound, attached);
                if bound {
                    assert_eq!(held & (1u64 << b.asid()), 0);
                    held |= 1u64 << b.asid();
                }
            }
            assert_eq!(held & free, 0);
            assert_eq!(held | free, ALL);
        }
        for i in 0..VMS {
            while *ok!(queues.get(i)) > 0 {
                (*ok!(vms.get_mut(i))).detach(false, |a| {
                    free |= 1u64 << a;
                    true
                });
                *ok!(queues.get_mut(i)) -= 1;
            }
        }
        assert_eq!(free, ALL);
        /* Each of the 100 VMs binds and gives back in turn: more VMs than ASIDs. */
        for b in vms.iter_mut() {
            let a = ok!(b.attach(|| take(&mut free)));
            assert_eq!(a, 1);
            assert_eq!(
                b.detach(false, |a| {
                    free |= 1u64 << a;
                    true
                }),
                Some(1)
            );
        }
        assert_eq!(free, ALL);
        /* A failed bind changes nothing. */
        assert_eq!(
            (*ok!(vms.first_mut())).attach(|| Err(ENOSPC)).err(),
            Some(ENOSPC)
        );
        assert_eq!((*ok!(vms.first())).asid(), 0);
        assert_eq!((*ok!(vms.first_mut())).detach(false, |_| true), None);
        /* A quarantine pins the ASID past the last queue. */
        let a = ok!((*ok!(vms.get_mut(1))).attach(|| take(&mut free)));
        assert_eq!((*ok!(vms.get_mut(1))).detach(true, |_| true), None);
        assert_eq!((*ok!(vms.get(1))).asid(), a);
        /* A TTBAT entry that could not be cleared keeps the ASID until a later detach. */
        assert_eq!(ok!((*ok!(vms.get_mut(1))).attach(|| take(&mut free))), a);
        assert_eq!((*ok!(vms.get_mut(1))).detach(false, |_| false), None);
        assert_eq!((*ok!(vms.get(1))).asid(), a);
        assert_eq!(ok!((*ok!(vms.get_mut(1))).attach(|| take(&mut free))), a);
        assert_eq!(
            (*ok!(vms.get_mut(1))).detach(false, |x| {
                free |= 1u64 << x;
                true
            }),
            Some(a)
        );
        assert_eq!(free, ALL);
    }

    #[test]
    fn test_gem_align_overflow_guard() {
        assert!(gem::align_bo_size(0).is_err());
        assert!(gem::align_bo_size(usize::MAX).is_err());
        assert!(gem::align_bo_size(usize::MAX - chip::PAGE_SIZE + 2).is_err());
        assert_eq!(ok!(gem::align_bo_size(1)), chip::PAGE_SIZE);
        assert_eq!(ok!(gem::align_bo_size(chip::PAGE_SIZE)), chip::PAGE_SIZE);
        assert_eq!(
            ok!(gem::align_bo_size(chip::PAGE_SIZE + 1)),
            chip::PAGE_SIZE * 2
        );
    }

    #[test]
    fn test_security_ring_prot_and_reserved_va_guards() {
        /* 1. sampler_count overflow & unsupported TLV sub-blocks */
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let csz = core::mem::size_of::<uapi::drm_aurora_pkt_compute>();
        let hdr = uapi::drm_aurora_pkt_hdr {
            type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
            flags: 0,
            size_bytes: (hsz + csz) as u32,
        };
        let bad_comp = uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x10_0000_4000,
            cdm_ctrl_stream_end: 0x10_0000_8000,
            sampler_count: u32::MAX,
            ..Default::default()
        };
        let mut pkt = [0u8; 256];
        // SAFETY: POD structs copied into local stack buffer.
        unsafe {
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_pkt_hdr>(&hdr).cast::<u8>(),
                pkt.as_mut_ptr(),
                hsz,
            );
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_pkt_compute>(&bad_comp).cast::<u8>(),
                pkt.as_mut_ptr().add(hsz),
                csz,
            );
        }
        assert!(ring::decode_packet(
            &*ok!(pkt.get(..hsz + csz)),
            &ring::RenderLimits::KUNIT,
            None
        )
        .is_err());

        /* An undefined TLV sub-block type (2 was never implemented) is refused */
        let ssz = core::mem::size_of::<uapi::drm_aurora_sub_hdr>();
        let rsz = 40usize;
        let ok_comp = uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x10_0000_4000,
            cdm_ctrl_stream_end: 0x10_0000_8000,
            sampler_count: 16,
            ..Default::default()
        };
        let hdr2 = uapi::drm_aurora_pkt_hdr {
            type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
            flags: 0,
            size_bytes: (hsz + csz + ssz + rsz) as u32,
        };
        let sub = uapi::drm_aurora_sub_hdr {
            type_: 2,
            count: 1,
            size_bytes: (ssz + rsz) as u32,
        };
        pkt.fill(0);
        // SAFETY: POD structs copied into local stack buffer.
        unsafe {
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_pkt_hdr>(&hdr2).cast::<u8>(),
                pkt.as_mut_ptr(),
                hsz,
            );
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_pkt_compute>(&ok_comp).cast::<u8>(),
                pkt.as_mut_ptr().add(hsz),
                csz,
            );
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_sub_hdr>(&sub).cast::<u8>(),
                pkt.as_mut_ptr().add(hsz + csz),
                ssz,
            );
        }
        assert_eq!(
            ring::decode_packet(
                &*ok!(pkt.get(..hsz + csz + ssz + rsz)),
                &ring::RenderLimits::KUNIT,
                None
            )
            .err(),
            Some(EINVAL)
        );

        /* 2. Reserved internal VA apertures across Classic, G17P, and M5 */
        let m3p = ok!(chip::lookup_by_id(0x6030));
        assert!(vm::Vm::va_overlaps_reserved(
            m3p,
            0x7e_0000_0000,
            0x7f_0000_0000,
            0x70_0400_0000,
            0x70_0401_0000
        ));
        let neo = ok!(chip::lookup_by_id(0x8140));
        assert!(vm::Vm::va_overlaps_reserved(
            neo,
            0x70_0000_0000,
            0x71_0000_0000,
            0x10_0200_0000,
            0x10_0201_0000
        ));
        assert!(!vm::Vm::va_overlaps_reserved(
            neo,
            0x70_0000_0000,
            0x71_0000_0000,
            0x10_0000_0000,
            0x10_0200_0000
        ));
        let m5 = ok!(chip::lookup_by_id(0x6050));
        assert!(vm::Vm::va_overlaps_reserved(
            m5,
            0x70_0000_0000,
            0x71_0000_0000,
            0x11_0408_0000,
            0x11_0409_0000
        ));
        assert!(vm::Vm::va_overlaps_reserved(
            m5,
            0x70_0000_0000,
            0x71_0000_0000,
            0x12_0000_0000,
            0x12_0001_0000
        ));
        assert!(!vm::Vm::va_overlaps_reserved(
            m5,
            0x70_0000_0000,
            0x71_0000_0000,
            0x40_0000_0000,
            0x40_0010_0000
        ));

        /* 3. VM prot validation */
        assert!(vm::Vm::validate_user_prot(0, true).is_err());
        assert!(vm::Vm::validate_user_prot(1u32 << 31, false).is_err());
        assert!(vm::Vm::validate_user_prot(
            uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ,
            true
        )
        .is_ok());

        /* 4. 24-bit completion stamp wrap-around */
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(1, 0x00ff_fffe, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (_, s1) = ok!(slot.push(true));
        let (_, s2) = ok!(slot.push(true));
        let (_, s3) = ok!(slot.push(true));
        assert_eq!(s1, 0x00ff_ffff);
        assert_eq!(s2, 0x0100_0000);
        assert_eq!(s3, 0x0100_0001);
        /* Firmware reports wrapped 24-bit stamp = 1 (corresponding to 0x0100_0001) */
        let retired = slot.retire_hardirq(1, 1234);
        assert_eq!(retired, 3);
        assert_eq!(slot.in_flight(), 0);
        assert_eq!(slot.retired_lockless(), 0x0100_0001);
    }

    fn rd16(buf: &[u8], off: usize) -> u16 {
        u16::from_le_bytes(ok!(ok!(buf.get(off..off + 2)).try_into()))
    }

    fn rd32(buf: &[u8], off: usize) -> u32 {
        u32::from_le_bytes(ok!(ok!(buf.get(off..off + 4)).try_into()))
    }

    fn rd64(buf: &[u8], off: usize) -> u64 {
        u64::from_le_bytes(ok!(ok!(buf.get(off..off + 8)).try_into()))
    }

    fn compute_checkpoints(d: &[u8]) -> [u16; 4] {
        [0x18, 0x1a, 0x1c, 0x1e].map(|off| rd16(d, off))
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
            desc_low_va: 0x70_0404_0000,
            preempt_gva: 0x11_0408_0000,
            operand_gva: 0x11_040a_0000,
            usage_gva: 0x11_0409_0000,
            usage_fw_va: 0xffff_fc20_0050_0000,
            cdm_base_va: 0x5a_fd00_0000,
            cdm_end_va: 0x5a_fd00_0200,
            sampler_heap_va: 0,
            sampler_count: 0,
            usc_exec_base: 0x100_0000_0000,
            work_state_va: 0xffff_fc20_0060_0000,
            work_state_word: 0,
            free_list_slot: 32,
            free_list_control_va: 0xffff_fc20_0070_0000,
            stamp_va: 0xffff_fc20_0080_0300,
            aux_stamp_va: 0xffff_fc20_0080_0308,
            status_va: [0xffff_fc20_0080_0310, 0xffff_fc20_0080_0318],
            ts_start_va: 0xffff_fc20_0090_0000,
            ts_end_va: 0xffff_fc20_0090_0008,
            qid: 32,
            channel_index: 0,
            context_id: 6,
            context_generation: 1,
            kick_ts: 1,
            kick_count: 0,
            parent_pipelined: true,
            stamp_val: 0x100,
            num_clusters: 2,
            matrix_ops: false,
            resource_control: resources::DEFAULT_RESOURCE_CONTROL,
            resource_policy: resources::DEFAULT_RESOURCE_POLICY,
            g17d: false,
            j813_forms: false,
            g17p_regs: false,
            common26_tail: false,
            ray: rt::ComputeRay::default(),
        }
    }

    fn render_args(pkt: &uapi::drm_aurora_pkt_render) -> cmd::SksmRenderArgs<'_> {
        cmd::SksmRenderArgs {
            pkt,
            usc_exec_base: 0x100_0000_0000,
            context_id: 6,
            context_generation: 1,
            pb_slot: 2,
            cluster_affinity: 0,
            fl_slot: 129,
            fl_ctrl_va: 0xffff_fc20_0030_0000,
            kick_record_va: 0xffff_fc20_0031_0000,
            pb_va: 0xffff_fc20_0032_0000,
            scene_va: 0xffff_fc20_0032_0480,
            scene_end_va: 0xffff_fc20_0032_2c00,
            pm_scratch: 0x0204_0040,
            pm_metric: 0x0202_0041,
            tilemap_va: 0x10_0210_0000,
            layermeta_va: 0x10_0210_1000,
            heapmeta_va: 0x10_0210_2000,
            tpc_va: 0x10_0218_0000,
            tpc_size: 0x4000,
            gtp_va: [0; 8],
            deflake_va: 0x10_0208_0000,
            ta_status_va: 0x10_0208_4000,
            fs_status_va: 0x10_0208_8000,
            fs_status_fw_va: 0xffff_fc20_0033_8000,
            aux_fb_va: 0x10_0208_c000,
            ta_usage_fw_va: 0xffff_fc20_0033_4000,
            fs_usage_fw_va: 0xffff_fc20_0033_8000,
            timestamp_va: 0xffff_fc20_0034_0000,
            ta_qid: 0,
            render_channel: 0,
            fs_qid: 1,
            ta_desc_low_va: 0x71_0008_0000,
            fs_desc_low_va: 0x71_0008_4000,
            ta_stamp_va: 0xffff_fc20_0035_0300,
            ta_aux_stamp_va: 0xffff_fc20_0035_0308,
            fs_stamp_va: 0xffff_fc20_0036_0300,
            fs_aux_stamp_va: 0xffff_fc20_0036_0308,
            ordinal: 0,
            ta_kick_ts: 0x100,
            fs_kick_ts: 0x100,
            pass_seq: 0,
            stamp_val: 0x100,
            sgx_2104: 0,
            sgx_210c: 0,
            num_clusters: 1,
            fragment_busy: false,
            fs_aux_control: 3,
            ta_notify: true,
            work_state_word: 0x40,
            ta_ids: 0x5_0000_0007,
            fs_ids: 0x5_0000_0006,
            stages: resources::RENDER_DEFAULT_STAGES,
            g17d: false,
            j813_forms: false,
            g17p_regs: false,
            common26_tail: false,
            mesh_class: resources::MESH_CLASS_NONE,
            mesh_storage: 0,
            ray: [rt::StageRay::default(); 2],
        }
    }

    #[test]
    fn test_m5_freelist_and_compute_encoder() {
        let mut fl = [0u8; 0x100];
        for is_render in [false, true] {
            cmd::encode_sksm_freelist_m5(
                &mut fl,
                32,
                0x11_0410_0000,
                0x11_0490_0000,
                0xffff_fc20_0040_0000,
                8,
                chip::M5_J714.dir_entries(),
                chip::M5_J714.block_bytes(),
                chip::PAGE_SIZE,
                is_render,
            );
            /* G17S compute sets (+0x7c == 1, +0x80 == 1); render sets (+0x7c == 0, +0x80 == 4) */
            let (exp_7c, exp_80) = if is_render { (0, 4) } else { (1, 1) };
            assert_eq!(rd32(&fl, 0x7c), exp_7c);
            assert_eq!(rd32(&fl, 0x80), exp_80);
        }

        let mut d: KVec<u8> = ok!(KVec::with_capacity(0x1000, GFP_KERNEL));
        ok!(d.resize(0x1000, 0, GFP_KERNEL));
        for (kc, exp_ord, exp_pred, exp_curr) in
            [(0u32, 1u32, 1u32, 1u32), (1, 2, 1, 2), (2, 3, 2, 3)]
        {
            // Primary, first sibling, then primary again.
            let channel_index = kc % 2;
            let local = u64::from(kc / 2);
            let shared = u64::from(kc);
            assert_eq!(queue::compute_kick_count(false, shared, local), kc / 2);
            let args = cmd::SksmComputeArgs {
                channel_index,
                kick_ts: u64::from(kc) + 1,
                kick_count: queue::compute_kick_count(true, shared, local),
                parent_pipelined: kc == 0,
                stamp_val: (kc + 1) * 0x100,
                ..compute_args()
            };
            cmd::encode_sksm_compute_m5(&mut d, &args);
            assert_eq!(rd64(&d, 4), u64::from(exp_ord));
            assert_eq!(rd32(&d, 0xf20), exp_pred);
            assert_eq!(rd64(&d, 0xf68), u64::from(exp_curr));
            assert_eq!(rd32(&d, 0xf70), exp_ord);
            assert_eq!(rd32(&d, 0xf58), channel_index);
        }
        let margs = cmd::SksmComputeArgs {
            matrix_ops: true,
            resource_control: 0x94b,
            resource_policy: 0x200_0040_0020,
            ..compute_args()
        };
        cmd::encode_sksm_compute_m5(&mut d, &margs);
        /* The plan's resource words land in the main program's first resource writes. */
        let reg_value = |d: &[u8], reg: u32| -> Option<u64> {
            (0..rd32(d, 0x748) as usize)
                .map(|i| 0x40 + i * 12)
                .find(|&o| rd32(d, o) == reg)
                .map(|o| rd64(d, o + 4))
        };
        assert_eq!(reg_value(&d, 0x0d4a1), Some(0x94b));
        assert_eq!(reg_value(&d, 0x0a599), Some(0x200_0040_0020));
        assert_eq!(rd16(&d, 0x18), 39);
        assert_eq!(rd16(&d, 0x1e), 42);
        assert_eq!(rd32(&d, 0x748), 42);
        /* The M5 Pro's operand state (stock g17/fw/compute.rs:223 `TWO_BY_TEN`), then the M5
         * Max's (`FOUR_BY_TEN`, :232). */
        let op = margs.operand_gva;
        assert_eq!(reg_value(&d, 0x0a5c9), Some(op + 0x1e000));
        assert_eq!(reg_value(&d, 0x140a8), Some(op + 0x3d800));
        let max_args = cmd::SksmComputeArgs {
            num_clusters: 4,
            ..margs
        };
        cmd::encode_sksm_compute_m5(&mut d, &max_args);
        assert_eq!(reg_value(&d, 0x10229), Some(op + 0x78800));
        assert_eq!(reg_value(&d, 0x140a8), Some(op + 0x7a800));
        assert_eq!(reg_value(&d, 0x10099), Some(op + 0x3c405));
        assert_eq!(reg_value(&d, 0x10091), Some(op + 0x78400));
        assert_eq!(reg_value(&d, 0x0a5c1), Some(op + 5));
        assert_eq!(reg_value(&d, 0x0a5c9), Some(op + 0x3c000));
        cmd::encode_sksm_compute_m5(&mut d, &margs);
        /* A pipelined parent sets the auxiliary control (stock `kick_tuple`), a held one clears
         * it; the second 0x0a731 write is the program's own clear. */
        assert_eq!(reg_value(&d, 0x0a731), Some(1));
        let mut held: KVec<u8> = ok!(KVec::with_capacity(0x1000, GFP_KERNEL));
        ok!(held.resize(0x1000, 0, GFP_KERNEL));
        cmd::encode_sksm_compute_m5(
            &mut held,
            &cmd::SksmComputeArgs {
                parent_pipelined: false,
                ..margs
            },
        );
        assert_eq!(reg_value(&held, 0x0a731), Some(0));
        let mut ke = [0u8; 0x200];
        /* The implicit parent is last: class 1 while it may still run, 2 once retired. */
        for (pipelined, class) in [(false, 1u64), (true, 2)] {
            cmd::encode_sksm_kick_entry(
                &mut ke,
                32,
                2,
                9,
                8,
                pipelined,
                &[],
                0,
                0,
                0,
                32,
                6,
                true,
                false,
                false,
                false,
                false,
                false,
            );
            let types = rd64(&ke, 0x180);
            assert_eq!(types, class);
        }
        cmd::encode_sksm_kick_entry(
            &mut ke,
            32,
            2,
            1,
            0,
            true,
            &[],
            0xffff_fc20_0010_0000,
            0x70_0404_0000,
            0xffff_fc20_0020_0000,
            32,
            6,
            true,
            false,
            false,
            false,
            true,
            false,
        );
        let hdr = rd64(&ke, 0);
        let r0 = rd64(&ke, 0x150);
        assert_ne!(hdr & (1u64 << 63), 0);
        assert_eq!(r0 >> 43, 39);
        assert_eq!(rd64(&ke, 0x140), 0);

        /* The G17D forms (stock g17/fw/m5/compute.rs:106-178): the qualified tuple (preemption
         * state at +0x1480, auxiliary control 0, the eight-cluster dispatch 0x10c0_88fc), a submit
         * sequence of 0, identity 1/1 and the queue's count as the ordinal; the kick waits on the
         * pool event and the entry-signal gate (event 254), its parent in class 1. */
        let ultra = cmd::SksmComputeArgs {
            kick_count: 5,
            num_clusters: 8,
            matrix_ops: false,
            g17d: true,
            ..margs
        };
        cmd::encode_sksm_compute_m5(&mut d, &ultra);
        let pre = ultra.preempt_gva;
        assert_eq!(reg_value(&d, 0x1a4d0), Some(pre + 0x1480));
        assert_eq!(reg_value(&d, 0x1a4e8), Some(pre + 0x1498));
        assert_eq!(reg_value(&d, 0x1a458), Some(0x10c0_88fc));
        assert_eq!(reg_value(&d, 0x1a540), Some(0x0000_0001_0000_0001));
        assert_eq!(reg_value(&d, 0x0a731), Some(0));
        assert_eq!(rd64(&d, 0x004), 0);
        assert_eq!(
            u32::from_le_bytes(ok!((*ok!(d.get(0xf70..0xf74))).try_into())),
            5
        );
        assert_eq!(
            u32::from_le_bytes(ok!((*ok!(d.get(0xf20..0xf24))).try_into())),
            1
        );
        cmd::encode_sksm_kick_entry(
            &mut ke,
            32,
            2,
            6,
            0,
            true,
            &[(40, 3, 2)],
            0xffff_fc20_0010_0000,
            0x70_0404_0000,
            0xffff_fc20_0020_0000,
            32,
            6,
            true,
            true,
            false,
            false,
            false,
            false,
        );
        assert_eq!(rd64(&ke, 0x138), 1 << 6);
        assert_eq!(rd64(&ke, 0x140), 1 << 62);
        assert_eq!(rd64(&ke, 0x180), 2 | (1 << 2));
    }

    #[test]
    fn test_m5_render_kick_and_few_primitives() {
        let mut ke = [0u8; 0x200];
        cmd::encode_sksm_render_kick_entry(
            &mut ke,
            true,
            false,
            0,
            2,
            1,
            0,
            &[],
            0xffff_fc20_0010_0000,
            0x71_0008_0000,
            0xffff_fc20_0020_0000,
            0,
            [Some((0x60, 89)), None, None, None],
            false,
            None,
            false,
        );
        /* M5 TA implicit parent on kick #1 must be class 1 (completion), never 3; event_mask=0 */
        let ta_dep = rd64(&ke, 0x180);
        assert_eq!(ta_dep, 1);
        let ta_ev = rd64(&ke, 0x140);
        assert_eq!(ta_ev, 0);

        /* M5 TA with same-pair prior-FS + cross-engine compute deps: class 2 + class 2 + parent class 1 = 0x1a */
        cmd::encode_sksm_render_kick_entry(
            &mut ke,
            true,
            false,
            0,
            2,
            2,
            1,
            &[(1, 1, 2), (2, 7, 2)],
            0xffff_fc20_0010_0000,
            0x71_0008_0000,
            0xffff_fc20_0020_0000,
            0,
            [Some((0x60, 89)), None, None, None],
            false,
            None,
            false,
        );
        let ta_dep2 = rd64(&ke, 0x180);
        assert_eq!(ta_dep2, 0x1a);

        cmd::encode_sksm_render_kick_entry(
            &mut ke,
            true,
            true,
            1,
            2,
            1,
            0,
            &[(0, 1, 1)],
            0xffff_fc20_0010_4000,
            0x71_0008_4000,
            0xffff_fc20_0020_0080,
            0,
            [
                Some((0xa0, 86)),
                Some((0x7c0, 17)),
                Some((0xee0, 24)),
                Some((0x1600, 12)),
            ],
            false,
            Some(4),
            false,
        );
        /* M5 FS: own TA dep (1) + implicit parent (3 << 2) = 0xd */
        let fs_dep = rd64(&ke, 0x180);
        assert_eq!(fs_dep, 0xd);
        assert_eq!(rd64(&ke, 0x020) & 0xffff_ffff, 0b11);

        /* The G17D forms: the fragment kick names its parent's predecessor after the self-parent,
         * classes [1, 3, 1] for a lone pass (stock g17/queue/render.rs:1417-1430); the tiling kick
         * waits on the entry-signal gate (:1478-1484). */
        cmd::encode_sksm_render_kick_entry(
            &mut ke,
            true,
            true,
            1,
            2,
            6,
            5,
            &[(0, 6, 1)],
            0xffff_fc20_0010_4000,
            0x71_0008_4000,
            0xffff_fc20_0020_0080,
            0,
            [None, None, None, None],
            true,
            Some(4),
            false,
        );
        assert_eq!(rd64(&ke, 0x180), 1 | (3 << 2) | (1 << 4));
        assert_eq!(rd64(&ke, 0x020) & 0xffff_ffff, 0b111);
        assert_eq!(rd64(&ke, 0x038), 4 | (1 << 40));
        assert_eq!(rd64(&ke, 0x140), 0);
        cmd::encode_sksm_render_kick_entry(
            &mut ke,
            true,
            false,
            0,
            2,
            6,
            5,
            &[],
            0xffff_fc20_0010_0000,
            0x71_0008_0000,
            0xffff_fc20_0020_0000,
            0,
            [None, None, None, None],
            true,
            None,
            false,
        );
        assert_eq!(rd64(&ke, 0x140), 1 << 62);

        let mut ta: KVec<u8> = ok!(KVec::with_capacity(0x1000, GFP_KERNEL));
        let mut fs: KVec<u8> = ok!(KVec::with_capacity(0x3000, GFP_KERNEL));
        ok!(ta.resize(0x1000, 0, GFP_KERNEL));
        ok!(fs.resize(0x3000, 0, GFP_KERNEL));

        for few in [false, true] {
            let pkt = uapi::drm_aurora_pkt_render {
                width_px: 256,
                height_px: 256,
                layers: 1,
                samples: 1,
                sample_size_bytes: 8,
                utile_width_px: 32,
                utile_height_px: 32,
                vdm_ctrl_stream_base: 0x10_1000_0000,
                render_flags: if few {
                    uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES
                } else {
                    0
                },
                ..Default::default()
            };
            let rargs = cmd::SksmRenderArgs {
                heapmeta_va: 0x10_0210_1000,
                gtp_va: [
                    0x10_0218_0000,
                    0x10_0238_0000,
                    0x10_02b8_0000,
                    0,
                    0x10_02b8_4000,
                    0x10_02b8_8000,
                    0x10_02b8_c000,
                    0x10_02b9_0000,
                ],
                ta_kick_ts: 1,
                fs_kick_ts: 1,
                pass_seq: 1,
                num_clusters: 2,
                ..render_args(&pkt)
            };
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &rargs);
            /* The TA tail's descriptor value carries the mesh class's usage hint (stock
             * `mesh_class_usage_hint`): 0xc0c0, 0x10ac0, 0x12b40. */
            for (class, hint) in [
                (resources::MESH_CLASS_NONE, 0x00c0_c000u64),
                (resources::MESH_CLASS_MESH, 0x010a_c000),
                (resources::MESH_CLASS_TASK, 0x012b_4000),
            ] {
                let args = cmd::SksmRenderArgs {
                    mesh_class: class,
                    ..rargs
                };
                cmd::encode_sksm_render_m5(&mut ta, &mut fs, &args);
                assert_eq!(rd64(&ta, 0x937), hint);
            }
            /* The TA command names its pair's cluster at +0x1c, after the PB slot (stock
             * `ta_word_a`). */
            let paired = cmd::SksmRenderArgs {
                render_channel: 1,
                cluster_affinity: 1,
                ..rargs
            };
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &paired);
            assert_eq!(rd64(&ta, 0x8be), 1);
            assert_eq!(rd64(&fs, 0x2158), 1);
            assert_eq!(rd64(&ta, 0x18), 2 | (1 << 32));
            /* A task-stage render binds the mesh rendering buffer right after 0x10799: one more
             * register (stock `tiling_with_scratch_into`). */
            let ta_regs = |ta: &[u8]| descriptor_regs(ta, 0x60, rd32(ta, 0x768) as usize);
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &rargs);
            let plain = ta_regs(&ta);
            assert!(!plain.iter().any(|&(r, _)| r == 0x1ca48));
            let storage = 0x10_8200_0000u64 | (0x200 << 48);
            let task = cmd::SksmRenderArgs {
                mesh_class: resources::MESH_CLASS_TASK,
                mesh_storage: storage,
                ..rargs
            };
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &task);
            let bound = ta_regs(&ta);
            assert_eq!(bound.len(), plain.len() + 1);
            let at = ok!(bound.iter().position(|&(r, _)| r == 0x10799));
            assert_eq!(*ok!(bound.get(at + 1)), (0x1ca48, storage));
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &rargs);
            let n_ta = u32::from_le_bytes([
                *ok!(ta.get(0x768)),
                *ok!(ta.get(0x769)),
                *ok!(ta.get(0x76a)),
                *ok!(ta.get(0x76b)),
            ]) as usize;
            let mut seg_ctrl = u64::MAX;
            let mut gtp1 = u64::MAX;
            for i in 0..n_ta {
                let off = 0x60 + i * 12;
                let reg = u32::from_le_bytes([
                    *ok!(ta.get(off)),
                    *ok!(ta.get(off + 1)),
                    *ok!(ta.get(off + 2)),
                    *ok!(ta.get(off + 3)),
                ]);
                let val = u64::from_le_bytes([
                    *ok!(ta.get(off + 4)),
                    *ok!(ta.get(off + 5)),
                    *ok!(ta.get(off + 6)),
                    *ok!(ta.get(off + 7)),
                    *ok!(ta.get(off + 8)),
                    *ok!(ta.get(off + 9)),
                    *ok!(ta.get(off + 10)),
                    *ok!(ta.get(off + 11)),
                ]);
                if reg == 0x1c890 {
                    seg_ctrl = val;
                }
                if reg == 0x1c041 {
                    gtp1 = val;
                }
            }
            if few {
                assert_eq!(seg_ctrl, 1);
                assert_eq!(gtp1, 0);
            } else {
                assert_eq!(seg_ctrl, 0x0020_0440);
                assert_ne!(gtp1, 0);
            }
            let n_fs = u32::from_le_bytes([
                *ok!(fs.get(0x7a8)),
                *ok!(fs.get(0x7a9)),
                *ok!(fs.get(0x7aa)),
                *ok!(fs.get(0x7ab)),
            ]) as usize;
            let mut has_160a8 = false;
            let mut first_16068 = 0u64;
            for i in 0..n_fs {
                let off = 0xa0 + i * 12;
                let reg = u32::from_le_bytes([
                    *ok!(fs.get(off)),
                    *ok!(fs.get(off + 1)),
                    *ok!(fs.get(off + 2)),
                    *ok!(fs.get(off + 3)),
                ]);
                let val = u64::from_le_bytes([
                    *ok!(fs.get(off + 4)),
                    *ok!(fs.get(off + 5)),
                    *ok!(fs.get(off + 6)),
                    *ok!(fs.get(off + 7)),
                    *ok!(fs.get(off + 8)),
                    *ok!(fs.get(off + 9)),
                    *ok!(fs.get(off + 10)),
                    *ok!(fs.get(off + 11)),
                ]);
                if reg == 0x160a8 {
                    has_160a8 = true;
                }
                if reg == 0x16068 && first_16068 == 0 {
                    first_16068 = val;
                }
            }
            assert!(has_160a8);
            assert_eq!(n_fs, 92);
            assert_eq!(first_16068 & 0xffff_ffff, 0x0003_6011);
            /* Stencil clear base | 0x300 in fs + 0x1fa8 */
            let zs = u64::from_le_bytes([
                *ok!(fs.get(0x1fa8)),
                *ok!(fs.get(0x1fa9)),
                *ok!(fs.get(0x1faa)),
                *ok!(fs.get(0x1fab)),
                *ok!(fs.get(0x1fac)),
                *ok!(fs.get(0x1fad)),
                *ok!(fs.get(0x1fae)),
                *ok!(fs.get(0x1faf)),
            ]);
            assert_eq!((zs >> 32) & 0x300, 0x300);
        }
    }

    #[test]
    fn test_m5_publication_and_compute_stamps() {
        use fence::m5_compute_stamp as done;

        for raw in [0x100, 0x201, 0x2ff, 0x301, 0x8000_0200] {
            assert!(!target::stamp_passed(raw, 0x200, true));
            assert_eq!(done(raw, 1), 1);
        }
        assert!(target::stamp_passed(0x201, 0x200, false));
        assert!(target::stamp_passed(0, 0xffff_ff00, true));
        assert_eq!(done(0x200, 1), 2);
        assert_eq!(done(0x300, 1), 3);
        assert_eq!(done(1, 0xff_ffff), 0xff_ffff);
        assert_eq!(done(0, 0xff_ffff), 0);
        assert_eq!(done(0x100, 0x100_0000), 1);
        /* Idle/post-quarantine graphs have None target and drain regardless of stale stamps. */
        assert!(queue::target_stamp_drained(0x8000_0000, None, true));
        assert!(queue::target_stamp_drained(0x201, None, true));
        /* Wrapped target 0 still requires an aligned, covering hardware stamp on M5. */
        assert!(!queue::target_stamp_drained(0x8000_0000, Some(0), true));
        assert!(!queue::target_stamp_drained(0x201, Some(0), true));
        assert!(queue::target_stamp_drained(0, Some(0), true));
    }

    #[test]
    fn test_m5_render_stamp() {
        use fence::m5_render_stamp as done;

        assert_eq!(done(0x200, 0x201, 1), 1);
        assert_eq!(done(0x2ff, 0x200, 1), 1);
        assert_eq!(done(0x100, 0x200, 1), 1);
        assert_eq!(done(0x200, 0x300, 1), 2);
        assert_eq!(done(0x300, 0x200, 1), 2);
        assert_eq!(done(0, 0xffff_ff00, 0xff_fffe), 0xff_ffff);
        assert_eq!(done(0, 0x100, 0xff_ffff), 0);
        assert_eq!(done(0x100, 0x100, 0x100_0000), 1);
        assert_eq!(done(0x8000_0200, 0x200, 1), 1);
    }

    /// M5 render commands go through templates as stock's (g17/fw/m5/render_template.rs): a
    /// pass's first render is encoded in full, its next one admits the template once a patched
    /// copy matched a full encode, and a slot holding it then gets exactly stock's per-render
    /// fields (`TemplateSlot::patch`, :1619-1846), which give that render's full encode. A slot's
    /// first use copies the patched template whole; a changed input outside them misses.
    #[test]
    fn test_m5_render_template() {
        use template::{Path, FRAGMENT_BYTES, TA_BYTES};
        let pkt = |vdm: u64, clear: u32, usc: u32| uapi::drm_aurora_pkt_render {
            width_px: 1920,
            height_px: 1080,
            layers: 1,
            samples: 1,
            sample_size_bytes: 8,
            utile_width_px: 32,
            utile_height_px: 32,
            vdm_ctrl_stream_base: vdm,
            isp_scissor_base: vdm + 0x100,
            isp_dbias_base: vdm + 0x200,
            isp_oclqry_base: vdm + 0x300,
            depth_base: 0x10_0400_0000,
            stencil_base: 0x10_0500_0000,
            zls_ctrl: 0x8_c000,
            depth_clear_value: clear,
            isp_bgobjvals: clear >> 24,
            bg: uapi::drm_aurora_usc_stage {
                usc_offset: usc,
                rsrc_spec: 0x41,
                ..Default::default()
            },
            eot: uapi::drm_aurora_usc_stage {
                usc_offset: usc + 0x40,
                rsrc_spec: 0x42,
                ..Default::default()
            },
            partial_bg: uapi::drm_aurora_usc_stage {
                usc_offset: usc + 0x80,
                rsrc_spec: 0x43,
                ..Default::default()
            },
            partial_eot: uapi::drm_aurora_usc_stage {
                usc_offset: usc + 0xc0,
                rsrc_spec: 0x44,
                ..Default::default()
            },
            ..Default::default()
        };
        /* Render `n` of the pass in ring slot `slot`: every per-render input moves with `n`. */
        fn args(p: &uapi::drm_aurora_pkt_render, n: u64, slot: u64) -> cmd::SksmRenderArgs<'_> {
            cmd::SksmRenderArgs {
                kick_record_va: 0xffff_fc20_0031_0000 + n * 0x100,
                scene_va: 0xffff_fc20_0032_0480 + n * 0x40,
                pm_scratch: 0x0204_0040 + n,
                pm_metric: 0x0202_0041 + n,
                tilemap_va: 0x10_0210_0000 + n * 0x4000,
                layermeta_va: 0x10_0210_1000 + n * 0x4000,
                heapmeta_va: 0x10_0210_2000 + n * 0x4000,
                deflake_va: 0x10_0208_0000 + n * 0x1_0000,
                ta_status_va: 0x10_0208_4000 + n * 0x40,
                fs_status_va: 0x10_0208_8000 + n * 0x40,
                fs_status_fw_va: 0xffff_fc20_0033_8000 + n * 0x40,
                aux_fb_va: 0x10_0208_c000 + n * 0x100,
                ta_usage_fw_va: 0xffff_fc20_0033_4000 + n * 0x20,
                fs_usage_fw_va: 0xffff_fc20_0033_8000 + n * 0x20,
                timestamp_va: 0xffff_fc20_0034_0000 + n * 0x20,
                ta_desc_low_va: 0x71_0008_0000 + slot * 0x8000,
                fs_desc_low_va: 0x71_0008_4000 + slot * 0x8000,
                ordinal: n,
                ta_kick_ts: 0x100 + n,
                fs_kick_ts: 0x100 + n,
                pass_seq: n as u8,
                stamp_val: 0x100 + n as u32,
                num_clusters: 2,
                fragment_busy: n % 2 == 1,
                fs_aux_control: if n % 2 == 1 { 0 } else { 3 },
                work_state_word: 0x40 + n as u32,
                ta_ids: 0x5_0000_0007 + (n << 32),
                fs_ids: 0x5_0000_0006 + (n << 32),
                ..render_args(p)
            }
        }
        /* A ring slot's two commands, filled with `fill`. */
        let slot_mem = |fill: u8| -> KVec<u8> {
            let mut v = KVec::new();
            ok!(v.resize(TA_BYTES + FRAGMENT_BYTES, fill, GFP_KERNEL));
            v
        };
        let encode = |st: &mut KVec<u8>,
                      slot: usize,
                      a: &cmd::SksmRenderArgs<'_>,
                      tpl: &mut template::TemplateSlot|
         -> Option<Path> {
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
            pkt(0x10_1000_0000, 0x3f80_0000, 0x400),
            pkt(0x10_1100_0000, 0x1200_0000, 0x800),
            pkt(0x10_1200_0000, 0x3f00_0000, 0xc00),
        );
        let mut tpl = ok!(template::TemplateSlot::new());
        let mut s1 = slot_mem(0);
        /* First render: in full; the next one with the same key admits the template. */
        assert_eq!(
            encode(&mut slot_mem(0), 0, &args(&p0, 0, 0), &mut tpl),
            Some(Path::Full)
        );
        assert_eq!(
            encode(&mut s1, 1, &args(&p1, 1, 1), &mut tpl),
            Some(Path::Verified)
        );
        assert!(s1 == full(&args(&p1, 1, 1)));
        /* Slot 1 holds it: the per-render fields only, which give the full encode. */
        let a2 = args(&p2, 2, 1);
        assert_eq!(encode(&mut s1, 1, &a2, &mut tpl), Some(Path::Patched));
        let want = full(&a2);
        assert!(s1 == want);
        /* What a patch writes: the bytes it sets over both fills. */
        let (mut z, mut f) = (slot_mem(0), slot_mem(0xff));
        assert_eq!(encode(&mut z, 1, &a2, &mut tpl), Some(Path::Patched));
        assert_eq!(encode(&mut f, 1, &a2, &mut tpl), Some(Path::Patched));
        /* Stock's per-render fields: at fixed offsets, and the values of named registers (the
         * first entry of each, both of 0x1c880) in the programs, each entry 12 bytes. */
        let mut stock = slot_mem(0);
        let mut mark = |at: usize, len: usize| {
            for b in stock.iter_mut().skip(at).take(len) {
                *b = 1;
            }
        };
        let fs0 = TA_BYTES;
        for (at, len) in [
            (0x04, 8),
            (0x10, 8),
            (0x28, 8),
            (0x760, 8),
            (0x7a0, 4),
            (0x7a4, 4),
            (0x7a8, 8),
            (0x7b0, 2),
            (0x7d6, 8),
            (0x86e, 4),
            (0x8b6, 4),
            (0x8be, 4),
            (0x8c2, 4),
            (0x8c6, 8),
            (0x8ce, 8),
            (0x8fe, 8),
            (0x906, 8),
            (0x937, 8),
            (0x93f, 8),
            (fs0 + 0x04, 8),
            (fs0 + 0x20, 8),
            (fs0 + 0x30, 8),
            (fs0 + 0x40, 8),
            (fs0 + 0x90, 1),
            (fs0 + 0x7a0, 8),
            (fs0 + 0xec0, 8),
            (fs0 + 0x15e0, 8),
            (fs0 + 0x1d00, 8),
            (fs0 + 0x1d20, 8),
            (fs0 + 0x1d30, 8),
            (fs0 + 0x1d40, 8),
            (fs0 + 0x1d58 + 18 * 16 + 8, 8),
            (fs0 + 0x1d58 + 21 * 16 + 8, 8),
            (fs0 + 0x1f7c, 8),
            (fs0 + 0x1f9c, 8),
            (fs0 + 0x1fa8, 8),
            (fs0 + 0x2108, 4),
            (fs0 + 0x2150, 4),
            (fs0 + 0x2158, 8),
            (fs0 + 0x2160, 8),
            (fs0 + 0x2168, 8),
            (fs0 + 0x2198, 8),
            (fs0 + 0x21a0, 8),
            (fs0 + 0x21d9, 8),
        ] {
            mark(at, len);
        }
        let programs: [(usize, &[u32]); 5] = [
            (
                0x60,
                &[
                    0x1c039, 0x1c9c8, 0x1c031, 0x1c9c0, 0x10111, 0x1c9b0, 0x1c880, 0x1c880,
                    0x10119, 0x1c9b8, 0x1c950, 0x1c079, 0x1c9d8, 0x1ca30, 0x16c39, 0x1c910,
                    0x1ca10, 0x014a1, 0x0a349, 0x10209, 0x1c9f0, 0x14320, 0x14318,
                ],
            ),
            (
                fs0 + 0xa0,
                &[
                    0x15381, 0x153b9, 0x15371, 0x16098, 0x15301, 0x15309, 0x15311, 0x16429,
                    0x16060, 0x16461, 0x16090, 0x160e0, 0x01499, 0x0a341, 0x1ca28, 0x0a741,
                    0x10211, 0x10420, 0x14080,
                ],
            ),
            (fs0 + 0x7c0, &[0x15381, 0x153b9]),
            (fs0 + 0xee0, &[0x15381, 0x153b9, 0x15371, 0x15309]),
            (fs0 + 0x1600, &[0x15371, 0x15309, 0x153b9]),
        ];
        for (base, regs) in programs {
            let count = rd32(&want, base + 0x708) as usize;
            let mut taken = [false; 32];
            for i in 0..count {
                let reg = rd32(&want, base + i * 12);
                let named = regs
                    .iter()
                    .zip(taken.iter_mut())
                    .find(|(r, t)| **r == reg && !**t);
                if let Some((_, t)) = named {
                    *t = true;
                    mark(base + i * 12 + 4, 8);
                }
            }
            assert!(taken.iter().take(regs.len()).all(|&t| t));
        }
        let written = z.iter().zip(f.iter()).map(|(a, b)| u8::from(a == b));
        assert!(written.eq(stock.iter().copied()));
        /* Another slot's first use of the template: patched, then copied whole. */
        let mut s2 = slot_mem(0xee);
        let a3 = args(&p0, 3, 2);
        assert_eq!(encode(&mut s2, 2, &a3, &mut tpl), Some(Path::Patched));
        assert!(s2 == full(&a3));
        /* Zeroed commands hold no template: the next render of slot 1 is copied whole too. */
        tpl.forget_slots();
        let mut s1 = slot_mem(0xee);
        let a4 = args(&p1, 4, 1);
        assert_eq!(encode(&mut s1, 1, &a4, &mut tpl), Some(Path::Patched));
        assert!(s1 == full(&a4));
        /* A keyed input changes: a new template, encoded in full. */
        let wide = uapi::drm_aurora_pkt_render {
            width_px: 2560,
            ..p1
        };
        assert_eq!(
            encode(&mut s1, 1, &args(&wide, 5, 1), &mut tpl),
            Some(Path::Full)
        );
    }

    #[test]
    fn test_stamp_slot_fault_publish_and_detach() {
        let mut vm_st: uapi::drm_aurora_vm_status_page = Default::default();
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(7, core::ptr::from_mut(&mut vm_st)),
            GFP_KERNEL,
        ));

        assert_eq!(vm_st.error, 0);
        slot.note_fault_hardirq(uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT);
        assert_eq!(
            vm_st.status,
            uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT
        );
        assert_eq!(vm_st.error, EIO.to_errno());
        /* The first failure's errno stays (DRM_AURORA_FEAT_VM_STATUS_ERROR). */
        slot.note_fault_hardirq(uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST);
        assert_eq!(
            vm_st.status,
            uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST
        );
        assert_eq!(vm_st.error, EIO.to_errno());
        let mut lost: uapi::drm_aurora_vm_status_page = Default::default();
        let lost_slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(8, core::ptr::from_mut(&mut lost)),
            GFP_KERNEL,
        ));
        lost_slot.note_fault_hardirq(uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST);
        assert_eq!(lost.error, ENODEV.to_errno());

        /* An SKSM timeout records its own errno. A later device loss
         * changes status but must leave the first error observable. */
        let mut timed: uapi::drm_aurora_vm_status_page = Default::default();
        let timed_slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(9, core::ptr::from_mut(&mut timed)),
            GFP_KERNEL,
        ));
        timed_slot.note_fault_errno_hardirq(
            uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT,
            ETIMEDOUT.to_errno(),
        );
        assert_eq!(timed.error, ETIMEDOUT.to_errno());
        timed_slot.note_fault_hardirq(uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST);
        assert_eq!(
            timed.status,
            uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST
        );
        assert_eq!(timed.error, ETIMEDOUT.to_errno());
        timed_slot.detach_pages();

        /* After detach_pages(), subsequent hard-IRQ fault notifications must not touch pages */
        slot.detach_pages();
        slot.note_fault_hardirq(uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT);
        assert_eq!(
            vm_st.status,
            uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST
        );
    }

    #[test]
    fn test_ring_hostile_packets_rejected() {
        /* Unaligned size, mismatched size, unknown type, truncated compute */
        assert!(ring::decode_packet(&[0u8; 4], &ring::RenderLimits::KUNIT, None).is_err());
        let bad_type = uapi::drm_aurora_pkt_hdr {
            type_: 0xdead,
            flags: 0,
            size_bytes: 8,
        };
        let mut raw = [0u8; 8];
        // SAFETY: POD UAPI header copied into byte array.
        unsafe {
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_pkt_hdr>(&bad_type).cast::<u8>(),
                raw.as_mut_ptr(),
                8,
            );
        }
        assert!(ring::decode_packet(&raw, &ring::RenderLimits::KUNIT, None).is_err());

        /* Truncated COMPUTE packet (header only, missing body) */
        let trunc_cl = uapi::drm_aurora_pkt_hdr {
            type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
            flags: 0,
            size_bytes: 8,
        };
        // SAFETY: POD UAPI header copied into byte array.
        unsafe {
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_pkt_hdr>(&trunc_cl).cast::<u8>(),
                raw.as_mut_ptr(),
                8,
            );
        }
        assert!(ring::decode_packet(&raw, &ring::RenderLimits::KUNIT, None).is_err());

        /* Valid 8-byte NOP must succeed */
        let nop = uapi::drm_aurora_pkt_hdr {
            type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_NOP as u16,
            flags: 0,
            size_bytes: 8,
        };
        // SAFETY: POD UAPI header copied into byte array.
        unsafe {
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_pkt_hdr>(&nop).cast::<u8>(),
                raw.as_mut_ptr(),
                8,
            );
        }
        assert!(ring::decode_packet(&raw, &ring::RenderLimits::KUNIT, None).is_ok());

        /* Oversized framebuffer or invalid MSAA sample count in RENDER packet must fail */
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rsz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let mut rbuf = [0u8; 512];
        let rhdr = uapi::drm_aurora_pkt_hdr {
            type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16,
            flags: 0,
            size_bytes: (hsz + rsz) as u32,
        };
        let bad_r = uapi::drm_aurora_pkt_render {
            width_px: 65536,
            height_px: 64,
            layers: 1,
            samples: 1,
            ..Default::default()
        };
        // SAFETY: POD structs copied into sufficiently sized stack buffer (`hsz + rsz <= 512`).
        unsafe {
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_pkt_hdr>(&rhdr).cast::<u8>(),
                rbuf.as_mut_ptr(),
                hsz,
            );
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_pkt_render>(&bad_r).cast::<u8>(),
                rbuf.as_mut_ptr().add(hsz),
                rsz,
            );
        }
        assert!(ring::decode_packet(
            &*ok!(rbuf.get(..hsz + rsz)),
            &ring::RenderLimits::KUNIT,
            None
        )
        .is_err());

        let bad_msaa = uapi::drm_aurora_pkt_render {
            width_px: 64,
            height_px: 64,
            layers: 1,
            samples: 3,
            ..Default::default()
        };
        // SAFETY: POD struct copied into `rbuf[hsz..hsz + rsz]`.
        unsafe {
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<uapi::drm_aurora_pkt_render>(&bad_msaa).cast::<u8>(),
                rbuf.as_mut_ptr().add(hsz),
                rsz,
            );
        }
        assert!(ring::decode_packet(
            &*ok!(rbuf.get(..hsz + rsz)),
            &ring::RenderLimits::KUNIT,
            None
        )
        .is_err());
    }

    /// A render's `DRM_AURORA_SUB_ATTACHMENTS` is decoded where a queue runs two render pairs and
    /// refused elsewhere; its ranges are checked as stock checks an M5 render's hints
    /// (`Attachments::parse_into` and `validate_hint`, g17/command.rs:116-155).
    #[test]
    fn test_render_attachments_decode() {
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rsz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let ssz = core::mem::size_of::<uapi::drm_aurora_sub_hdr>();
        let attachment = |pointer, size| uapi::drm_aurora_attachment {
            pointer,
            size,
            pad: 0,
            flags: 0,
        };
        let decode =
            |list: &[uapi::drm_aurora_attachment], count: u16, lim: &ring::RenderLimits| {
                let mut buf = [0u8; 1024];
                let sub_bytes = ssz + core::mem::size_of_val(list);
                let hdr = uapi::drm_aurora_pkt_hdr {
                    type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16,
                    flags: 0,
                    size_bytes: (hsz + rsz + sub_bytes) as u32,
                };
                let body = uapi::drm_aurora_pkt_render {
                    width_px: 64,
                    height_px: 64,
                    layers: 1,
                    samples: 1,
                    sample_size_bytes: 8,
                    utile_width_px: 32,
                    utile_height_px: 32,
                    vdm_ctrl_stream_base: 0x10_1000_0000,
                    isp_scissor_base: 0x10_1000_1000,
                    ..Default::default()
                };
                let sub = uapi::drm_aurora_sub_hdr {
                    type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_ATTACHMENTS as u16,
                    count,
                    size_bytes: sub_bytes as u32,
                };
                let mut off = put_pod(&mut buf, 0, &hdr);
                off = put_pod(&mut buf, off, &body);
                off = put_pod(&mut buf, off, &sub);
                for a in list {
                    off = put_pod(&mut buf, off, a);
                }
                ring::decode_packet(buf.get(..off).ok_or(EFAULT)?, lim, None)
            };
        let two_pairs = ring::RenderLimits::KUNIT;
        let list = [
            attachment(0x40_0000_0000, 0x10_0000),
            attachment(0x40_0100_0000, 0x1000),
        ];
        let cmd = ok!(decode(&list, 2, &two_pairs));
        assert_eq!(
            &*ok!(cmd.attachments.ranges.get(..cmd.attachments.count)),
            &[
                (0x40_0000_0000, 0x40_0010_0000),
                (0x40_0100_0000, 0x40_0100_1000)
            ]
        );
        /* A queue on one render pair (the M5 Pro) is not offered the sub-block. */
        let one_pair = ring::RenderLimits {
            attachments: false,
            ..two_pairs
        };
        assert_eq!(decode(&list, 2, &one_pair).err(), Some(EOPNOTSUPP));
        /* The count matches the payload, from 1 to 16. */
        assert_eq!(decode(&list, 1, &two_pairs).err(), Some(EINVAL));
        assert_eq!(decode(&[], 0, &two_pairs).err(), Some(EINVAL));
        let full = [attachment(0x1000, 0x1000); 17];
        assert!(decode(&full[..16], 16, &two_pairs).is_ok());
        assert_eq!(decode(&full, 17, &two_pairs).err(), Some(EINVAL));
        /* Each entry is a range with zero pad and flags. */
        let bad = [
            attachment(0x1000, 0),
            attachment(u64::MAX, 2),
            uapi::drm_aurora_attachment {
                pad: 1,
                ..attachment(0x1000, 0x1000)
            },
            uapi::drm_aurora_attachment {
                flags: 1,
                ..attachment(0x1000, 0x1000)
            },
        ];
        for a in bad {
            assert_eq!(decode(&[a], 1, &two_pairs).err(), Some(EINVAL));
        }
    }

    /// Render packets are checked as stock checks them (g17/command.rs:850-880,
    /// g16/command.rs:1260-1290): utile shape, sample count, tile-buffer size, layers and the
    /// VDM and scissor bases, and on Classic the ZLS and PPP control bits.
    #[test]
    fn test_render_limits_match_stock() {
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rsz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let decode = |r: &uapi::drm_aurora_pkt_render, lim: &ring::RenderLimits| {
            let mut buf = [0u8; 512];
            let hdr = uapi::drm_aurora_pkt_hdr {
                type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16,
                flags: 0,
                size_bytes: (hsz + rsz) as u32,
            };
            let off = put_pod(&mut buf, 0, &hdr);
            put_pod(&mut buf, off, r);
            ring::decode_packet(buf.get(..hsz + rsz).ok_or(EFAULT)?, lim, None).map(|_| ())
        };
        let good = uapi::drm_aurora_pkt_render {
            width_px: 64,
            height_px: 64,
            layers: 1,
            samples: 4,
            sample_size_bytes: 8,
            utile_width_px: 32,
            utile_height_px: 16,
            vdm_ctrl_stream_base: 0x10_1000_0000,
            isp_scissor_base: 0x10_1000_1000,
            zls_ctrl: 0x0400_0022,
            ppp_ctrl: 0x203,
            ..Default::default()
        };
        let m5 = ring::RenderLimits::KUNIT;
        let g17p = ring::RenderLimits {
            samples8: false,
            ..m5
        };
        let classic = ring::RenderLimits {
            samples8: false,
            classic: true,
            ..m5
        };
        for lim in [&m5, &g17p, &classic] {
            assert!(decode(&good, lim).is_ok());
        }
        let older = uapi::drm_aurora_pkt_render {
            ta_prior_render: 2,
            frag_prior_render: 3,
            ..good
        };
        assert!(decode(&older, &m5).is_ok());
        let single = ring::RenderLimits {
            render_prior: false,
            ..m5
        };
        assert_eq!(decode(&older, &single).err(), Some(EINVAL));
        let prior = uapi::drm_aurora_pkt_render {
            ta_prior_render: 1,
            ta_prior_compute: 2,
            frag_prior_render: 1,
            frag_prior_compute: 3,
            ..good
        };
        assert!(decode(&prior, &m5).is_ok());
        for bad in [
            uapi::drm_aurora_pkt_render {
                ta_prior_render: 1 << 32,
                ..good
            },
            uapi::drm_aurora_pkt_render {
                ta_prior_compute: 1 << 32,
                ..good
            },
            uapi::drm_aurora_pkt_render {
                frag_prior_render: u64::MAX,
                ..good
            },
            uapi::drm_aurora_pkt_render {
                frag_prior_compute: 1 << 32,
                ..good
            },
        ] {
            assert_eq!(decode(&bad, &m5).err(), Some(EINVAL));
        }
        /* Utiles stock allows: 16x16, 32x16 and 32x32 (g17/command.rs:850-880). */
        for (w, h) in [(16, 16), (32, 16), (32, 32)] {
            let mut r = good;
            r.utile_width_px = w;
            r.utile_height_px = h;
            for lim in [&m5, &g17p, &classic] {
                assert!(decode(&r, lim).is_ok());
            }
        }
        let bad: [&dyn Fn(&mut uapi::drm_aurora_pkt_render); 10] = [
            &|r| {
                r.utile_width_px = 16;
                r.utile_height_px = 32;
            },
            &|r| r.utile_width_px = 8,
            &|r| r.samples = 0,
            &|r| r.samples = 3,
            &|r| r.layers = 0,
            &|r| r.sample_size_bytes = 64,
            &|r| r.vdm_ctrl_stream_base = 0,
            &|r| r.vdm_ctrl_stream_base |= 2,
            &|r| r.isp_scissor_base = 0,
            &|r| r.isp_scissor_base |= 1,
        ];
        for edit in bad {
            let mut r = good;
            edit(&mut r);
            for lim in [&m5, &g17p, &classic] {
                assert_eq!(decode(&r, lim).err(), Some(EINVAL));
            }
        }
        /* 8 samples on M5 only; a 4-byte aligned scissor base on Classic only. */
        let mut r = good;
        r.samples = 8;
        r.sample_size_bytes = 4;
        assert!(decode(&r, &m5).is_ok());
        assert_eq!(decode(&r, &g17p).err(), Some(EINVAL));
        let mut r = good;
        r.isp_scissor_base += 4;
        assert!(decode(&r, &classic).is_ok());
        assert_eq!(decode(&r, &m5).err(), Some(EINVAL));
        /* Classic: ZLS load/store bits in pairs, known bits only; PPP and ZLS pixel bits. */
        let classic_bad: [&dyn Fn(&mut uapi::drm_aurora_pkt_render); 5] = [
            &|r| r.zls_ctrl = 0x2,
            &|r| r.zls_ctrl |= 1,
            &|r| r.zls_ctrl = (r.zls_ctrl & !(3 << 25)) | (1 << 25),
            &|r| r.ppp_ctrl = 0x4,
            &|r| r.isp_zls_pixels = 0x8000_0000,
        ];
        for edit in classic_bad {
            let mut r = good;
            edit(&mut r);
            assert_eq!(decode(&r, &classic).err(), Some(EINVAL));
            assert!(decode(&r, &m5).is_ok());
        }
        /* Stock's tile buffers: 64 KiB on M5, 32 KiB on T6040 (G16S), 48 KiB on G15S/G16G/G17P. */
        for c in crate::chip::CHIPS.iter() {
            let want = if c.m5.is_some() && !c.is_g17p_silicon() {
                65536
            } else if c.is_sksm_v26b123() {
                32768
            } else {
                49152
            };
            assert_eq!(c.max_tile_buffer_bytes, want);
        }
    }

    /// A compute stream is a non-empty, 4-byte aligned range (stock g17/command.rs:1012-1020),
    /// at most 2 GiB on Classic (g16/command.rs:1413-1421).
    #[test]
    fn test_compute_stream_bounds_match_stock() {
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let csz = core::mem::size_of::<uapi::drm_aurora_pkt_compute>();
        let decode = |base: u64, end: u64, lim: &ring::RenderLimits| {
            let mut buf = [0u8; 128];
            let hdr = uapi::drm_aurora_pkt_hdr {
                type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
                flags: 0,
                size_bytes: (hsz + csz) as u32,
            };
            let c = uapi::drm_aurora_pkt_compute {
                cdm_ctrl_stream_base: base,
                cdm_ctrl_stream_end: end,
                ..Default::default()
            };
            let off = put_pod(&mut buf, 0, &hdr);
            put_pod(&mut buf, off, &c);
            ring::decode_packet(buf.get(..hsz + csz).ok_or(EFAULT)?, lim, None).map(|_| ())
        };
        let sksm = ring::RenderLimits::KUNIT;
        let classic = ring::RenderLimits {
            classic: true,
            compute_flags: sksm.compute_flags & !ring::COST_MASK,
            ..sksm
        };
        let base = 0x10_0000_4000u64;
        for lim in [&sksm, &classic] {
            assert!(decode(base, base + 4, lim).is_ok());
            for (b, e) in [
                (0, 0x100),
                (base | 2, base + 0x100),
                (base, base + 0x102),
                (base, base),
                (base + 0x100, base),
            ] {
                assert_eq!(decode(b, e, lim).err(), Some(EINVAL));
            }
        }
        let huge = base + (1 << 31) + 4;
        assert!(decode(base, huge, &sksm).is_ok());
        /* Only a placement packet accepts a compute count back above one. */
        let decode_cost = |prior_render: u64, prior_compute: u64, compute_flags, limits| {
            let mut buf = [0u8; 128];
            let hdr = uapi::drm_aurora_pkt_hdr {
                type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
                flags: 0,
                size_bytes: (hsz + csz) as u32,
            };
            let c = uapi::drm_aurora_pkt_compute {
                prior_render,
                prior_compute,
                compute_flags,
                cdm_ctrl_stream_base: base,
                cdm_ctrl_stream_end: base + 4,
                ..Default::default()
            };
            let off = put_pod(&mut buf, 0, &hdr);
            put_pod(&mut buf, off, &c);
            ring::decode_packet(buf.get(..hsz + csz).ok_or(EFAULT)?, limits, None).map(|_| ())
        };
        let decode_prior = |r, c| decode_cost(r, c, 0, &sksm);
        for flag in [ring::COST_AUTO, ring::COST_LIGHT, ring::COST_HEAVY] {
            assert!(decode_cost(0, u64::from(u32::MAX), flag, &sksm).is_ok());
            assert_eq!(decode_cost(0, 1 << 32, flag, &sksm).err(), Some(EINVAL));
            assert_eq!(decode_cost(0, 1, flag, &classic).err(), Some(EINVAL));
        }
        assert_eq!(
            decode_cost(0, 1, ring::COST_LIGHT | ring::COST_HEAVY, &sksm).err(),
            Some(EINVAL)
        );
        assert!(decode_prior(1, 1).is_ok());
        assert!(decode_prior(2, 0).is_ok());
        assert!(decode_prior(u64::from(u32::MAX), 0).is_ok());
        assert_eq!(decode_prior(1 << 32, 0).err(), Some(EINVAL));
        assert_eq!(decode_prior(0, 2).err(), Some(EINVAL));
        assert_eq!(decode_prior(0, 1 << 40).err(), Some(EINVAL));
        assert_eq!(decode(base, huge, &classic).err(), Some(EINVAL));
        assert!(decode(base, huge - 4, &classic).is_ok());
    }

    /// A compute command waits for the render its `prior_render` names and the renders before
    /// it, never a later one, as stock waits through the named prefix (g17/job.rs:56-107,
    /// g16/engine.rs:2202-2212): with the renders numbered in ring order, a barrier on render k
    /// waits for render k's FS kick only, on each pair the newest of renders 1..=k there.
    #[test]
    fn test_compute_waits_for_the_named_render_only() {
        use crate::queue::{fs_kick_through, RenderLog, RenderMark, Through, RENDER_LOG};
        let packet = |t: u32, prior: u64| {
            let mut c = ring::DecodedCmd::zeroed();
            c.pkt_type = t as u16;
            c.compute.prior_render = prior;
            c
        };
        let render = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER;
        let compute = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE;
        /* Ring order: r1 r2 r3 c(2) r4 r5 c(4) c(1) c(6) c(0). */
        let order = [
            (render, 0),
            (render, 0),
            (render, 0),
            (compute, 2),
            (render, 0),
            (render, 0),
            (compute, 4),
            (compute, 1),
            (compute, 6),
            (compute, 0),
        ];
        let mut renders = 0;
        let mut computes = 0;
        let mut targets = [None; 10];
        for ((t, prior), target) in order.iter().zip(targets.iter_mut()) {
            let mut c = packet(*t, *prior);
            ring::number(&mut c, &mut renders, &mut computes);
            *target = ring::render_target(&c);
        }
        assert_eq!(renders, 5);
        /* c(2) after r3 names r2; c(4) after r5 names r2; c(1) names r5; c(6) and c(0) none. */
        assert_eq!(
            targets,
            [
                None,
                None,
                None,
                Some(2),
                None,
                None,
                Some(2),
                Some(5),
                None,
                None
            ]
        );

        let mut log = ok!(RenderLog::new());
        let mark = |seq: u64, pair: u8, kick: u64| RenderMark {
            seq,
            kick,
            stamp: seq,
            pair,
            initbm: false,
        };
        /* r1..r5 on pair 0 at kicks 101..105. */
        for seq in 1..=5u64 {
            log.note(mark(seq, 0, 100 + seq));
        }
        let last = Some((44u32, 105u64));
        /* A barrier on r2 waits for r2's kick, not r5's, the newest in flight. */
        assert_eq!(log.through(2, 0), Through::At(mark(2, 0, 102)));
        assert_eq!(fs_kick_through(last, log.through(2, 0)), Some((44, 102)));
        assert_eq!(fs_kick_through(last, log.through(5, 0)), Some((44, 105)));
        /* A replay can move r2 past an overlapping r4 on the same pair. */
        let overlap = Some((44, 104));
        assert_eq!(log.render_wait(2, 0, last, overlap), overlap);
        assert_eq!(log.render_wait(2, 0, last, last), last);
        let mut replay = ok!(RenderLog::new());
        replay.note(mark(2, 0, 105));
        replay.note(mark(4, 0, 104));
        assert_eq!(replay.render_wait(2, 0, last, overlap), last);
        /* No render of pair 1: nothing to wait for there. */
        assert_eq!(log.through(5, 1), Through::Nothing);
        assert_eq!(fs_kick_through(None, log.through(5, 1)), None);
        /* A recovery left kick 103 the newest still running: never a later one. */
        assert_eq!(
            fs_kick_through(Some((44, 103)), log.through(5, 0)),
            Some((44, 103))
        );
        assert_eq!(fs_kick_through(None, log.through(5, 0)), None);

        /* Two pairs: r6 on pair 1, r7 on pair 0. A barrier on r6 waits for r6 on pair 1 and for
         * r5, the newest before it, on pair 0. */
        log.note(mark(6, 1, 201));
        log.note(mark(7, 0, 106));
        assert_eq!(log.through(6, 1), Through::At(mark(6, 1, 201)));
        assert_eq!(log.through(6, 0), Through::At(mark(5, 0, 105)));
        assert_eq!(log.through(7, 0), Through::At(mark(7, 0, 106)));

        /* A replay of r4 lands again after r7: a barrier on r4 or later waits for the replay. */
        log.note(mark(4, 0, 107));
        assert_eq!(log.through(4, 0), Through::At(mark(4, 0, 107)));
        assert_eq!(log.through(3, 0), Through::At(mark(3, 0, 103)));

        /* Classic wire stamps wrap while both sides of the boundary are still live. */
        let mut classic = ok!(RenderLog::new());
        for seq in 1..=3 {
            classic.note(mark(seq, 0, (1 << 24) - 2 + seq));
        }
        for (seq, target) in [(1, 0xffff_ff00), (2, 0), (3, 0x100)] {
            let expected = mark(seq, 0, (1 << 24) - 2 + seq);
            assert_eq!(classic.through(seq, 0), Through::At(expected));
            assert_eq!(expected.classic_target(), target);
        }

        /* Past the log's length the oldest numbers go, and no newer entry is replaced by an
         * older number's replay. A barrier whose renders may have gone waits for the newest. */
        let mut long = ok!(RenderLog::new());
        let n = RENDER_LOG as u64 + 3;
        for seq in 1..=n {
            long.note(mark(seq, 0, 1000 + seq));
        }
        long.note(mark(2, 0, 9999));
        assert_eq!(long.through(n, 0), Through::At(mark(n, 0, 1000 + n)));
        assert_eq!(long.through(3, 0), Through::Newest);
        assert_eq!(long.through(4, 0), Through::At(mark(4, 0, 1004)));
        assert_eq!(long.through(n, 1), Through::Newest);
    }

    #[test]
    fn test_g17p_render_waits_for_compute_replay() {
        use crate::queue::{render_compute_hold, CompThrough, ComputeLog, ComputeMark, KeepReason};
        let mut r = ring::DecodedCmd::zeroed();
        r.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        r.cseq = 5;
        let mut log = ok!(ComputeLog::new());
        let mark = |seq, kick| ComputeMark { seq, kick, stamp: kick, ch: 0 };
        log.note(mark(2, 9));
        log.note(mark(3, 10));
        log.note(mark(4, 11));

        // c3 and c4 were published, then parked. c5 is in the ordinary backlog.
        let hold = |r: &ring::DecodedCmd, first| render_compute_hold(r, 4, first);
        assert_eq!(hold(&r, Some(3)), None);
        r.render.ta_prior_compute = 4; // c2
        assert_eq!(hold(&r, Some(3)), None);
        r.render.frag_prior_compute = 3; // c3
        assert_eq!(hold(&r, None), None);
        assert_eq!(hold(&r, Some(3)), Some(KeepReason::Replay));
        r.render.ta_prior_compute = 1; // c5 still needs its ordinary lane dependency.
        assert_eq!(hold(&r, Some(3)), Some(KeepReason::Barrier));

        // Republishing c3 suffices for c3, even while c4 is still parked.
        log.note(mark(3, 12));
        r.render.ta_prior_compute = 3;
        assert_eq!(hold(&r, Some(4)), None);
        assert_eq!(log.through(2, 0), CompThrough::At(mark(2, 9)));
        assert_eq!(log.through(3, 0), CompThrough::At(mark(3, 12)));
        r.render.ta_prior_compute = 2; // c4
        assert_eq!(hold(&r, Some(4)), Some(KeepReason::Replay));
        assert_eq!(hold(&r, None), None);
    }

    /// Exact per-stage compute prefixes (`ComputeLog` + `resolve_render_compute_deps`):
    /// on G17P (`promote_frag_to_ta == false`), TA waits through `ta_target` and FS waits through
    /// newer `frag_target`; on M5 (`promote_frag_to_ta == true`), `frag_target` is unconditionally
    /// promoted onto TA (`ta_target.max(frag_target)`) for R1/R8 partial-render safety while
    /// keeping exact-prefix narrowing; stale slots left behind by sequence holes are ignored.
    #[test]
    fn test_render_exact_compute_prior_and_log() {
        use crate::queue::{
            comp_kick_through, resolve_render_compute_deps, CompThrough, ComputeLog, ComputeMark,
            RenderLog, RenderMark, Through, COMPUTE_LOG, RENDER_LOG,
        };
        let render_ty = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        let compute_ty = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;

        /* Sequence numbering across computes c1..c4 and renders with split TA/FS prefixes. */
        let mut renders = 0u64;
        let mut computes = 0u64;
        for _ in 0..4 {
            let mut c = ring::DecodedCmd::zeroed();
            c.pkt_type = compute_ty;
            ring::number(&mut c, &mut renders, &mut computes);
        }
        assert_eq!(computes, 4);
        let mut r = ring::DecodedCmd::zeroed();
        r.pkt_type = render_ty;
        r.render.ta_prior_compute = 3; // c2 (4 + 1 - 3)
        r.render.frag_prior_compute = 1; // c4 (4 + 1 - 1)
        ring::number(&mut r, &mut renders, &mut computes);
        assert_eq!(ring::render_compute_targets(&r), (Some(2), Some(4)));

        /* Out-of-range count-back waits for none. */
        r.render.ta_prior_compute = 5;
        r.render.frag_prior_compute = 0;
        assert_eq!(ring::render_compute_targets(&r), (None, None));

        /* Multi-channel ComputeLog: c1 on ch0 (kick 10), c2 on ch1 (kick 20),
         * c3 on ch0 (kick 11), c4 on ch2 (kick 30). */
        let mut log = ok!(ComputeLog::new());
        let mk = |seq: u64, ch: u8, kick: u64| ComputeMark {
            seq,
            kick,
            stamp: seq,
            ch,
        };
        log.note(mk(1, 0, 10));
        log.note(mk(2, 1, 20));
        log.note(mk(3, 0, 11));
        log.note(mk(4, 2, 30));

        let prior_kicks = [Some((50u32, 11u64)), Some((51u32, 20u64)), Some((52u32, 30u64))];
        assert_eq!(comp_kick_through(prior_kicks[0], log.through(2, 0)), Some((50, 10)));
        assert_eq!(comp_kick_through(prior_kicks[1], log.through(2, 1)), Some((51, 20)));
        assert_eq!(comp_kick_through(prior_kicks[2], log.through(2, 2)), None);

        /* G17P split prefix (`promote_frag_to_ta == false`): ta_target = c2 -> (ch0:10, ch1:20)
         * on TA; frag_target = c4 -> ch0 advances to 11 and ch2 adds 30 on FS, while ch1 stays
         * covered by TA (kick 20) and is not duplicated on FS. */
        let mut ta_deps = [(0u32, 0u64, 0u64); 8];
        let mut fs_deps = [(0u32, 0u64, 0u64); 4];
        let (ta_n, fs_n) = resolve_render_compute_deps(
            &log,
            &prior_kicks,
            Some(2),
            Some(4),
            false,
            1,
            &mut ta_deps,
            &mut fs_deps,
        );
        assert_eq!(ta_n, 2);
        assert_eq!(ta_deps[..ta_n], [(50, 10, 1), (51, 20, 1)]);
        assert_eq!(fs_n, 2);
        assert_eq!(fs_deps[..fs_n], [(50, 11, 1), (52, 30, 1)]);

        /* M5 unconditional promotion (`promote_frag_to_ta == true`, R1/R8): frag_target is
         * always promoted onto TA regardless of other_busy, while preserving exact-prefix
         * narrowing (ta=None, frag=c2 waits only through c2 on TA, skipping c3/c4, with 0 FS). */
        let (ta_n_m5_narrow, fs_n_m5_narrow) = resolve_render_compute_deps(
            &log,
            &prior_kicks,
            None,
            Some(2),
            true,
            1,
            &mut ta_deps,
            &mut fs_deps,
        );
        assert_eq!(ta_n_m5_narrow, 2);
        assert_eq!(ta_deps[..ta_n_m5_narrow], [(50, 10, 1), (51, 20, 1)]);
        assert_eq!(fs_n_m5_narrow, 0);

        let (ta_n2, fs_n2) = resolve_render_compute_deps(
            &log,
            &prior_kicks,
            Some(2),
            Some(4),
            true,
            1,
            &mut ta_deps,
            &mut fs_deps,
        );
        assert_eq!(ta_n2, 3);
        assert_eq!(ta_deps[..ta_n2], [(50, 11, 1), (51, 20, 1), (52, 30, 1)]);
        assert_eq!(fs_n2, 0);

        /* Overflow past 128 entries falls back conservatively to Newest. */
        let mut long = ok!(ComputeLog::new());
        let n = COMPUTE_LOG as u64 + 3;
        for seq in 1..=n {
            long.note(mk(seq, 0, 500 + seq));
        }
        assert_eq!(long.through(3, 0), CompThrough::Newest);
        assert_eq!(long.through(4, 0), CompThrough::At(mk(4, 0, 504)));
        assert_eq!(long.through(n, 1), CompThrough::Newest);

        /* Stale-slot hole guard (`ComputeLog` and `RenderLog`): skipping seq 129 leaves seq 1
         * sitting in slot 1 while seq 130 evicts seq 2 (on ch 0 / pair 0). Looking up through
         * target 5 on ch 0 / pair 0 must ignore the 128-stale seq 1 slot and return Newest. */
        let mut comp_hole = ok!(ComputeLog::new());
        comp_hole.note(mk(1, 0, 10));
        comp_hole.note(mk(2, 0, 11));
        for seq in 3..=(COMPUTE_LOG as u64) {
            comp_hole.note(mk(seq, 1, 100 + seq));
        }
        /* Skip COMPUTE_LOG + 1 (129); note COMPUTE_LOG + 2 (130), overwriting slot 2. */
        comp_hole.note(mk(COMPUTE_LOG as u64 + 2, 1, 900));
        assert_eq!(comp_hole.through(5, 0), CompThrough::Newest);
        assert_eq!(comp_hole.through(1, 0), CompThrough::Newest);
        assert_eq!(
            comp_hole.through(5, 1),
            CompThrough::At(mk(5, 1, 105))
        );

        let mut rend_hole = ok!(RenderLog::new());
        let rmk = |seq: u64, pair: u8, kick: u64| RenderMark {
            seq,
            kick,
            stamp: seq,
            pair,
            initbm: false,
        };
        rend_hole.note(rmk(1, 0, 10));
        rend_hole.note(rmk(2, 0, 11));
        for seq in 3..=(RENDER_LOG as u64) {
            rend_hole.note(rmk(seq, 1, 100 + seq));
        }
        rend_hole.note(rmk(RENDER_LOG as u64 + 2, 1, 900));
        assert_eq!(rend_hole.through(5, 0), Through::Newest);
        assert_eq!(rend_hole.through(1, 0), Through::Newest);
        assert_eq!(rend_hole.through(5, 1), Through::At(rmk(5, 1, 105)));
    }

    /// Proactive M5 TVB promotion latches sticky `want_tvb_promote` at >= 75% of
    /// `cmd::M5_TVB_BLOCKS` or on the first large render, and promotes each render pair at its
    /// next drained window without waiting for a `% 8 == 0` coincidence.
    #[test]
    fn test_m5_tvb_proactive_promotion() {
        use crate::queue::{
            m5_tvb_should_latch, m5_tvb_should_promote, M5_TVB_PROMOTE_THRESHOLD_PAGES,
        };
        assert_eq!(
            M5_TVB_PROMOTE_THRESHOLD_PAGES,
            (cmd::M5_TVB_BLOCKS * cmd::M5_PB_BLOCK_PAGES * 3 / 4) as u32
        );
        /* Small render below 75% peak pages does not latch. */
        assert!(!m5_tvb_should_latch(
            M5_TVB_PROMOTE_THRESHOLD_PAGES - 1,
            1280,
            720
        ));
        /* Peak pages >= 75% latches even on a small render. */
        assert!(m5_tvb_should_latch(M5_TVB_PROMOTE_THRESHOLD_PAGES, 64, 64));
        /* Large render (>= 1920x1080) latches proactively even at peak_pages == 0. */
        assert!(m5_tvb_should_latch(0, 1920, 1080));
        assert!(m5_tvb_should_latch(0, 2560, 1440));
        /* Once latched and after the first render clears initial reset (`submitted > 0`), any
         * drained, non-deferred, unpromoted pair promotes immediately; cheap guards short-circuit
         * before evaluating `deferred` or touching firmware cache lines via `drained`. */
        let mut drained_calls = 0u32;
        assert!(m5_tvb_should_promote(
            true,
            false,
            1,
            0,
            || false,
            || {
                drained_calls += 1;
                true
            }
        ));
        assert_eq!(drained_calls, 1);

        let mut never_def = 0u32;
        let mut never_drn = 0u32;
        assert!(!m5_tvb_should_promote(
            false,
            false,
            1,
            0,
            || {
                never_def += 1;
                false
            },
            || {
                never_drn += 1;
                true
            },
        ));
        assert!(!m5_tvb_should_promote(
            true,
            true,
            1,
            0,
            || {
                never_def += 1;
                false
            },
            || {
                never_drn += 1;
                true
            },
        ));
        assert!(!m5_tvb_should_promote(
            true,
            false,
            0,
            0,
            || {
                never_def += 1;
                false
            },
            || {
                never_drn += 1;
                true
            },
        ));
        assert!(!m5_tvb_should_promote(
            true,
            false,
            1,
            1,
            || {
                never_def += 1;
                false
            },
            || {
                never_drn += 1;
                true
            },
        ));
        assert!(!m5_tvb_should_promote(
            true,
            false,
            1,
            0,
            || true,
            || {
                never_drn += 1;
                true
            },
        ));
        assert_eq!(never_def, 0);
        assert_eq!(never_drn, 0);
        assert!(!m5_tvb_should_promote(true, false, 1, 0, || false, || false));
    }

    /// `ProgressTimeline` publishes `drm_aurora_queue_progress.completed_timeline` in strict
    /// cumulative order even when fences retire out of order, and stops writing after `detach`.
    #[test]
    fn test_progress_timeline_ordering() {
        let mut page = uapi::drm_aurora_queue_progress {
            ring_cons: 0,
            pad: 0,
            completed_timeline: 0,
        };
        let slot_a = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(21, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let slot_b = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(22, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (f5, s5) = ok!(slot_a.push(false));
        let (f6, s6) = ok!(slot_b.push(true));
        let (f7, s7) = ok!(slot_b.push(true));
        let (f8, s8) = ok!(slot_a.push(false));

        // SAFETY: `page` outlives `tl` and `tl.detach()` runs before `page` drops.
        let tl = ok!(unsafe { shim::ProgressTimeline::new(&raw mut page.completed_timeline) });
        tl.arm(ok!(shim::TimelineNode::new()), &f5, 5);
        tl.arm(ok!(shim::TimelineNode::new()), &f6, 6);
        tl.arm(ok!(shim::TimelineNode::new()), &f7, 7);
        tl.arm(ok!(shim::TimelineNode::new()), &f8, 8);
        assert_eq!(page.completed_timeline, 0);

        /* f6 and f7 complete out of order before f5: completed_timeline must stay 0! */
        assert_eq!(slot_b.retire_hardirq(s7, 1), 2);
        let _ = s6;
        assert_eq!(page.completed_timeline, 0);

        /* f5 completes: completed_timeline jumps across 5, 6, 7 to 7! */
        assert_eq!(slot_a.retire_hardirq(s5, 1), 1);
        assert_eq!(page.completed_timeline, 7);

        /* After detach, retiring f8 must not touch `page.completed_timeline` or UAF. */
        tl.detach();
        assert_eq!(slot_a.retire_hardirq(s8, 1), 1);
        assert_eq!(page.completed_timeline, 7);
    }

    /// A cumulative point chained behind an untracked ordinary timeline point (e.g. a deferred
    /// non-cumulative KICK A at T:1 followed by an empty sole-cumulative KICK B at T:2 using
    /// the signalled stub) must wait for T:1 before publishing T:2 on `completed_timeline`,
    /// while subsequent cumulative points (T:3) stay on the direct single-callback fast path.
    #[test]
    fn test_progress_timeline_waits_for_untracked_predecessor() {
        use kernel::dma_fence::RawDmaFence;
        let mut page = uapi::drm_aurora_queue_progress {
            ring_cons: 0,
            pad: 0,
            completed_timeline: 0,
        };
        let syncobj = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(23, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (f1, s1) = ok!(slot.push(false));
        let (f3, s3) = ok!(slot.push(false));

        /* KICK A: ordinary (non-cumulative) timeline output T:1 backed by unsignalled f1. */
        syncobj.add_point(ok!(kernel::dma_fence::FenceChain::new()), &f1, 1);
        let chain1 = ok!(syncobj.fence_get());
        assert!(!shim::fence_is_signaled(chain1.raw()));

        /* KICK B: empty kick with signalled stub and sole cumulative output T:2. */
        // SAFETY: `page` outlives `tl` and `tl.detach()` runs before `page` drops.
        let tl = ok!(unsafe { shim::ProgressTimeline::new(&raw mut page.completed_timeline) });
        let stub = shim::fence_stub();
        syncobj.add_point(ok!(kernel::dma_fence::FenceChain::new()), &stub, 2);
        tl.arm_syncobj(ok!(shim::TimelineNode::new()), &syncobj, &stub, 2);
        let chain2 = ok!(syncobj.fence_get());
        /* T:1 has not signalled: neither the syncobj chain nor completed_timeline may report 2. */
        assert!(!shim::fence_is_signaled(chain2.raw()));
        assert_eq!(page.completed_timeline, 0);

        /* KICK C: normal cumulative output T:3 chained directly behind T:2 (fast path). */
        syncobj.add_point(ok!(kernel::dma_fence::FenceChain::new()), &f3, 3);
        tl.arm_syncobj(ok!(shim::TimelineNode::new()), &syncobj, &f3, 3);
        assert_eq!(page.completed_timeline, 0);

        /* Retire T:1 (f1): chain1 signals via irq_work and completed_timeline advances to 2,
         * while T:3 stays pending until f3 retires. */
        assert_eq!(slot.retire_hardirq(s1, 1), 1);
        ok!(shim::fence_wait(chain1.raw(), 1000));
        ok!(shim::fence_wait(chain2.raw(), 1000));
        assert_eq!(page.completed_timeline, 2);

        /* Retire T:3 (f3): completed_timeline advances synchronously to 3. */
        assert_eq!(slot.retire_hardirq(s3, 1), 1);
        assert_eq!(page.completed_timeline, 3);
        tl.detach();
    }

    /// Classic renders of different VMs run side by side unless either has mesh shading, and
    /// none runs beside another VM's compute (stock g16/engine.rs:203-213 and 1597-1604). A
    /// render kept out is kept behind one fence of the work that keeps it out, found without
    /// allocating.
    #[test]
    fn test_classic_mesh_renders_exclude_other_vms() {
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(3, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (plain, _) = ok!(slot.push(false));
        let (mesh, last) = ok!(slot.push(false));
        let mut tr = fw::ClassicEngineTrack::new();
        let mut wait = None;
        ok!(tr.claim_render(1, false));
        tr.note_render(1, &plain, false, false);
        tr.release_render(1, false);
        /* Beside VM 1's render, VM 2's render goes on, its mesh render waits. */
        assert!(!tr.render_blockers(2, false, &mut wait));
        assert!(wait.is_none());
        assert!(!tr.render_blockers(2, true, &mut wait));
        assert!(wait.is_some());
        /* A VM never waits for itself. */
        wait = None;
        assert!(!tr.render_blockers(1, true, &mut wait));
        assert!(wait.is_none());
        /* A mesh render of VM 1 holds back VM 2's renders too, from its claim until it ends. */
        ok!(tr.claim_render(1, true));
        assert!(tr.render_blockers(2, false, &mut wait));
        tr.note_render(1, &mesh, true, false);
        tr.release_render(1, true);
        wait = None;
        assert!(!tr.render_blockers(2, false, &mut wait));
        assert!(wait.is_some());
        /* VM 2's mesh render waits behind VM 1's newest render. */
        wait = None;
        assert!(!tr.render_blockers(2, true, &mut wait));
        assert!(wait.is_some());
        assert_eq!(slot.retire_hardirq(last, 1), 2);
        wait = None;
        assert!(!tr.render_blockers(2, true, &mut wait));
        assert!(wait.is_none());
    }

    /// A Classic render that initializes its pair's parameter buffer (`InitBM`: the pair's first
    /// render since its allocators were written, the first after a recovery, the first of another
    /// VM) runs alone, as stock's G16 engine runs a priming render (g16/engine.rs:1580-1620,
    /// 1742-1752): it publishes only once no Classic work of any VM is in flight or being
    /// published, nothing else publishes while it waits for that, and nothing of any VM publishes
    /// behind it until it retires. On integ-11 + 1aa67d64d202, J773g's firmware crashed (EL1t,
    /// FAR 0xc, 7 renders in flight on pair 0) when gpubench's render.heavy 1080p fill started at
    /// depth 16 right after another client: InitBM, then 6 renders behind it at once.
    #[test]
    fn test_classic_initbm_runs_alone() {
        use vm::classic_initbm;
        /* First render since the allocators were written, after a recovery, of another VM. */
        assert!(classic_initbm(0, false, 1, 1));
        assert!(classic_initbm(2, true, 1, 1));
        assert!(classic_initbm(2, false, 1, 2));
        assert!(!classic_initbm(2, false, 1, 1));

        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(3, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (other, other_stamp) = ok!(slot.push(false));
        let (prime, prime_stamp) = ok!(slot.push(false));
        let mut tr = fw::ClassicEngineTrack::new();
        let mut wait = None;
        /* An idle engine: a priming render may go. */
        assert!(!tr.engine_busy(&mut wait));
        assert!(wait.is_none());
        /* VM 2's render in flight: VM 1's priming render waits for it... */
        ok!(tr.claim_render(2, false));
        assert!(tr.engine_busy(&mut wait));
        assert!(wait.is_none());
        tr.note_render(2, &other, false, false);
        tr.release_render(2, false);
        assert!(tr.engine_busy(&mut wait));
        assert!(wait.is_some());
        /* ...and while it waits, no other queue publishes; its own queue does. */
        let turn = fw::ClassicTurn { queue: 5, prio: 2 };
        tr.hold_drain(turn, 1, wait.take(), 100);
        assert!(tr.drain_holder(6, 100));
        assert!(!tr.drain_holder(5, 100));
        assert_eq!(slot.retire_hardirq(other_stamp, 1), 1);
        /* Its fence ended: the hold lasts the waiter grace, then goes. */
        assert!(tr.drain_holder(6, 200));
        assert!(!tr.drain_holder(6, 200 + fw::CLASSIC_WAITER_GRACE_NS));
        assert!(!tr.engine_busy(&mut wait));
        /* Claimed: the engine is the priming render's. */
        tr.hold_drain(turn, 1, None, 300);
        tr.release_drain(5);
        assert!(!tr.drain_holder(6, 300));
        /* Published: nothing of any VM goes behind it until it retires. */
        ok!(tr.claim_render(1, false));
        tr.note_render(1, &prime, false, true);
        tr.release_render(1, false);
        assert!(tr.initbm_blocker().is_some());
        assert_eq!(slot.retire_hardirq(prime_stamp, 2), 1);
        assert!(tr.initbm_blocker().is_none());
        assert!(!tr.engine_busy(&mut wait));
    }

    /// A Classic render that runs InitBM counts in flight on the device from its publication until
    /// it leaves its slot, retired, aborted or rolled back, and only once: a cross-engine barrier
    /// holds meanwhile, as stock's does while any live flight carries `InitBM`
    /// (g16/engine.rs:150-168, 4364-4371).
    #[test]
    fn test_classic_initbm_live_count() {
        use core::sync::atomic::{AtomicU32, Ordering};
        let live = ok!(kernel::sync::Arc::new(AtomicU32::new(0), GFP_KERNEL));
        let count = || live.load(Ordering::Acquire);
        let a = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(3, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let b = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(4, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (_f1, s1) = ok!(a.push(false));
        a.note_initbm(s1, &live);
        a.note_initbm(s1, &live);
        assert_eq!(count(), 1);
        /* A render without InitBM behind it, and one with it on another slot. */
        let (_f2, s2) = ok!(a.push(false));
        let (_f3, s3) = ok!(b.push(false));
        b.note_initbm(s3, &live);
        assert_eq!(count(), 2);
        /* Only the newest command can be marked. */
        a.note_initbm(s1, &live);
        assert_eq!(count(), 2);
        /* Retired. */
        assert_eq!(a.retire_hardirq(s2, 1), 2);
        assert_eq!(count(), 1);
        /* Aborted. */
        b.abort_all(ECANCELED);
        assert_eq!(count(), 0);
        /* Rolled back before it reached firmware. */
        let (_f4, s4) = ok!(a.push(false));
        a.note_initbm(s4, &live);
        assert_eq!(count(), 1);
        assert!(a.rollback(s4, ECANCELED));
        assert_eq!(count(), 0);
    }

    /// Stock's admission tests (g17/traversal.rs:118-276), `traversal` being `exclusive` here.
    const ADM_A: u64 = 1;
    const ADM_B: u64 = 2;
    const ADM_C: u64 = 3;

    /// Jobs are numbers; a job has ended when its bit is set in `ended`.
    fn adm_ended(mask: u64) -> impl Fn(&u32) -> bool {
        move |job| mask & (1 << job) != 0
    }

    #[test]
    fn test_admission_one_client_s_exclusive_commands_run_together() {
        let mut gate = admission::Admission::<u32>::new();
        assert_eq!(gate.exclusive(ADM_A, &1, adm_ended(0)), None);
        assert_eq!(gate.exclusive(ADM_A, &2, adm_ended(0)), None);
        // Asking again changes nothing.
        assert_eq!(gate.exclusive(ADM_A, &1, adm_ended(0)), None);
        assert!(gate.busy());
    }

    #[test]
    fn test_admission_another_client_s_exclusive_command_waits_for_the_running_one() {
        let mut gate = admission::Admission::<u32>::new();
        assert_eq!(gate.exclusive(ADM_A, &1, adm_ended(0)), None);
        assert_eq!(gate.exclusive(ADM_B, &2, adm_ended(0)), Some(1));
        // Still running: still refused, on the same job.
        assert_eq!(gate.exclusive(ADM_B, &2, adm_ended(0)), Some(1));
        // The running command ended: the refused client is admitted.
        assert_eq!(gate.exclusive(ADM_B, &2, adm_ended(1 << 1)), None);
    }

    #[test]
    fn test_admission_the_first_refused_client_goes_before_the_holder_s_next_command() {
        let mut gate = admission::Admission::<u32>::new();
        assert_eq!(gate.exclusive(ADM_A, &1, adm_ended(0)), None);
        assert_eq!(gate.exclusive(ADM_B, &2, adm_ended(0)), Some(1));
        // The holder's next command is behind ADM_B's refused command, not beside its own work.
        assert_eq!(gate.exclusive(ADM_A, &3, adm_ended(0)), Some(2));
        // ADM_A third client is behind the running work.
        assert_eq!(gate.exclusive(ADM_C, &4, adm_ended(0)), Some(1));
        // ADM_A's first command ended: ADM_A still waits for ADM_B's command, which is admitted next.
        assert_eq!(gate.exclusive(ADM_A, &3, adm_ended(1 << 1)), Some(2));
        assert_eq!(gate.exclusive(ADM_B, &2, adm_ended(1 << 1)), None);
        // And ADM_A is refused for ADM_B's running command, first in line again.
        assert_eq!(gate.exclusive(ADM_A, &3, adm_ended(1 << 1)), Some(2));
        assert_eq!(gate.exclusive(ADM_A, &3, adm_ended(1 << 1 | 1 << 2)), None);
    }

    #[test]
    fn test_admission_a_refused_command_that_ended_gives_up_its_place() {
        let mut gate = admission::Admission::<u32>::new();
        assert_eq!(gate.exclusive(ADM_A, &1, adm_ended(0)), None);
        assert_eq!(gate.exclusive(ADM_B, &2, adm_ended(0)), Some(1));
        // ADM_B's command was cancelled: ADM_A's next command is not held behind it.
        assert_eq!(gate.exclusive(ADM_A, &3, adm_ended(1 << 2)), None);
    }

    #[test]
    fn test_admission_a_client_with_the_limit_in_flight_waits_for_one_of_its_own() {
        let mut gate = admission::Admission::<u32>::new();
        for job in 0..16u32 {
            assert_eq!(gate.exclusive(ADM_A, &job, adm_ended(0)), None);
        }
        assert_eq!(gate.exclusive(ADM_A, &40, adm_ended(0)), Some(0));
        assert_eq!(gate.exclusive(ADM_A, &40, adm_ended(1 << 5)), None);
    }

    #[test]
    fn test_admission_other_clients_compute_waits_for_a_exclusive_command() {
        let mut gate = admission::Admission::<u32>::new();
        // Nothing traces rays: compute is never held, and nothing is remembered.
        assert_eq!(gate.compute(ADM_B, &9, adm_ended(0)), None);
        assert!(!gate.busy());
        assert_eq!(gate.exclusive(ADM_A, &1, adm_ended(0)), None);
        // The traversal client's own compute commands go on.
        assert_eq!(gate.compute(ADM_A, &2, adm_ended(0)), None);
        // Another client's waits for the traversal command.
        assert_eq!(gate.compute(ADM_B, &3, adm_ended(0)), Some(1));
        assert_eq!(gate.compute(ADM_C, &4, adm_ended(0)), Some(1));
        // The traversal command ended: both go on.
        assert_eq!(gate.compute(ADM_C, &4, adm_ended(1 << 1)), None);
        assert_eq!(gate.compute(ADM_B, &3, adm_ended(1 << 1)), None);
    }

    #[test]
    fn test_admission_a_compute_command_that_waited_runs_before_more_exclusive_work() {
        let mut gate = admission::Admission::<u32>::new();
        assert_eq!(gate.exclusive(ADM_A, &1, adm_ended(0)), None);
        assert_eq!(gate.compute(ADM_B, &2, adm_ended(0)), Some(1));
        // The traversal client's next command is behind ADM_B's compute command.
        assert_eq!(gate.exclusive(ADM_A, &3, adm_ended(0)), Some(2));
        // The first traversal command ended: the compute command is admitted and runs, and
        // the traversal client keeps waiting for it.
        assert_eq!(gate.compute(ADM_B, &2, adm_ended(1 << 1)), None);
        assert_eq!(gate.exclusive(ADM_A, &3, adm_ended(1 << 1)), Some(2));
        // The compute command ended: traversal work is admitted again.
        assert_eq!(gate.exclusive(ADM_A, &3, adm_ended(1 << 1 | 1 << 2)), None);
        // Compute of ADM_B waits again, and has the turn again.
        assert_eq!(gate.compute(ADM_B, &4, adm_ended(1 << 1 | 1 << 2)), Some(3));
    }

    #[test]
    fn test_admission_a_waiting_compute_command_does_not_hold_its_own_client_s_exclusive() {
        let mut gate = admission::Admission::<u32>::new();
        assert_eq!(gate.exclusive(ADM_A, &1, adm_ended(0)), None);
        assert_eq!(gate.compute(ADM_B, &2, adm_ended(0)), Some(1));
        // ADM_B's own traversal command is refused for ADM_A's running one, not for ADM_B's compute.
        assert_eq!(gate.exclusive(ADM_B, &3, adm_ended(0)), Some(1));
        assert_eq!(gate.exclusive(ADM_B, &3, adm_ended(1 << 1)), None);
    }

    #[test]
    fn test_admission_a_waiting_compute_command_that_ended_gives_up_its_turn() {
        let mut gate = admission::Admission::<u32>::new();
        assert_eq!(gate.exclusive(ADM_A, &1, adm_ended(0)), None);
        assert_eq!(gate.compute(ADM_B, &2, adm_ended(0)), Some(1));
        // The compute command was cancelled while it waited.
        assert_eq!(gate.exclusive(ADM_A, &3, adm_ended(1 << 2)), None);
        // Both traversal commands ended: ADM_B's next compute command goes on, nothing is left.
        assert_eq!(
            gate.compute(ADM_B, &5, adm_ended(1 << 1 | 1 << 2 | 1 << 3)),
            None
        );
        assert!(!gate.busy());
    }

    #[test]
    fn test_admission_a_waiting_compute_command_and_a_refused_client_both_get_their_turn() {
        let mut gate = admission::Admission::<u32>::new();
        assert_eq!(gate.exclusive(ADM_A, &1, adm_ended(0)), None);
        // ADM_B's traversal command is first in line, ADM_C's compute command waited.
        assert_eq!(gate.exclusive(ADM_B, &2, adm_ended(0)), Some(1));
        assert_eq!(gate.compute(ADM_C, &3, adm_ended(0)), Some(1));
        // ADM_A's next command is behind ADM_C's compute command.
        assert_eq!(gate.exclusive(ADM_A, &4, adm_ended(0)), Some(3));
        // ADM_A's first command ended. ADM_C's compute command runs; both traversal clients wait for it.
        let first = 1 << 1;
        assert_eq!(gate.compute(ADM_C, &3, adm_ended(first)), None);
        assert_eq!(gate.exclusive(ADM_B, &2, adm_ended(first)), Some(3));
        assert_eq!(gate.exclusive(ADM_A, &4, adm_ended(first)), Some(3));
        // It ended: ADM_B, first in line, is admitted; ADM_A is behind ADM_B's command.
        let compute = first | 1 << 3;
        assert_eq!(gate.exclusive(ADM_A, &4, adm_ended(compute)), Some(2));
        assert_eq!(gate.exclusive(ADM_B, &2, adm_ended(compute)), None);
        assert_eq!(gate.exclusive(ADM_A, &4, adm_ended(compute)), Some(2));
        // ADM_B's command ended: ADM_A is admitted, and nothing else is left.
        assert_eq!(gate.exclusive(ADM_A, &4, adm_ended(compute | 1 << 2)), None);
        assert_eq!(
            gate.compute(ADM_C, &5, adm_ended(compute | 1 << 2 | 1 << 4)),
            None
        );
        assert!(!gate.busy());
    }

    #[test]
    fn test_admission_everything_ended_leaves_nothing_behind() {
        let mut gate = admission::Admission::<u32>::new();
        assert_eq!(gate.exclusive(ADM_A, &1, adm_ended(0)), None);
        assert_eq!(gate.exclusive(ADM_B, &2, adm_ended(0)), Some(1));
        assert_eq!(gate.compute(ADM_C, &3, adm_ended(0)), Some(1));
        assert_eq!(gate.compute(ADM_C, &3, adm_ended(0b1110)), None);
        assert!(!gate.busy());
    }

    /// An admitted job ends when its fence signals, or at once if it is never committed. Until
    /// it is committed it has no fence for a command it keeps out to wait for: the backlog
    /// worker polls it until then (`wait_committed`), and no longer.
    #[test]
    fn test_admission_job_ends_with_its_command() {
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(3, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let dropped = ok!(admission::Job::new());
        drop(admission::Ticket::new(dropped.clone()));
        assert!(dropped.ended());
        assert!(dropped.wait_committed(1).is_ok());

        let job = ok!(admission::Job::new());
        let ticket = admission::Ticket::new(job.clone());
        assert!(!job.ended());
        assert_eq!(job.wait_committed(1).err(), Some(ETIMEDOUT));
        assert!(job.fence().is_none());
        let (fence, stamp) = ok!(slot.push(false));
        ticket.commit(&fence);
        assert!(!job.ended());
        /* Committed and not yet ended: the poll is over, and the fence is what to wait for. */
        assert!(job.wait_committed(1).is_ok());
        assert!(job.fence().is_some());
        assert_eq!(slot.retire_hardirq(stamp, 1), 1);
        assert!(job.ended());
        assert!(job != dropped && job == job.clone());
    }

    /// Queue priorities map to stock's firmware profiles (hw/t8140.rs:416-434,
    /// g17/fw/m5/queue.rs:8-48), and a retained record takes another class's words.
    #[test]
    fn test_sksm_policy_matches_stock() {
        use uapi::drm_aurora_queue_priority_DRM_AURORA_PRIORITY_HIGH as HIGH;
        use uapi::drm_aurora_queue_priority_DRM_AURORA_PRIORITY_LOW as LOW;
        use uapi::drm_aurora_queue_priority_DRM_AURORA_PRIORITY_MEDIUM as MEDIUM;
        use uapi::drm_aurora_queue_priority_DRM_AURORA_PRIORITY_REALTIME as REALTIME;
        let of = |p, m5| {
            let s = ok!(cmd::SksmPolicy::of(p, m5));
            (s.prio, s.policy, s.qos_class, s.qos_share)
        };
        assert_eq!(of(HIGH, false), (1, 2, 0x0f, 0x2000));
        assert_eq!(of(MEDIUM, false), (2, 2, 0x0f, 0x2000));
        assert_eq!(of(LOW, false), (3, 2, 0x0f, 0x2000));
        assert_eq!(of(HIGH, true), (1, 0, 20, 8192));
        assert_eq!(of(MEDIUM, true), (2, 2, 4, 8192));
        assert_eq!(of(LOW, true), (3, 0, 20, 8192));
        assert!(cmd::SksmPolicy::of(REALTIME, false).is_err());

        let word = |r: &[u8], o: usize| {
            u32::from_le_bytes([
                *ok!(r.get(o)),
                *ok!(r.get(o + 1)),
                *ok!(r.get(o + 2)),
                *ok!(r.get(o + 3)),
            ])
        };
        let medium = ok!(cmd::SksmPolicy::of(MEDIUM, true));
        let high = ok!(cmd::SksmPolicy::of(HIGH, true));
        let mut rec = [0u8; 0x80];
        cmd::encode_sksm_queue_record(&mut rec, true, 1, 2, 3, 4, &medium, 7);
        assert_eq!(
            (word(&rec, 0x28), word(&rec, 0x2c), word(&rec, 0x3c)),
            (2, 2, 2)
        );
        assert_eq!(
            (&rec[0x30..0x36], word(&rec, 0x34) >> 16),
            (&[0u8; 6][..], 0xffff)
        );
        /* Firmware owns +0x40 once the queue ran; a class change invalidates it. */
        rec[0x40..0x44].copy_from_slice(&5u32.to_le_bytes());
        cmd::put_sksm_queue_record_policy(&mut rec, true, &medium);
        assert_eq!(word(&rec, 0x40), 5);
        cmd::put_sksm_queue_record_policy(&mut rec, true, &high);
        assert_eq!(
            (word(&rec, 0x28), word(&rec, 0x3c), word(&rec, 0x40)),
            (1, 0, u32::MAX)
        );
        assert_eq!(&rec[0x30..0x38], &[0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff]);
        let mut g17p = [0u8; 0xc0];
        let low = ok!(cmd::SksmPolicy::of(LOW, false));
        cmd::encode_sksm_queue_record(&mut g17p, false, 1, 2, 3, 4, &low, 7);
        assert_eq!(
            (word(&g17p, 0x28), word(&g17p, 0x40), word(&g17p, 0x48)),
            (3, 2, 7)
        );
    }

    /// Each tier takes the render and compute flags stock's does (g16/command.rs:550-592 and
    /// 687-692, g17/command.rs:65-72, 842-849 and 999-1013).
    #[test]
    fn test_packet_flags_match_stock() {
        use uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_AS_BUILD as AS_BUILD;
        use uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS as NO_QUERY;
        use uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_USES_MATRIX as MATRIX;
        use uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION as VISIBLE;
        use uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT as MESH;
        use uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_NO_VERTEX_CLUSTERING as NO_CLUSTER;
        use uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_SHADER_WRITES as WRITES;
        use uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_VERTEX_SCRATCH as SCRATCH;
        use uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS as WHOLE;
        const COMMON: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES
            | uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_DBIAS_IS_INT
            | uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES
            | MESH;
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rsz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let csz = core::mem::size_of::<uapi::drm_aurora_pkt_compute>();
        let render = |flags: u32, lim: &ring::RenderLimits| {
            let mut buf = [0u8; 512];
            let hdr = uapi::drm_aurora_pkt_hdr {
                type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16,
                flags: 0,
                size_bytes: (hsz + rsz) as u32,
            };
            let r = uapi::drm_aurora_pkt_render {
                render_flags: flags,
                width_px: 64,
                height_px: 64,
                layers: 1,
                samples: 1,
                sample_size_bytes: 8,
                utile_width_px: 32,
                utile_height_px: 32,
                vdm_ctrl_stream_base: 0x10_1000_0000,
                isp_scissor_base: 0x10_1000_1000,
                ..Default::default()
            };
            let off = put_pod(&mut buf, 0, &hdr);
            put_pod(&mut buf, off, &r);
            ring::decode_packet(buf.get(..hsz + rsz).ok_or(EFAULT)?, lim, None).map(|_| ())
        };
        let compute = |flags: u32, lim: &ring::RenderLimits| {
            let mut buf = [0u8; 128];
            let hdr = uapi::drm_aurora_pkt_hdr {
                type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
                flags: 0,
                size_bytes: (hsz + csz) as u32,
            };
            let c = uapi::drm_aurora_pkt_compute {
                cdm_ctrl_stream_base: 0x10_0000_4000,
                cdm_ctrl_stream_end: 0x10_0000_8000,
                compute_flags: flags,
                ..Default::default()
            };
            let off = put_pod(&mut buf, 0, &hdr);
            put_pod(&mut buf, off, &c);
            ring::decode_packet(buf.get(..hsz + csz).ok_or(EFAULT)?, lim, None).map(|_| ())
        };
        /* (chip, render flags taken, compute flags taken) */
        let tiers = [
            (0x6030, COMMON | NO_CLUSTER, AS_BUILD | NO_QUERY),
            (0x8132, COMMON, AS_BUILD | NO_QUERY),
            (0x8140, COMMON, AS_BUILD | NO_QUERY),
            (
                0x6050,
                COMMON | WRITES | WHOLE,
                MATRIX | VISIBLE | NO_QUERY | ring::COST_MASK,
            ),
        ];
        for (id, takes, comp_takes) in tiers {
            let spec = ok!(chip::lookup_by_id(id));
            let lim = ring::RenderLimits::of(spec);
            assert!(render(takes, &lim).is_ok());
            for bit in 0..32 {
                let f = 1u32 << bit;
                if takes & f != 0 {
                    assert!(render(f, &lim).is_ok());
                } else if f == SCRATCH && spec.is_classic() {
                    assert_eq!(render(f, &lim).err(), Some(EOPNOTSUPP));
                } else {
                    assert_eq!(render(f, &lim).err(), Some(EINVAL));
                }
                if comp_takes & f != 0 {
                    assert!(compute(f, &lim).is_ok());
                } else {
                    assert_eq!(compute(f, &lim).err(), Some(EINVAL));
                }
            }
        }
    }

    #[test]
    fn test_uat_sparse_single_page_and_permissions() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let ro = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ;
        let wo = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let none = 0u32;

        /* Verify WO sets PXN (bit 53) & clears UXN (bit 54); NONE sets both */
        let pte_wo = uat::encode_user_pte(0x5000_0000, wo);
        let pte_none = uat::encode_user_pte(0x5000_0000, none);
        assert_ne!(pte_wo & (1u64 << 53), 0);
        assert_eq!(pte_wo & (1u64 << 54), 0);
        assert_ne!(pte_none & (1u64 << 53), 0);
        assert_ne!(pte_none & (1u64 << 54), 0);

        /* Single-page sparse zero mapping replicates one PA across 4 virtual pages */
        ok!(pt.map_user_range(0x1_0000_0000, 0x6000_0000, 4 * 16384, ro, true));
        /* Replacing a live sparse PTE with a real mapping */
        ok!(pt.map_user_range(0x1_0000_0000, 0x7000_0000, 16384, ro, true));
        assert_eq!(pt.lookup(0x1_0000_0000) & uat::PTE_ADDR_MASK, 0x7000_0000);
        for i in 1..4u64 {
            let pte = pt.lookup(0x1_0000_0000 + i * 16384);
            assert_eq!(pte & uat::PTE_ADDR_MASK, 0x6000_0000);
        }
        assert_eq!(pt.unmap_range(0x1_0000_0000, 4 * 16384), 4);
    }

    #[test]
    fn test_classic_qinfo_and_sched_ctx_encoders() {
        let mut sctx = [0u8; 0x38];
        cmd::encode_classic_sched_ctx(&mut sctx);
        assert_eq!(sctx[0x00], 0xff);
        assert_eq!(sctx[0x01], 0xff);
        assert_eq!(sctx[0x05], 0x01);
        assert_eq!(sctx[0x26], 0x02);
        assert_eq!(sctx[0x33], 0xff);

        let mut notif = [0u8; 0x118];
        cmd::encode_classic_notifier(&mut notif, 0xffff_fc20_0000_4000, 7);
        assert_eq!(
            u64::from_le_bytes(ok!(notif[0x00..0x08].try_into())),
            0xffff_fc20_0000_4000
        );
        assert_eq!(u32::from_le_bytes(ok!(notif[0x24..0x28].try_into())), 7);
        assert_eq!(u32::from_le_bytes(ok!(notif[0x114..0x118].try_into())), 1);

        let mut qbuf: KVec<u8> = ok!(KVec::with_capacity(0x24c0, GFP_KERNEL));
        ok!(qbuf.resize(0x24c0, 0, GFP_KERNEL));
        /* Verify both M4 (is_g15s=false, header=0x80) and M3 Pro (is_g15s=true, header=0x88) */
        for (is_g15s, hdr) in [(false, 0x80u64), (true, 0x88u64)] {
            cmd::encode_classic_qinfo(
                &mut qbuf,
                is_g15s,
                0xffff_fc20_0001_0000,
                0xffff_fc20_0002_0000,
                0xffff_fc20_0003_0000,
                0xffff_fc20_0004_0000,
                0xffff_fc20_0005_0000,
            );
            assert_eq!(
                u64::from_le_bytes(ok!((*ok!(qbuf.get(0x18..0x20))).try_into())),
                0xffff_fc20_0004_0000 + hdr
            );
            assert_eq!(
                u64::from_le_bytes(ok!((*ok!(qbuf.get(0x78..0x80))).try_into())),
                0xffff_fc20_0005_0000
            );
            assert_eq!(
                u64::from_le_bytes(ok!((*ok!(qbuf.get(0x80..0x88))).try_into())),
                if is_g15s { 4 } else { 0 }
            );
        }
    }

    #[test]
    fn test_initdata_mmio_regmap_all_chips() {
        let entry_sz = core::mem::size_of::<abi::FwRegmapEntry>();
        let mut hw: KVec<u8> = ok!(KVec::with_capacity(0x2000, GFP_KERNEL));
        ok!(hw.resize(0x2000, 0, GFP_KERNEL));
        for spec in &chip::CHIPS {
            hw.fill(0);
            initdata::populate_mmio_regmap(spec, spec.default_sgx_phys, None, &mut hw);
            /* Slot 0 is always populated with a non-zero physical base and FW aperture VA */
            let base_pa = u64::from_le_bytes(ok!((*ok!(hw.get(0x640..0x648))).try_into()));
            let va_start = u64::from_le_bytes(ok!((*ok!(hw.get(0x648..0x650))).try_into()));
            assert_ne!(base_pa, 0);
            assert!(va_start >= initdata::FW_MMIO_APERTURE_42BIT);
            /* Slot 17 (SGX base) must be populated on EVERY Apple Silicon GPU */
            let s17 = 0x640 + 17 * entry_sz;
            let s17_pa = u64::from_le_bytes(ok!((*ok!(hw.get(s17..s17 + 8))).try_into()));
            let s17_sz = u32::from_le_bytes(ok!((*ok!(hw.get(s17 + 0x10..s17 + 0x14))).try_into()));
            assert_eq!(s17_pa, spec.default_sgx_phys);
            assert_ne!(s17_sz, 0);
            /* M5 Pro/Max/Ultra (T6050) MCC slot 3 instances are spaced by 32 MiB (0x200_0000) */
            if spec.chip_id == 0x6050 {
                let s3 = ok!(spec.mmio.windows.iter().find(|win| win.slot == 3));
                for i in 1..s3.count() {
                    assert_eq!(s3.instance(i) - s3.instance(i - 1), 0x200_0000);
                }
                let total = u32::from_le_bytes(ok!((*ok!(
                    hw.get(0x640 + 3 * entry_sz + 0x10..0x640 + 3 * entry_sz + 0x14)
                ))
                .try_into()));
                assert_eq!(total, s3.elem_size * s3.count() as u32);
            }
        }
        /* The M5 Ultra's windows of both dies (stock g17/fw/m5/initdata.rs:3884-3917): slot 20
         * twelve cluster windows, the last four off the 2 MiB grid, slot 24 four per die. */
        let ultra = ok!(chip::select_t6050(0x0b06_1100, 0x0002_040a));
        let win = |slot: u8| ultra.mmio.windows.iter().find(|w| w.slot == slot);
        assert_eq!(
            (
                ok!(win(3)).count(),
                ok!(win(20)).count(),
                ok!(win(24)).count()
            ),
            (8, 12, 8)
        );
        assert_eq!(ok!(win(20)).instance(8), 0x35a_8000);
        assert_eq!(ok!(win(24)).instance(4), 0x40_00ec_0000);
        assert_eq!((ok!(win(13)).count(), ok!(win(59)).count()), (1, 4));
        hw.fill(0);
        initdata::populate_mmio_regmap(ultra, ultra.default_sgx_phys, None, &mut hw);
        for (slot, total) in [
            (20usize, 12 * 0x40000u32),
            (24, 8 * 0x10000),
            (59, 4 * 0x60000),
        ] {
            let o = 0x640 + slot * entry_sz;
            let pa = u64::from_le_bytes(ok!((*ok!(hw.get(o..o + 8))).try_into()));
            let sz = u32::from_le_bytes(ok!((*ok!(hw.get(o + 0x10..o + 0x14))).try_into()));
            assert_eq!(
                pa,
                ultra.default_sgx_phys + ok!(win(slot as u8)).instance(0)
            );
            assert_eq!(sz, total);
        }
    }

    #[test]
    fn test_classic_governor_as_stock() {
        use power::{demand, smooth, top_of, utilization, Governor, FLOOR, RAMP_WINDOW_NS};
        use power::{PSTATE_MAX, WINDOW_NS};
        /* stock g16/power/policy.rs tests, with the ten-row top state. */
        const TOP: u32 = 9;
        const T: u64 = 1_000_000_000;
        let w = WINDOW_NS;
        assert_eq!(utilization(w / 4, w), 25);
        assert_eq!(utilization(2 * w, w), 100);
        assert_eq!(utilization(0, 0), 100);
        assert_eq!(utilization(u64::MAX, u64::MAX), 100);
        assert_eq!(smooth(100, 0, w), 75);
        assert_eq!(smooth(100, 0, 4 * w), 0);
        assert_eq!(demand(FLOOR, 70, 0, TOP), TOP);
        assert_eq!(demand(4, 50, 0, TOP), 5);
        assert_eq!(demand(TOP, 5, 80, TOP), TOP);
        assert_eq!(demand(6, 20, 20, TOP), 5);
        assert_eq!(demand(TOP, 0, 5, TOP), FLOOR);
        assert_eq!(demand(FLOOR, 25, 24, TOP), FLOOR);
        assert_eq!(
            (top_of(10), top_of(11), top_of(12), top_of(0)),
            (9, 10, PSTATE_MAX, FLOOR)
        );
        let started = || {
            let mut g = Governor::new(TOP);
            assert_eq!(g.govern(T, TOP, false), FLOOR);
            g
        };
        /* Busy time runs from publication to drain (busy_time_runs_from_publication_to_drain). */
        let mut g = started();
        g.busy(T + 1_000_000);
        g.busy(T + 3_000_000);
        g.idle(T + 6_000_000);
        g.idle(T + 9_000_000);
        assert_eq!(g.govern(T + w - 1, TOP, false), FLOOR);
        assert_eq!(g.govern(T + w, TOP, false), FLOOR);
        assert_eq!(g.average, 6);
        /* A busy engine reaches the top; idle, it is polled back to the floor and left alone
         * (an_idle_engine_is_polled_back_to_the_floor_and_then_left_alone). */
        let mut g = started();
        g.busy(T);
        for n in 1..=8 {
            assert_eq!(g.govern(T + n * w, TOP, true), TOP);
        }
        let mut now = T + 8 * w;
        /* Busy at the top: steady until the window's close, where the service runs again. */
        assert_eq!(g.steady_until(TOP), Some(now + w));
        assert_eq!(g.next_check(now, TOP), Some(w));
        assert_eq!(g.govern(now + w - 1, TOP, true), TOP);
        assert_eq!(g.steady_until(TOP), Some(now + w));
        g.idle(now);
        assert_eq!(g.steady_until(TOP), None);
        let mut passes = 0;
        while g.decaying() {
            assert_eq!(g.next_check(now, TOP), Some(w));
            now += w;
            g.govern(now, TOP, false);
            passes += 1;
            assert!(passes <= 10);
        }
        assert!(g.demand == FLOOR && passes > 1);
        assert_eq!(g.next_check(now, TOP), None);
        /* An 80% burst from the floor reaches the top at the ramp window, a 50% one steps once
         * (fast_ramp_raises_active_bursts_while_preserving_decay_and_cooling_ceiling). */
        let mut g = started();
        g.top = PSTATE_MAX;
        let mut t = T;
        for _ in 0..20 {
            g.busy(t);
            g.idle(t + 200_000);
            t += 250_000;
        }
        g.busy(t);
        assert_eq!(g.govern(t, PSTATE_MAX, true), PSTATE_MAX);
        let mut g = started();
        g.top = PSTATE_MAX;
        g.busy(T);
        g.idle(T + 2_500_000);
        g.busy(T + RAMP_WINDOW_NS);
        assert_eq!(g.govern(T + RAMP_WINDOW_NS, PSTATE_MAX, true), FLOOR + 1);
        /* Light 60 Hz frames never pump to the top and settle on the floor. */
        let mut g = started();
        g.top = PSTATE_MAX;
        let mut now = T;
        for _ in 0..10 {
            g.busy(now);
            assert!(g.govern(now + 2_500_000, PSTATE_MAX, true) <= FLOOR + 1);
            g.idle(now + 2_500_000);
            now += 16_666_667;
            assert!(g.govern(now, PSTATE_MAX, false) <= FLOOR + 1);
        }
        assert_eq!(g.demand, FLOOR);
    }

    #[test]
    fn test_m5_region_c_freelist_and_canonical_resv() {
        let mut rc: KVec<u8> = ok!(KVec::with_capacity(0x1ca0, GFP_KERNEL));
        ok!(rc.resize(0x1ca0, 0, GFP_KERNEL));
        initdata::encode_m5_region_c(&mut rc, 13, 0x1_8244, 3500);
        let rd32 = |off: usize| -> u32 {
            u32::from_le_bytes(ok!((*ok!(rc.get(off..off + 4))).try_into()))
        };
        let rd16 = |off: usize| -> u16 {
            u16::from_le_bytes(ok!((*ok!(rc.get(off..off + 2))).try_into()))
        };
        /* Base + common26 (+4 shift at 0x38) + M5 shifts */
        assert_eq!(rd32(0x0024), 0xbb8);
        assert_eq!(rd32(0x0030), 1);
        assert_eq!(rd32(0x0034), 1);
        assert_eq!(rd32(0x0038), 1);
        assert_eq!(rd32(0x0040), 0x78);
        assert_eq!(rd16(0x0058), 0xffff);
        assert_eq!(rd16(0x005a), 0x28);
        assert_eq!(rd16(0x005c), 0xffff);
        assert_eq!(rd32(0x0062), 1);
        assert_eq!(rd32(0x0066), 1);
        assert_eq!(rd32(0x006a), 3);
        assert_eq!(*ok!(rc.get(0x006e)), 1);
        assert_eq!(rd32(0x007c), 1);
        assert_eq!(rd32(0x0088), 0x1_8244);
        assert_eq!(rd32(0x008c), 1300);
        assert_eq!(rd32(0x0090), 1300);
        assert_eq!(rd32(0x009c), 1400);
        assert_eq!(rd32(0x07c8), 3500);
        assert_eq!(rd32(0x07e4), 0x3f19_999a);
        assert_eq!(rd32(0x07f4), 1);
        assert_eq!(rd32(0x09a0), 0x28);
        assert_eq!(rd32(0x09c0), 2);
        assert_eq!(rd32(0x09c4), 40);
        assert_eq!(rd32(0x09d4), 50);
        assert_eq!(rd32(0x09e0), 50);
        assert_eq!(rd32(0x1c30), 250);
        assert_eq!(*ok!(rc.get(0x1c45)), 1);
        assert_eq!(rd32(0x1c80), 0x300);
        assert_eq!(rd32(0x1c84), 0x100);

        /* M5 freelist control: compute (+0x7c=1,+0x80=1) vs render (+0x7c=0,+0x80=4) */
        let mut fl = [0u8; 0x100];
        cmd::encode_sksm_freelist_m5(
            &mut fl,
            1,
            0x11_0000_0000,
            0x11_0001_0000,
            0xffff_fe00_0000_0000,
            8,
            8192,
            0x40_0000,
            0x4000,
            false,
        );
        assert_eq!(u32::from_le_bytes(ok!(fl[0x7c..0x80].try_into())), 1);
        assert_eq!(u32::from_le_bytes(ok!(fl[0x80..0x84].try_into())), 1);
        cmd::encode_sksm_freelist_m5(
            &mut fl,
            129,
            0x12_0000_0000,
            0x12_0001_0000,
            0xffff_fe00_0000_0000,
            16,
            16384,
            0x40_0000,
            0x4000,
            true,
        );
        assert_eq!(u32::from_le_bytes(ok!(fl[0x7c..0x80].try_into())), 0);
        assert_eq!(u32::from_le_bytes(ok!(fl[0x80..0x84].try_into())), 4);

        /* M5 canonical arena [0x80..0x90) is reserved while Mesa RO shadow [0x60..0x80) stays open */
        let m5 = ok!(chip::CHIPS.iter().find(|c| c.chip_id == 0x6050));
        assert!(vm::Vm::va_overlaps_reserved(
            m5,
            0x10_0000_0000,
            0x10_0200_0000,
            0x80_0400_0000,
            0x80_0440_0000
        ));
        assert!(vm::Vm::va_overlaps_reserved(
            m5,
            0x10_0000_0000,
            0x10_0200_0000,
            0x81_0000_0000,
            0x81_0004_0000
        ));
        assert!(!vm::Vm::va_overlaps_reserved(
            m5,
            0x10_0000_0000,
            0x10_0200_0000,
            0x71_0000_0000,
            0x71_0004_0000
        ));
    }

    /// `ranges` (non-zero entries) must be page aligned and pairwise disjoint.
    fn assert_disjoint_aligned(ranges: &[(u64, u64)]) {
        let mask = (chip::PAGE_SIZE as u64) - 1;
        for (i, &(a, an)) in ranges.iter().enumerate() {
            if an == 0 {
                continue;
            }
            assert_eq!(a & mask, 0);
            assert_eq!(an & mask, 0);
            for &(b, bn) in (*ok!(ranges.get(i + 1..))).iter() {
                assert!(bn == 0 || a + an <= b || b + bn <= a);
            }
        }
    }

    #[test]
    fn test_graph_range_tables_and_classic_spans() {
        /* Every range a pooled SKSM graph maps comes from one table: the client and lower-table
         * ranges teardown unmaps are page aligned and disjoint, each lower-table range is also
         * a client range (so one unbind plus the graph's drop removes both), all of it sits in
         * VA the driver reserves from user VM_BIND, and graphs of different QIDs never overlap. */
        let m5 = ok!(chip::lookup_by_id(0x6050));
        let g17p = ok!(chip::lookup_by_id(0x8140));
        let page = chip::PAGE_SIZE as u64;
        for (spec, is_m5) in [(g17p, false), (m5, true)] {
            let mut all: KVec<(u64, u64)> = KVec::new();
            let mut check = |client: &[(u64, u64)], lower: &[(u64, u64)]| {
                assert_disjoint_aligned(client);
                for &(va, n) in lower.iter().filter(|r| r.1 != 0) {
                    assert!(client.contains(&(va, n)));
                }
                for &(va, n) in client.iter().filter(|r| r.1 != 0) {
                    assert!(vm::Vm::va_overlaps_reserved(spec, 0, 0, va, va + page));
                    assert!(vm::Vm::va_overlaps_reserved(
                        spec,
                        0,
                        0,
                        va + n - page,
                        va + n
                    ));
                    ok!(all.push((va, n), GFP_KERNEL));
                }
            };
            for qid in 32..64u32 {
                let lay = queue::SksmComputeLayout::new(is_m5, qid);
                check(&lay.client_ranges(), &lay.lower_ranges());
            }
            for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
                let lay = queue::SksmRenderLayout::new(cmd::PbLayout::new(is_m5, 24 << 30), pair);
                check(&lay.client_ranges(), &lay.lower_ranges());
                let (n, blk, stride) = lay.tvb_geometry();
                assert!(n >= 1 && blk as u64 <= stride);
                assert_eq!(
                    lay.range(queue::RendObj::Tvb).1,
                    (n as u64 - 1) * stride + blk as u64
                );
            }
            assert_disjoint_aligned(&all);
        }
        /* M5 client VMs never get firmware-writable graph pages. */
        for m in queue::SKSM_COMPUTE_MAPS.iter() {
            assert!(m.perm(true) != queue::ClientPerm::FwRw);
        }
        for m in queue::SKSM_RENDER_MAPS.iter() {
            assert!(m.perm(true) != queue::ClientPerm::FwRw);
        }
        /* No client VM can write a kick ring or a descriptor: stock gives clients read-only views
         * of them (g17/kick.rs:505-508, g17/queue/compute.rs:452-456,
         * g17/queue/render/memory.rs:72-90). */
        for is_m5 in [false, true] {
            for m in queue::SKSM_COMPUTE_MAPS.iter() {
                if matches!(
                    m.obj,
                    queue::CompObj::KickRing | queue::CompObj::Descriptors
                ) {
                    assert!(matches!(
                        m.perm(is_m5),
                        queue::ClientPerm::Ro | queue::ClientPerm::None
                    ));
                }
            }
            for m in queue::SKSM_RENDER_MAPS.iter() {
                if matches!(
                    m.obj,
                    queue::RendObj::TaKickRing
                        | queue::RendObj::FsKickRing
                        | queue::RendObj::Descriptors
                ) {
                    assert_eq!(m.perm(is_m5), queue::ClientPerm::Ro);
                }
            }
        }

        /* One Classic render pair's pool is what J773g measured pinned per pair (124,688 kB). */
        assert_eq!(vm::CLASSIC_RENDER_POOL_BYTES, 124_688 * 1024);
        /* The memory each pooled SKSM graph charges is what idle J714s and J700 pinned per graph
         * after a run (four compute and three render graphs, all clients gone). An M5 render
         * graph no longer holds a pool (64 MiB of blocks, an 8 MiB directory and a 16 KiB block
         * list, 73,744 KiB): its owners' pools are built to their plans and go with them. Its
         * TVB backing grows with the block count. The other objects use 10,592 KiB. */
        for (is_m5, compute_kib, render_kib) in [(true, 40_976, 35_168), (false, 23_616, 55_456)] {
            for qid in 32..64u32 {
                assert_eq!(
                    queue::SksmComputeLayout::new(is_m5, qid).pinned_bytes(),
                    compute_kib * 1024
                );
            }
            for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
                assert_eq!(
                    queue::SksmRenderLayout::new(cmd::PbLayout::new(is_m5, 24 << 30), pair)
                        .pinned_bytes(),
                    render_kib * 1024
                );
            }
        }

        /* Each Classic pass-slot span covers its tilemap (the highest object) and never reaches
         * the next slot. */
        let ranges = &vm::CLASSIC_RENDER_CLIENT_RANGES;
        assert_eq!(ranges.len(), 6 + vm::CLASSIC_RENDER_SLOTS);
        for s in 0..vm::CLASSIC_RENDER_SLOTS {
            let (base, size) = *ok!(ranges.get(6 + s));
            assert!(size >= 0x28_0000 + vm::CLASSIC_TILEMAP_BYTES as u64);
            if s + 1 < vm::CLASSIC_RENDER_SLOTS {
                assert!(base + size <= ok!(ranges.get(7 + s)).0);
            }
        }
    }

    /// A pool's tables are seeded in place, without a temporary of the whole table area:
    /// computed a qword at a time (`table_qword`) and written only where they hold anything
    /// (`table_spans`), which gives a fresh (zero) pool exactly what `encode_tables` gives, as
    /// stock initializes them in its mapped backing (g17/freelist.rs:391-409).
    #[test]
    fn test_sksm_pool_tables_in_place() {
        for (is_m5, is_render) in [(false, false), (false, true), (true, false), (true, true)] {
            let l = queue::SksmPoolLayout::new(is_m5, is_render, 0x70_0410_0000u64);
            let buf = KVVec::<u8>::with_capacity(l.table_bytes, GFP_KERNEL);
            assert!(buf.is_ok());
            let Ok(mut buf) = buf else { return };
            assert!(buf.resize(l.table_bytes, 0, GFP_KERNEL).is_ok());
            l.encode_tables(&mut buf);
            let spans = l.table_spans();
            let mut mismatches = 0usize;
            let mut outside = 0usize;
            for q in 0..l.table_bytes / 8 {
                let mut w = [0u8; 8];
                w.copy_from_slice(ok!(buf.get(q * 8..q * 8 + 8)));
                let want = u64::from_le_bytes(w);
                if l.table_qword(q) != want {
                    mismatches += 1;
                }
                let off = q * 8;
                let inside = spans.iter().any(|&(o, n)| off >= o && off < o + n);
                if want != 0 && !inside {
                    outside += 1;
                }
            }
            assert_eq!(mismatches, 0);
            assert_eq!(outside, 0);
            /* The spans are a small part of the area the temporary covered. */
            let written: usize = spans.iter().map(|&(_, n)| n).sum();
            assert!(written * 8 <= l.table_bytes);
        }
    }

    #[test]
    fn test_sksm_pool_tables_reseed() {
        for (is_m5, is_render) in [(false, false), (false, true), (true, false), (true, true)] {
            let gva = 0x70_0410_0000u64;
            let l = queue::SksmPoolLayout::new(is_m5, is_render, gva);
            assert!(l.table_bytes < l.total);
            assert_eq!(l.total, l.table_bytes + l.blocks * l.blk_bytes);
            let mut fresh: KVVec<u8> = ok!(KVVec::with_capacity(l.table_bytes, GFP_KERNEL));
            ok!(fresh.resize(l.table_bytes, 0, GFP_KERNEL));
            l.encode_tables(&mut fresh);
            let first_block = gva + l.table_bytes as u64;
            let rd = |b: &[u8], off: usize| {
                u64::from_le_bytes(ok!((*ok!(b.get(off..off + 8))).try_into()))
            };
            /* Page entry 0 is the first page of block 0 on both formats. */
            assert_eq!(rd(&fresh, 0), first_block);
            /* A previous owner's planted address is undone by a re-seed. */
            let mut dirty: KVVec<u8> = ok!(KVVec::with_capacity(l.table_bytes, GFP_KERNEL));
            ok!(dirty.resize(l.table_bytes, 0xa5, GFP_KERNEL));
            l.encode_tables(&mut dirty);
            assert!(dirty[..] == fresh[..]);
            if !is_m5 {
                /* G17P run list: render rows are 0x40 apart, compute rows 8. */
                let stride = if is_render { 0x40 } else { 8 };
                let run1 = rd(&fresh, 0x20_0000 + stride);
                assert_eq!(
                    run1 & 0x0000_ffff_ffff_f000,
                    first_block + l.blk_bytes as u64
                );
            }
        }
    }

    #[test]
    fn test_isp_bgobjvals() {
        /* Bits 7:0 alone (the stencil clear value) get the default upper bits; a full value
         * passes through unchanged. */
        let mut pkt = uapi::drm_aurora_pkt_render {
            isp_bgobjvals: 0x5a,
            ..Default::default()
        };
        assert_eq!(cmd::isp_bgobjvals(&pkt), 0x35a);
        pkt.isp_bgobjvals = 0x0012_345a;
        assert_eq!(cmd::isp_bgobjvals(&pkt), 0x0012_345a);
    }

    #[test]
    fn test_tvb_firmware_step_and_budget() {
        for (m5, slots, bytes) in [
            (true, cmd::PbLayout::new(true, 24 << 30).slots, 0x80000u64),
            (false, cmd::G17P_PB_BLOCK_SLOTS, 0x20000),
        ] {
            let layout = tvb::Layout::new(cmd::PbLayout::new(m5, 24 << 30));
            let limit = 128 << 20;
            let room = limit - limit / 8;
            assert_eq!(layout.step(48, room - 10 * bytes, limit), 10);
            assert_eq!(layout.step(48, room - 10 * bytes + 1, limit), 0);
            assert_eq!(layout.step(48, u64::MAX, limit), 0);
            assert_eq!(layout.step(48, 0, 0), 10);
            assert_eq!(layout.step(slots - 4, room - 3 * bytes, limit), 3);
            assert_eq!(layout.step(slots - 1, 0, limit), 0);
            assert_eq!(layout.step(slots, 0, limit), 0);
        }
    }

    #[test]
    fn test_tvb_firmware_append() {
        for (m5, size, slots, table, control, stride) in [
            (
                true,
                cmd::PbLayout::new(true, 24 << 30).bytes(),
                cmd::PbLayout::new(true, 24 << 30).slots,
                0x4000,
                0x300,
                17u32,
            ),
            (false, 0x48000, 0xd1a, 0x40000, 0x20000, 5),
        ] {
            let layout = tvb::Layout::new(cmd::PbLayout::new(m5, 24 << 30));
            let gva = target::target_arena_start(m5, false);
            let first = ((gva - 0x10_0000_0000) / 0x8000) as u32;
            let mut words: KVVec<u32> = ok!(KVVec::with_capacity(size / 4, GFP_KERNEL));
            ok!(words.resize(size / 4, 0xfeed_beef, GFP_KERNEL));
            let total = slots - 3;
            let before = [total, total, total - 8];
            let after = [total, total, total - 2];
            for (i, word) in after.iter().enumerate() {
                *ok!(words.get_mut(control / 4 + i)) = *word as u32;
            }
            let pb = fw::FwObj::kunit_view(words.as_mut_ptr().cast(), size, true);
            let mut extensions = ok!(KVec::with_capacity(1, GFP_KERNEL));
            let mut pending = Some(gva);
            let append = ok!(layout.plan(before, after, gva, 10));
            assert!(append.commit(&pb, &mut pending, &mut extensions));
            assert!(pending.is_none());
            assert_eq!(extensions.first(), Some(&gva));
            assert_eq!(words[control / 4], 7);
            assert_eq!(words[control / 4 + 1], 7);
            assert_eq!(words[control / 4 + 2], after[2] as u32);
            for i in 0..10 {
                let slot = (total + i) % slots;
                assert_eq!(words[table / 4 + slot * 2], first + i as u32 * stride);
                assert_eq!(words[table / 4 + slot * 2 + 1], 0);
            }
            // No writes to the adjacent blocks, firmware's page list or PB state.
            for at in [
                table + 7 * 8,
                table + (total - 1) * 8,
                0x8000,
                0x34,
                0x3c,
                0x40,
                0x54,
            ] {
                assert_eq!(words[at / 4], 0xfeed_beef);
            }
        }
    }

    #[test]
    fn test_tvb_firmware_request_identity() {
        let mut req = fw::TvbGrowReq {
            token: 52,
            vm_slot: 7,
            buffer_slot: 3,
            counter: 0x1234,
            subpipe: 2,
            halt_count: 0x1_0000_0003,
        };
        assert!(req.current(true, req.halt_count));
        assert!(!req.current(false, req.halt_count));
        assert!(!req.current(true, req.halt_count + 1));
        assert_eq!(tvb::pair(3), Some(1));
        for slot in [0, 1, 2 + fw::SKSM_RENDER_GRAPH_SLOTS as u32, u32::MAX] {
            assert!(tvb::pair(slot).is_none());
        }
        assert!(req.matches(52, 7));
        assert!(!req.matches(52, 8));
        assert!(!req.matches(53, 7));
        req.vm_slot = -1;
        assert!(req.matches(52, 8));
        assert!(!req.matches(53, 8));
        for grew in [true, false] {
            let mut reply = [0u8; 64];
            req.reply(&mut reply, grew);
            let expected = [
                abi::DEVCTL_TVB_GROW_REPLY,
                u32::from(grew),
                3,
                u32::MAX,
                0x1234,
                2,
                3,
                1,
            ];
            for (i, word) in expected.into_iter().enumerate() {
                assert_eq!(&reply[4 * i..4 * i + 4], &word.to_le_bytes());
            }
        }
    }

    #[test]
    fn test_tvb_firmware_unknown_and_backpressure() {
        let mut queue = ok!(KBox::new(fw::TvbGrowQueue::new(), GFP_KERNEL));
        let mut req = fw::TvbGrowReq {
            buffer_slot: 2,
            vm_slot: -1,
            ..Default::default()
        };
        assert!(queue.owner(req).is_none());
        req.buffer_slot = u32::MAX;
        assert!(queue.owner(req).is_none());
        for counter in 0..31 {
            req.counter = counter;
            assert!(queue.enqueue(req));
            assert!(queue.enqueue(req));
        }
        req.counter = 31;
        #[repr(align(8))]
        struct Slot(abi::FwEventRecord);
        let mut record = Slot(abi::FwEventRecord {
            tag: abi::EVENT_TAG_TVB_GROW.to_le(),
            words: [0; 17],
        });
        record.0.words[2] = req.counter.to_le();
        let mut cons = 255;
        let mut consumer = 255u32.to_le();
        for full in [true, false] {
            // SAFETY: the aligned slot and cursor are private to this test.
            let event = unsafe {
                fw::take_event(&record.0, &mut consumer, &mut cons, false, |r| {
                    queue.enqueue(r)
                })
            };
            assert_eq!(event.is_none(), full);
            assert_eq!(cons, if full { 255 } else { 0 });
            assert_eq!(u32::from_le(consumer), cons);
            if full {
                assert!(queue.finish());
            }
        }
        assert!(!queue.finish());
    }

    #[test]
    fn test_tvb_firmware_race_rollback() {
        for m5 in [true, false] {
            let layout = tvb::Layout::new(cmd::PbLayout::new(m5, 24 << 30));
            let gva = target::target_arena_start(m5, false);
            let before = [48, 48, 40];
            // Consumption is allowed up to committed. Neither a second publisher
            // nor a rewind of the read cursor can inherit this reservation.
            assert!(layout.plan(before, [48, 48, 48], gva, 10).is_some());
            for after in [[49, 49, 40], [48, 47, 40], [48, 48, 39], [48, 48, 49]] {
                assert!(layout.plan(before, after, gva, 10).is_none());
            }
            assert!(layout.plan([1, 1, 2], [1, 1, 2], gva, 1).is_none());
            assert!(layout
                .plan(before, before, target::target_arena_end(m5, false), 1)
                .is_none());
            // Losing the reserved backing slot leaves the mapping with the rollback
            // guard and no published entry, even with an otherwise valid append.
            let mut words: KVVec<u32> = ok!(KVVec::with_capacity(0x48000 / 4, GFP_KERNEL));
            ok!(words.resize(0x48000 / 4, 0, GFP_KERNEL));
            let pb = fw::FwObj::kunit_view(words.as_mut_ptr().cast(), 0x48000, true);
            let mut extensions = KVec::new();
            let mut pending = Some(gva);
            let append = ok!(layout.plan(before, before, gva, 10));
            assert!(!append.commit(&pb, &mut pending, &mut extensions));
            assert_eq!(pending, Some(gva));
            assert!(extensions.is_empty());
            assert!(words.iter().all(|&v| v == 0));
        }
    }

    #[test]
    fn test_pb_growth_matches_stock() {
        use crate::abi::put_u32;
        use cmd::{
            G17P_PB_BLOCK_SLOTS as SLOTS, G17P_PB_BLOCK_TABLE as BT, G17P_PB_CONTROL as CTL,
        };
        const BYTES: usize = 0x48000;
        let stride: u64 = 0x28000;
        let mut blocks: KVec<u64> = ok!(KVec::with_capacity(112, GFP_KERNEL));
        for i in 0..48u64 {
            ok!(blocks.push(0x10_02e0_0000 + i * stride, GFP_KERNEL));
        }
        for i in 0..64u64 {
            ok!(blocks.push(0x10_4200_8000 + i * stride, GFP_KERNEL));
        }
        let graph = |n: usize| {
            let mut out: KVVec<u8> = ok!(KVVec::with_capacity(BYTES, GFP_KERNEL));
            ok!(out.resize(BYTES, 0, GFP_KERNEL));
            cmd::encode_sksm_pb_graph(
                &mut out,
                cmd::PbLayout::new(false, 24 << 30),
                0xffff_fe00_0010_0000,
                0x10_0200_0000,
                0x10_0202_0000,
                0xffff_fe00_0020_0000,
                &*ok!(blocks.get(..n)),
                0x10_0204_0000,
                0x10_0206_0000,
                3,
            );
            out
        };
        let rd = |b: &[u8], off: usize| {
            u32::from_le_bytes([
                *ok!(b.get(off)),
                *ok!(b.get(off + 1)),
                *ok!(b.get(off + 2)),
                *ok!(b.get(off + 3)),
            ])
        };
        let fresh = graph(112);

        /* An idle growth of a fresh heap leaves the graph a fresh one of the grown size. */
        let mut g = graph(48);
        let r = ok!(cmd::encode_sksm_pb_growth(
            &mut g,
            48,
            &*ok!(blocks.get(48..)),
            true
        ));
        assert_eq!(
            r,
            cmd::SksmPbGrowth {
                total: 112,
                pages: Some(448)
            }
        );
        put_u32(&mut g, CTL, r.total);
        put_u32(&mut g, CTL + 4, r.total);
        assert!(g[..] == fresh[..]);

        /* A busy pair's growth only fills the block table after the inventory. */
        let mut g = graph(48);
        put_u32(&mut g, CTL + 8, 5);
        let mut before = graph(48);
        put_u32(&mut before, CTL + 8, 5);
        let r = ok!(cmd::encode_sksm_pb_growth(
            &mut g,
            48,
            &*ok!(blocks.get(48..)),
            false
        ));
        assert_eq!(
            r,
            cmd::SksmPbGrowth {
                total: 112,
                pages: None
            }
        );
        assert!(*ok!(g.get(..BT + 48 * 8)) == *ok!(before.get(..BT + 48 * 8)));
        assert!(
            *ok!(g.get(BT + 48 * 8..BT + 112 * 8)) == *ok!(fresh.get(BT + 48 * 8..BT + 112 * 8))
        );
        assert!(*ok!(g.get(BT + 112 * 8..)) == *ok!(before.get(BT + 112 * 8..)));

        /* Around the end of the block table: the inventory runs from the read cursor, the new
         * blocks wrap to slot 0, and the page list starts at the oldest retained block. */
        let mut g = graph(48);
        for slot in 0xcd0..0xd10usize {
            put_u32(&mut g, BT + slot * 8, 0x10 * slot as u32);
        }
        put_u32(&mut g, CTL, 0xd10);
        put_u32(&mut g, CTL + 4, 0xd10);
        put_u32(&mut g, CTL + 8, 0xcd0);
        let r = ok!(cmd::encode_sksm_pb_growth(
            &mut g,
            64,
            &*ok!(blocks.get(48..)),
            true
        ));
        assert_eq!(
            r,
            cmd::SksmPbGrowth {
                total: 0x36,
                pages: Some(512)
            }
        );
        let first_new = rd(&fresh, BT + 48 * 8);
        assert_eq!(rd(&g, BT + 0xd19 * 8), first_new + 9 * 5);
        assert_eq!(rd(&g, BT), first_new + 10 * 5);
        assert_eq!(rd(&g, 0x8000), 0xcd00);
        assert_eq!(rd(&g, 0x8000 + 63 * 16 + 12), 0x10 * 0xd0f + 3);
        assert_eq!(rd(&g, 0x8000 + 64 * 16), first_new);
        assert_eq!(rd(&g, 0x8000 + 127 * 16 + 12), first_new + 63 * 5 + 3);
        assert_eq!(
            [rd(&g, 0x34), rd(&g, 0x3c), rd(&g, 0x40), rd(&g, 0x54)],
            [512, 0x36, 0xcd0, 511]
        );

        /* Refused without a byte written: a full block table (one slot stays empty), cursors
         * firmware would not leave, blocks outside the compact window or off its 32 KiB page. */
        let mut cases: [(u32, u32, u32, u64, Error); 6] = [
            (0xd00, 0xd00, 0, 0, ENOSPC),
            (48, 47, 0, 0, EINVAL),
            (SLOTS as u32, SLOTS as u32, 0, 0, EINVAL),
            (48, 48, SLOTS as u32, 0, EINVAL),
            (48, 48, 0, 0x4000, EINVAL),
            (48, 48, 0, 0, EINVAL),
        ];
        cases[5].3 = 0x0f_ffff_8000u64.wrapping_sub(*ok!(blocks.get(48)));
        for (total, committed, read, skew, err) in cases {
            let mut g = graph(48);
            put_u32(&mut g, CTL, total);
            put_u32(&mut g, CTL + 4, committed);
            put_u32(&mut g, CTL + 8, read);
            let mut want = graph(48);
            want[..].copy_from_slice(&g);
            let mut added = [0u64; 64];
            for (a, &b) in added.iter_mut().zip((*ok!(blocks.get(48..))).iter()) {
                *a = b.wrapping_add(skew);
            }
            assert_eq!(
                cmd::encode_sksm_pb_growth(&mut g, 48, &added, true),
                Err(err)
            );
            assert!(g[..] == want[..]);
        }
    }

    #[test]
    fn test_m5_tvb_chunks() {
        let mut chunks = [0; 3];
        let mut i = 0;
        ok!(queue::tvb_chunks(145, true, |n| {
            chunks[i] = n;
            i += 1;
            Ok(())
        }));
        assert_eq!(chunks, [64, 64, 17]);
        for err in [ENOMEM, ENOSPC, EIO] {
            let mut made = 0;
            let result = queue::tvb_chunks(145, true, |n| {
                if made != 0 {
                    return Err(err);
                }
                made += n;
                Ok(())
            });
            assert_eq!(made, 64);
            assert_eq!(result, if err == EIO { Err(err) } else { Ok(()) });
            assert_eq!(queue::tvb_chunks(64, true, |_| Err(err)), Err(err));
        }
    }

    #[test]
    fn test_m5_tvb_initial_size_and_pb_header() {
        let rd = |b: &[u8], o: usize| u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]]);
        let slice = queue::sksm_render_compact_slice(true, false);
        /* Every M5 render graph starts with 48 blocks of 512 KiB at a
         * 544 KiB stride (32 KiB guards), inside its own slice; G17P is unchanged. */
        for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
            let lay = queue::SksmRenderLayout::new(cmd::PbLayout::new(true, 24 << 30), pair);
            assert_eq!(lay.tvb_geometry(), (48, 0x80000, 0x88000));
            assert_eq!(lay.tvb_bytes(), 24 << 20);
            let (va, len) = lay.range(queue::RendObj::Tvb);
            let base = queue::SKSM_RENDER_COMPACT_BASE + u64::from(pair) * slice;
            assert_eq!(va, base + 0x01c0_0000);
            assert_eq!(len, 47 * 0x88000 + 0x80000);
            assert!(va + len <= base + slice);
            /* Nothing else of the graph's slice lies in its TVB. */
            for &(o, n) in lay.client_ranges().iter() {
                if n != 0 && (o, n) != (va, len) && o >= base && o < base + slice {
                    assert!(o + n <= va || o >= va + len);
                }
            }
            assert_eq!(
                queue::SksmRenderLayout::new(cmd::PbLayout::new(false, 24 << 30), pair)
                    .tvb_geometry(),
                (48, 0x20000, 0x28000)
            );
        }
        let layout = cmd::PbLayout::new(true, 24 << 30);
        assert_eq!((layout.slots, layout.slots / 3), (2475, 825));
        assert_eq!((layout.pages_off, layout.page_bytes), (0xc000, 0x28000));
        assert_eq!(cmd::PbLayout::new(true, 16 << 30).slots, 1650);
        assert_eq!(cmd::PbLayout::new(true, u64::MAX).slots, 2673);
        assert_eq!(cmd::PbLayout::new(true, 0).slots, 165);

        /* The PB graph of a fresh 48-block heap, whatever the memory held before. */
        let n = cmd::M5_TVB_BLOCKS;
        let mut blocks = [0u64; 48];
        for (i, b) in blocks.iter_mut().take(n).enumerate() {
            *b = 0x10_03c0_0000 + (i as u64) * 0x88000;
        }
        let mut pb: KVVec<u8> = ok!(KVVec::with_capacity(layout.bytes(), GFP_KERNEL));
        ok!(pb.resize(layout.bytes(), 0xee, GFP_KERNEL));
        cmd::encode_sksm_pb_graph(
            &mut pb,
            layout,
            0xffff_fe00_0010_0000,
            0x10_0200_0000,
            0x10_0203_0000,
            0xffff_fe00_0020_0000,
            &*ok!(blocks.get(..n)),
            0x10_0204_0000,
            0x10_0206_0000,
            3,
        );
        let pages = (n * 16) as u32;
        assert_eq!(rd(&pb, 0x30), 0x28000); /* page list bytes */
        assert_eq!(rd(&pb, 0x34), pages);
        assert_eq!(rd(&pb, 0x38), 2475); /* capacity */
        assert_eq!(rd(&pb, 0x3c), n as u32);
        assert_eq!(rd(&pb, 0x54), pages - 1);
        assert_eq!(rd(&pb, 0x58), 0x80000);
        assert_eq!(rd(&pb, 0x7c), 2475 * 16); /* maximum */
        assert_eq!(rd(&pb, 0x80), 825 * 16); /* normal maximum */
        /* The heap is below the normal maximum, and the page list holds the maximum. */
        assert!(rd(&pb, 0x34) < rd(&pb, 0x80) && rd(&pb, 0x80) < rd(&pb, 0x7c));
        assert!(rd(&pb, 0x7c) as usize * 4 <= rd(&pb, 0x30) as usize);
        /* Inventory: every block committed, firmware's read cursor at 0, reset requested. */
        assert_eq!(rd(&pb, 0x300), n as u32);
        assert_eq!(rd(&pb, 0x304), n as u32);
        assert_eq!(rd(&pb, 0x308), 0);
        assert_eq!(rd(&pb, 0x360), 1);
        /* Block table and page list name exactly the heap's blocks; every other slot of the
         * capacity is zero. */
        for slot in 0..layout.slots {
            let first = if slot < n {
                ((*ok!(blocks.get(slot)) - 0x10_0000_0000) / 0x8000) as u32
            } else {
                0
            };
            assert_eq!(rd(&pb, 0x4000 + slot * 8), first);
            assert_eq!(rd(&pb, 0x4000 + slot * 8 + 4), 0);
            for p in 0..16usize {
                let want = if slot < n { first + p as u32 } else { 0 };
                assert_eq!(rd(&pb, layout.pages_off + (slot * 16 + p) * 4), want);
            }
        }
        /* The bytes past the capacity, to the graph's end, are zero too. */
        assert!(pb[layout.pages_off + 2475 * 16 * 4..]
            .iter()
            .all(|&b| b == 0));
        assert!(pb[0x4000 + 2475 * 8..layout.pages_off]
            .iter()
            .all(|&b| b == 0));
    }

    #[test]
    fn test_m5_idle_growth() {
        const BASE: usize = cmd::M5_TVB_BLOCKS;
        const N: u32 = BASE as u32;
        const LAYOUT: cmd::PbLayout = cmd::PbLayout::new(true, 24 << 30);
        const SLOTS: u32 = LAYOUT.slots as u32;
        assert_eq!(LAYOUT.m5_idle_target(384, BASE), None);
        assert_eq!(LAYOUT.m5_idle_target(385, BASE), Some(73));
        assert_eq!(LAYOUT.m5_idle_target(512, BASE), Some(96));
        assert_eq!(LAYOUT.m5_idle_target(768, 96), None);
        assert_eq!(LAYOUT.m5_idle_target(769, 96), Some(145));
        assert_eq!(LAYOUT.m5_idle_target(u32::MAX, 145), Some(825));
        assert_eq!(LAYOUT.m5_idle_target(u32::MAX, 825), None);
        assert!(LAYOUT.m5_idle_inventory([N, N, 0, 0], BASE));
        assert!(LAYOUT.m5_idle_inventory([N, N, 1, 0], BASE));
        assert!(LAYOUT.m5_idle_inventory([1, 1, SLOTS + 1 - 96, 0], 96));
        assert!(LAYOUT.m5_idle_inventory([1, 1, SLOTS + 1 - N, 0], BASE));
        for invalid in [
            [N, N - 1, 0, 0],
            [N, N, 0, 1],
            [N, N, SLOTS - 1, 0],
            [N, N, SLOTS, 0],
            [SLOTS, SLOTS, SLOTS - N, 0],
        ] {
            assert!(!LAYOUT.m5_idle_inventory(invalid, BASE));
        }
        let mut pb: KVVec<u8> = ok!(KVVec::with_capacity(LAYOUT.bytes(), GFP_KERNEL));
        ok!(pb.resize(LAYOUT.bytes(), 0, GFP_KERNEL));
        let (h, list) = pb.split_at_mut(LAYOUT.pages_off);
        let rd = |b: &[u8], o: usize| u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]]);
        // Wrap, append two separately mapped extensions and return to the pool.
        for (blocks, gva, read, n, total) in [
            (0, 0x10_03c0_0000, 2452, BASE, 25),
            (BASE, 0x10_8200_0000, 2452, 96, 73),
            (96, 0x10_a000_0000, 2452, 825, 802),
            (0, 0x10_03c0_0000, 0, BASE, N),
        ] {
            let addresses = (0..n - blocks).map(|i| gva + i as u64 * 0x88000);
            let (cursor, pages) = LAYOUT.m5_idle_heap(h, blocks, addresses, read, |i, page| {
                abi::put_u32(list, i * 4, page)
            });
            abi::put_u32(h, 0x300, cursor);
            assert_eq!((cursor, pages), (total, n as u32 * 16));
            assert_eq!(
                [rd(h, 0x34), rd(h, 0x3c), rd(h, 0x40), rd(h, 0x54)],
                [pages, total, read as u32, pages - 1]
            );
            for i in 0..LAYOUT.slots {
                let first = if i < BASE {
                    0x780 + i * 17
                } else if i >= n {
                    0
                } else if i < 96 {
                    0x10400 + (i - BASE) * 17
                } else {
                    0x14000 + (i - 96) * 17
                };
                assert_eq!(rd(h, 0x4000 + (read + i) % LAYOUT.slots * 8), first as u32);
                if i < LAYOUT.slots / 3 {
                    for p in 0..16 {
                        let expected = if i < n { (first + p) as u32 } else { 0 };
                        assert_eq!(rd(list, (i * 16 + p) * 4), expected);
                    }
                }
            }
        }
        // The first primary block has been consumed. The page count still
        // describes all backing, but the list starts at the second block.
        let (total, pages) =
            LAYOUT.m5_idle_heap(h, BASE, [0x10_8200_0000].into_iter(), 1, |i, p| {
                abi::put_u32(list, i * 4, p)
            });
        assert_eq!((total, pages), (N + 1, (N + 1) * 16));
        assert_eq!(rd(list, 0), 0x780 + 17);
        assert_eq!(rd(list, (BASE - 1) * 16 * 4), 0x10400);
    }

    #[test]
    fn test_pb_page_list_reseed() {
        for is_m5 in [false, true] {
            let total = cmd::PbLayout::new(is_m5, 24 << 30).bytes();
            let nblocks = if is_m5 { cmd::M5_TVB_BLOCKS } else { 48 };
            let stride: u64 = if is_m5 { 0x88000 } else { 0x28000 };
            let mut blocks = [0u64; 48];
            for (i, b) in blocks.iter_mut().take(nblocks).enumerate() {
                *b = 0x10_02e0_0000 + (i as u64) * stride;
            }
            let mut fresh: KVVec<u8> = ok!(KVVec::with_capacity(total, GFP_KERNEL));
            ok!(fresh.resize(total, 0, GFP_KERNEL));
            cmd::encode_sksm_pb_graph(
                &mut fresh,
                cmd::PbLayout::new(is_m5, 24 << 30),
                0xffff_fe00_0010_0000,
                0x10_0200_0000,
                0x10_0202_0000,
                0xffff_fe00_0020_0000,
                &*ok!(blocks.get(..nblocks)),
                0x10_0204_0000,
                0x10_0206_0000,
                3,
            );
            let mut graph: KVVec<u8> = ok!(KVVec::with_capacity(total, GFP_KERNEL));
            ok!(graph.extend_from_slice(&fresh, GFP_KERNEL));
            /* The page list alone (the part the client can write) re-encodes exactly. */
            let layout = cmd::PbLayout::new(is_m5, 24 << 30);
            let (off, len) = (layout.pages_off, layout.page_bytes);
            (*ok!(graph.get_mut(off..off + len))).fill(0xee);
            cmd::encode_sksm_pb_page_list(&mut graph, layout, &*ok!(blocks.get(..nblocks)));
            assert!(graph[..] == fresh[..]);
            /* An owner change re-encodes the whole graph: whatever firmware or the previous
             * owner left anywhere in it, the result is the fresh graph. */
            graph.fill(0xee);
            cmd::encode_sksm_pb_graph(
                &mut graph,
                cmd::PbLayout::new(is_m5, 24 << 30),
                0xffff_fe00_0010_0000,
                0x10_0200_0000,
                0x10_0202_0000,
                0xffff_fe00_0020_0000,
                &*ok!(blocks.get(..nblocks)),
                0x10_0204_0000,
                0x10_0206_0000,
                3,
            );
            assert!(graph[..] == fresh[..]);
        }
    }

    #[test]
    fn test_freelist_reencode_matches_fresh() {
        /* The freelist control and state an owner change re-encodes are the fresh ones,
         * whatever was in them before. */
        for is_render in [false, true] {
            let mut fresh = ([0u8; 0x80], [0u8; 0x40]);
            let mut used = ([0xeeu8; 0x80], [0xeeu8; 0x40]);
            for (c, st) in [(&mut fresh.0, &mut fresh.1), (&mut used.0, &mut used.1)] {
                cmd::encode_sksm_freelist_g17p(
                    c,
                    st,
                    130,
                    0x70_6010_0000,
                    0x70_6030_0000,
                    0xffff_fe00_0030_0000,
                    48,
                    is_render,
                );
            }
            assert!(fresh.0 == used.0 && fresh.1 == used.1);
            assert_eq!(rd32(&fresh.0, 0x60), if is_render { 3 } else { 2 });
            assert_eq!(fresh.1, [0u8; 0x40]);
            let mut fresh_m5 = [0u8; 0x100];
            let mut used_m5 = [0xeeu8; 0x100];
            for c in [&mut fresh_m5, &mut used_m5] {
                cmd::encode_sksm_freelist_m5(
                    c,
                    130,
                    0x12_0010_0000,
                    0x12_0011_0000,
                    0xffff_fe00_0030_0000,
                    16,
                    2048,
                    0x80_0000,
                    0x4000,
                    is_render,
                );
            }
            assert!(fresh_m5 == used_m5);
        }
    }

    #[test]
    fn test_m5_pool_owner_change_matches_create() {
        /* An M5 owner change leaves a pool's tables, free-list control and page-pool row as
         * `create` leaves them, on the M5 Pro's and the M5 Max's geometry, render pair and
         * compute QID alike, whatever firmware and the previous owner left in them. Only the
         * control's firmware-completed counter differs: it carries the host submitted count. */
        let state_va = 0xffff_fe00_0030_0000u64;
        for board in [&chip::M5_J714, &chip::M5_J716C] {
            let dir_entries = board.dir_entries() as usize;
            for is_render in [true, false] {
                /* A render pool built to an empty render's plan (18 blocks, 72 MiB on the M5
                 * Pro and 144 MiB on the M5 Max; `test_m5_render_plan`) at the start of the
                 * render-pool arena, or compute QID 32's. */
                let (gva, slot) = if is_render {
                    (queue::M5_RENDER_POOL_ARENA.start, 131)
                } else {
                    (0x84_0000_0000, 32)
                };
                let blocks = if is_render {
                    18
                } else {
                    resources::DEFAULT_POOL_BLOCKS
                };
                let lay = queue::SksmPoolLayout::m5_with_blocks(board, is_render, gva, blocks);
                assert_eq!(lay.blk_bytes, board.block_bytes());
                /* The block list starts on a page of its own, as stock's directory rounds. */
                assert_eq!((dir_entries * 8) % chip::PAGE_SIZE, 0);
                assert_eq!(lay.table_bytes, dir_entries * 8 + chip::PAGE_SIZE);
                let freelist = gva + (dir_entries * 8) as u64;
                let first_block = gva + lay.table_bytes as u64;
                let pages = lay.blocks * (lay.blk_bytes >> 12);

                let mut created: KVVec<u8> = ok!(KVVec::with_capacity(lay.table_bytes, GFP_KERNEL));
                ok!(created.resize(lay.table_bytes, 0, GFP_KERNEL));
                lay.encode_tables(&mut created);
                let (mut c_ctrl, mut c_row) = ([0u8; 0x100], [0u8; 0x40]);
                lay.encode_m5_freelist(slot, state_va, [0; 8], &mut c_ctrl, &mut c_row);

                /* Every page of every block in the directory, nothing past them; every block in
                 * the block list, nothing past it. */
                for p in [0, 1, pages - 1] {
                    assert_eq!(rd64(&created, p * 8), first_block + (p as u64) * 0x1000);
                }
                assert_eq!(rd64(&created, pages * 8), 0);
                for b in 0..lay.blocks {
                    assert_eq!(
                        rd64(&created, dir_entries * 8 + b * 8),
                        first_block + (b * lay.blk_bytes) as u64
                    );
                }
                assert_eq!(rd64(&created, dir_entries * 8 + lay.blocks * 8), 0);
                /* The control and the row name the same directory, block list and counts. */
                assert_eq!(rd64(&c_ctrl, 0x14), gva);
                assert_eq!(rd32(&c_ctrl, 0x1c) as usize, dir_entries);
                assert_eq!(rd32(&c_ctrl, 0x24) as usize, pages);
                assert_eq!(rd64(&c_ctrl, 0x30), freelist);
                assert_eq!(rd32(&c_ctrl, 0x38) as usize, lay.blocks);
                assert_eq!(rd32(&c_ctrl, 0x40) as usize, lay.blk_bytes >> 12);
                assert_eq!(rd64(&c_ctrl, 0x6c), state_va);
                assert_eq!(rd32(&c_ctrl, 0x80), if is_render { 4 } else { 1 });
                assert_eq!(rd64(&c_row, 0x00), gva >> 7);
                assert_eq!(rd64(&c_row, 0x08), (pages as u64) << 32);
                assert_eq!(
                    rd64(&c_row, 0x10),
                    pages as u64 | ((dir_entries as u64) << 32)
                );
                assert_eq!(
                    rd64(&c_row, 0x20),
                    (freelist >> 6) | (((lay.blk_bytes as u64) >> 12) << 44)
                );
                assert_eq!(rd64(&c_row, 0x28) as usize, lay.blocks);
                assert_eq!(rd64(&c_row, 0x38) as usize, lay.blocks);

                /* What a previous owner and firmware leave: written-over tables, a cleared
                 * directory entry, and moved cursors and counts in the control and the row. */
                let mut used: KVVec<u8> = ok!(KVVec::with_capacity(lay.table_bytes, GFP_KERNEL));
                ok!(used.resize(lay.table_bytes, 0xa5, GFP_KERNEL));
                (*ok!(used.get_mut(..8))).fill(0);
                let (mut u_ctrl, mut u_row) = ([0xeeu8; 0x100], [0xeeu8; 0x40]);
                let submitted = 0x1234_5678u64;
                lay.encode_tables(&mut used);
                lay.encode_m5_freelist(
                    slot,
                    state_va,
                    submitted.to_le_bytes(),
                    &mut u_ctrl,
                    &mut u_row,
                );
                assert!(used[..] == created[..]);
                assert!(u_row == c_row);
                assert!(u_ctrl[..0x74] == c_ctrl[..0x74]);
                assert_eq!(rd64(&u_ctrl, 0x74), submitted);
                assert!(u_ctrl[0x7c..] == c_ctrl[0x7c..]);
            }
        }
        /* An M5 render graph has no pool of its own: its owners' renders get theirs. */
        let lay = queue::SksmRenderLayout::new(cmd::PbLayout::new(true, 24 << 30), 2);
        assert_eq!(lay.range(queue::RendObj::Pool), (0, 0));
        assert_ne!(
            queue::SksmRenderLayout::new(cmd::PbLayout::new(false, 24 << 30), 2)
                .range(queue::RendObj::Pool)
                .1,
            0
        );
    }

    #[test]
    fn test_classic_allocators_reencode_matches_fresh() {
        /* An owner change writes the Classic UMA manager and PB block list exactly as a new pool
         * has them, whatever firmware or the previous owner left there: no freelist cursor
         * survives, and all of the freelist's seeds are available again. */
        let mut fresh: KVVec<u8> = ok!(KVVec::with_capacity(chip::PAGE_SIZE, GFP_KERNEL));
        ok!(fresh.resize(chip::PAGE_SIZE, 0, GFP_KERNEL));
        let mut used: KVVec<u8> = ok!(KVVec::with_capacity(chip::PAGE_SIZE, GFP_KERNEL));
        ok!(used.resize(chip::PAGE_SIZE, 0xee, GFP_KERNEL));
        for d in [&mut fresh, &mut used] {
            vm::Vm::encode_classic_uma_manager(d, 0xffff_fe00_0040_0000, 35, 0xffff_fe00_0041_0000);
        }
        assert!(fresh[..] == used[..]);
        let word = |o: usize| {
            u32::from_le_bytes([
                *ok!(fresh.get(o)),
                *ok!(fresh.get(o + 1)),
                *ok!(fresh.get(o + 2)),
                *ok!(fresh.get(o + 3)),
            ])
        };
        assert_eq!(
            (word(0x08), word(0x1c), word(0x24), word(0x2c)),
            (35, 16384, 8192, 8192)
        );
        assert!((*ok!(fresh.get(0x98..))).iter().all(|&b| b == 0));

        ok!(fresh.resize(0x8000, 0, GFP_KERNEL));
        ok!(used.resize(0x8000, 0xee, GFP_KERNEL));
        vm::Vm::encode_classic_pb_block_list(&mut fresh);
        vm::Vm::encode_classic_pb_block_list(&mut used);
        assert!(fresh[..] == used[..]);
    }

    #[test]
    fn test_classic_reinit_idle_wait() {
        /* An owner change rewrites a pair's allocators only after `CLASSIC_REINIT_IDLE` of idle:
         * a pair never given back waits nothing, one just given back waits the whole interval,
         * and one idle for longer waits nothing (never `fsleep` of a negative remainder). */
        use kernel::time::{Instant, Monotonic};
        let start = Instant::<Monotonic>::now();
        vm::Vm::wait_classic_reinit_idle(None);
        assert!(start.elapsed() < vm::CLASSIC_REINIT_IDLE);
        let idle = Instant::<Monotonic>::now();
        vm::Vm::wait_classic_reinit_idle(Some(idle));
        assert!(idle.elapsed() >= vm::CLASSIC_REINIT_IDLE);
        let again = Instant::<Monotonic>::now();
        vm::Vm::wait_classic_reinit_idle(Some(idle));
        assert!(again.elapsed() < vm::CLASSIC_REINIT_IDLE);
    }

    #[test]
    fn test_classic_quarantine_reclaim() {
        /* The last job was submitted at reset generation 4, and the recovery to 5 that killed it
         * ended before the release quarantined the pipe. Its stamp never lands, yet the pipe is
         * reclaimable as soon as its rings are idle, without waiting for another recovery. */
        assert!(fw::classic_pipe_reclaimable(true, false, 4, 5));
        assert!(!fw::classic_pipe_reclaimable(false, false, 4, 5));
        /* A job submitted after that recovery (at 5) keeps the pipe until its stamp lands or a
         * later recovery ends, and busy rings keep it whatever the stamp or generation say. */
        assert!(!fw::classic_pipe_reclaimable(true, false, 5, 5));
        assert!(fw::classic_pipe_reclaimable(true, true, 5, 5));
        assert!(fw::classic_pipe_reclaimable(true, false, 5, 6));
        assert!(!fw::classic_pipe_reclaimable(false, true, 5, 6));
    }

    /// A closed context's ContextKill is published only while no other context's work runs, as
    /// stock publishes a compute exit's kill (`publish_compute_exit`, `kill_unsafe`,
    /// `foreign_compute_running`, `kill_beside`, g17/runtime/compute_exit.rs). J700 boot
    /// 970922e7, conc-fault-c arm 2's injector round: the injector's compute hang ran from +2 s,
    /// beside set X's clients, which kept closing their queues; the firmware crash at +56.5 s
    /// came in `agx_scheduler`, where stock saw kills published beside other work crash it.
    #[test]
    fn test_sksm_kill_hold() {
        use fw::{sksm_kill_now, KillNow};
        const MS: u64 = 1_000_000;
        let kill = |m5, failed, compute, render, stalled, held, token, pressed| {
            sksm_kill_now(m5, failed, compute, render, stalled, held, token, pressed)
        };
        /* A set X client closes a queue whose graph has not drained while the hang runs: its
         * kill waits, however long, for the hang to end or the GPU to stall, pressed or not. */
        assert_eq!(
            kill(false, false, true, false, false, 0, true, false),
            KillNow::Hold
        );
        assert_eq!(
            kill(false, false, true, false, false, 30_000 * MS, true, true),
            KillNow::Hold
        );
        /* Another context's render in flight holds it too; with neither it goes. */
        assert_eq!(
            kill(false, false, false, true, false, 0, true, false),
            KillNow::Hold
        );
        assert_eq!(
            kill(false, false, false, false, false, 0, true, false),
            KillNow::Now
        );
        /* A GPU that retired nothing for five seconds has stopped: the kill goes. */
        assert_eq!(
            kill(false, false, true, true, true, 0, false, false),
            KillNow::Now
        );
        /* A context whose compute failed: its kill waits only for other contexts' compute, ... */
        assert_eq!(
            kill(false, true, false, true, false, 0, false, false),
            KillNow::Now
        );
        assert_eq!(
            kill(false, true, true, false, false, 4_999 * MS, true, false),
            KillNow::Hold
        );
        /* ... and goes beside it after five seconds, or at once while memory is pressed, one
         * per 250 ms. */
        assert_eq!(
            kill(false, true, true, false, false, 5_000 * MS, true, false),
            KillNow::Beside
        );
        assert_eq!(
            kill(false, true, true, false, false, 0, true, true),
            KillNow::Beside
        );
        assert_eq!(
            kill(false, true, true, false, false, 5_000 * MS, false, true),
            KillNow::Hold
        );
        /* M5: a failed context's kill goes at once; another waits at most 26 s. */
        assert_eq!(
            kill(true, true, true, true, false, 0, false, false),
            KillNow::Now
        );
        assert_eq!(
            kill(true, false, true, true, false, 25_999 * MS, true, true),
            KillNow::Hold
        );
        assert_eq!(
            kill(true, false, true, true, false, 26_000 * MS, false, false),
            KillNow::Now
        );
        /* The ledger is pressed past seven eighths of its limit (stock `memory_pressed`). */
        let ledger = ok!(kernel::sync::Arc::new(gem::Ledger::new(800, 400), GFP_KERNEL));
        let first = gem::MemReservation::kernel(&ledger, 700);
        assert!(!ledger.pressed());
        let second = gem::MemReservation::kernel(&ledger, 1);
        assert!(ledger.pressed());
        drop(second);
        assert!(!ledger.pressed());
        drop(first);
        assert!(!gem::Ledger::new(0, 0).pressed());
    }

    /// A command a restart publishes again keeps the watchdog's account of it, and its first
    /// expiry after the restart is free, as stock keeps a job's timeout data across its replay
    /// (`take_replay_timeout`, g17/job.rs:618-621). J700 boot 970922e7, conc-fault-c arm 2's
    /// injector round 1 (round time): the injector's `g16pair hang-compute` reached the head of
    /// QID 45 at +2.0 s and was renewed for sharing every 2 s, 13 times by +28 s. At +29.6 s
    /// firmware restarted the GPU for another VM's page fault (`fw event tag=4
    /// w=[0x0,0x0,0x29,0x0] fault_info=0x84e9260211`, `blamed_qid=41 asid=19`), and published
    /// again the hang with 3 commands behind it. Its account started over: no `watchdog gave up`
    /// came before firmware crashed at +56.5 s. Kept, it gives up at +35.6 s.
    #[test]
    fn test_sksm_watchdog_replay_keeps_account() {
        use fence::FwTimes;
        use fw::{sksm_head_watch, sksm_renewal, HeadWatch, Renewal};
        use kernel::dma_fence::RawDmaFence;
        const MS: u64 = 1_000_000;
        const POLL: u64 = 2000 * MS;
        /* The restart record's stamp word names the blamed queue: QID 41, the faulting VM's. */
        assert_eq!(fw::restart_blamed_qid(0x29), 41);
        let base = 1_000 * MS;
        let at = |ms: u64| base + ms * MS;
        /* Expiries from `since` on, the GPU shared throughout, as the 4 set X clients kept it:
         * the round time of each renewal until the watchdog gives up. */
        let run = |head: &mut HeadWatch, until: u64| -> Option<u64> {
            loop {
                let now = head.next_expiry;
                if now > at(until) {
                    return None;
                }
                let at_head = (now - head.origin) / MS;
                if sksm_renewal(head, at_head, 2000, false, true, None).is_none() {
                    return Some((now - base) / MS);
                }
                head.next_expiry = now + POLL;
            }
        };
        let mut head = sksm_head_watch(at(2000), None, POLL);
        assert_eq!(run(&mut head, 29_000), None);
        assert_eq!(head.shared, 13);
        let account = head.account();
        assert_eq!(account.origin, at(2000));

        /* The hang is the head of its slot when the restart comes; firmware had not written its
         * words, so the restart keeps it, and then retires it without running it. */
        /* Only a queue with a replay worker holds unexecuted entries
         * for take_set. Drive that decision synchronously below. */
        extern "C" fn noop(_: *mut core::ffi::c_void) {}
        let worker = ok!(shim::Backlog::new(noop, core::ptr::null_mut()));
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(45, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        slot.set_replay_worker(worker.as_raw());
        let unrun: [u64; 2] = [0, 0];
        let (hang, s1) = ok!(slot.push_full(
            &mut ok!(slot.prepare(true)),
            None,
            FwTimes::G17pCompute([0; 2]),
        ));
        slot.set_ticks(s1, unrun.as_ptr());
        slot.set_head_watch(account);
        assert_eq!(slot.mark_g17p_restart(false), (0, 1));
        assert_eq!(slot.retire_hardirq(s1, 1), 0);
        let mut parked: KVec<fence::Parked> = KVec::new();
        ok!(parked.reserve(fence::STAMP_RING_SIZE, GFP_KERNEL));
        slot.take_set(&mut parked);
        let p = ok!(parked.first());
        assert_eq!(p.fence.raw(), hang.raw());
        assert_eq!(p.watch, Some(account));
        /* Published again with it: the watchdog takes it up once. */
        let mut prep = slot.prepare_replay(&p.fence, true, p.replays + 1, p.watch);
        ok!(slot.push_full(&mut prep, None, FwTimes::G17pCompute([0; 2])));
        assert_eq!(slot.take_head_carry(), Some(account));
        assert_eq!(slot.take_head_carry(), None);

        /* Kept: a free expiry, its 14th sharing renewal, and then it fails at +35.6 s. */
        let mut kept = sksm_head_watch(at(29_611), Some(account), POLL);
        let mut first = kept;
        assert_eq!(
            sksm_renewal(&mut first, 31_611 - 2000, 2000, false, true, None),
            Some(Renewal::Replayed)
        );
        assert_eq!(run(&mut kept, 60_000), Some(35_611));
        assert_eq!(kept.shared, 14);
        /* Started over, it would have run to +59.6 s, past the firmware crash at +56.5 s. */
        let mut fresh = sksm_head_watch(at(29_611), None, POLL);
        assert_eq!(run(&mut fresh, 60_000), Some(59_611));
        /* A head reached without a restart starts its own account, as before. */
        let new = sksm_head_watch(at(40_000), None, POLL);
        assert!(new.origin == at(40_000) && !new.replayed && new.shared == 0);
        slot.set_replay_worker(core::ptr::null_mut());
        slot.abort_all(ENODATA);
    }

    #[test]
    fn test_sksm_watchdog_rules() {
        use fw::{sksm_allowance_ms, sksm_renewal, HeadWatch};
        let sksm_renew =
            |h: &mut HeadWatch, at: u64, a: u32, long: bool, shared: bool, b: Option<bool>| {
                sksm_renewal(h, at, a, long, shared, b).is_some()
            };
        /* Stock `allowance_ms`: never below the 2 s default, never above 30 s. */
        assert_eq!(sksm_allowance_ms(0), 2000);
        assert_eq!(sksm_allowance_ms(500), 2000);
        assert_eq!(sksm_allowance_ms(20_000), 20_000);
        assert_eq!(sksm_allowance_ms(u32::MAX), 30_000);
        /* Under the default allowance a job alone on an idle GPU fails at its first expiry. */
        let mut h = HeadWatch::default();
        assert!(!sksm_renew(&mut h, 2000, 2000, false, false, None));
        /* A longer allowance renews it, each poll beyond the default counted as shared. */
        let mut h = HeadWatch::default();
        assert!(sksm_renew(&mut h, 2000, 10_000, false, false, None));
        assert!(sksm_renew(&mut h, 8000, 10_000, false, false, None));
        assert_eq!(h.shared, 2);
        assert!(!sksm_renew(&mut h, 10_000, 10_000, false, false, None));
        /* A shared GPU renews it 14 times, the allowance's polls included. */
        let mut h = HeadWatch::default();
        for _ in 0..14 {
            assert!(sksm_renew(&mut h, 4000, 2000, false, true, None));
        }
        assert!(!sksm_renew(&mut h, 30_000, 2000, false, true, None));
        /* Behind another VM's older command: excused 15 polls while that one is inside its
         * allowance, else deferred 8; then left waiting for that one's own watchdog. */
        let mut h = HeadWatch::default();
        for _ in 0..15 {
            assert!(sksm_renew(&mut h, 4000, 2000, false, false, Some(true)));
        }
        for _ in 0..8 {
            assert!(sksm_renew(&mut h, 4000, 2000, false, false, Some(true)));
        }
        assert_eq!((h.excused, h.deferrals), (15, 8));
        assert!(sksm_renew(&mut h, 60_000, 2000, false, false, Some(false)));
    }

    /// The J700 integ-4p8 render-shared row (2026-12-10): the innocent client, asid 5, renders
    /// on pair queues 0/1, and the hang client, asid 6, on 2/3. Gen 3, firmware blamed queue 3:
    /// both running, asid 5's tiler started at 7093672330 (128085 us before the halt), asid
    /// 6's at 7093793734 (123027 us). The restart interrupts both; the innocent's next frames
    /// run and retire, the hang client submits its hang again. Gen 4, firmware blamed queue 44
    /// (a compute queue): both running, asid 5 at 7096786816 (171969 us), asid 6 at 7096782320
    /// (172157 us). Stock's earliest tiler start named the innocent at gen 3 and the hang only at
    /// gen 4, collateral once; the progress rule makes both collateral at gen 3 and convicts
    /// the hang at gen 4. The innocent frame that ran in between has no pass in the log: its
    /// words are `test_g17p_restart_marks`'s finished ones.
    #[test]
    fn test_g17p_progress_rule_j700_row() {
        use fence::FwTimes;
        use fw::{g17p_progress_verdict, Progress};
        let new_slot = |qid| {
            kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(qid, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            )
        };
        let (inn, hang) = (ok!(new_slot(1)), ok!(new_slot(3)));
        let push = |slot: &fence::StampSlot, p: *const u64| {
            Value::value(slot.push_full(
                &mut Value::value(slot.prepare(false))?,
                None,
                FwTimes::G17pRender(p),
            ))
        };
        let both = (1u64 << 5) | (1u64 << 6);
        /* Gen 3: the restart's number is the recoveries before it (the render-alone step's two). */
        let inn3: [u64; 2] = [7_093_672_330, 0];
        let hang3: [u64; 2] = [7_093_793_734, 0];
        let (_i1, si1) = ok!(push(&inn, inn3.as_ptr()));
        let (_h1, sh1) = ok!(push(&hang, hang3.as_ptr()));
        assert_eq!(inn.running_start(), Some(7_093_672_330));
        assert_eq!(hang.running_start(), Some(7_093_793_734));
        let v3 = g17p_progress_verdict([
            (5, 7_093_672_330, inn.running_before(2), inn.vm_failed()),
            (6, 7_093_793_734, hang.running_before(2), hang.vm_failed()),
        ]);
        assert_eq!(
            v3,
            Some(Progress {
                suspects: both,
                guilty: 0,
                failed: 0,
            })
        );
        inn.note_running(2);
        hang.note_running(2);
        assert_eq!(inn.mark_g17p_restart(false), (1, 0));
        assert_eq!(hang.mark_g17p_restart(false), (1, 0));
        assert_eq!(inn.retire_hardirq(si1, 1), 1);
        assert_eq!(hang.retire_hardirq(sh1, 1), 1);
        /* The interrupted renders do not count as progress; the innocent's next frame does. */
        assert!(inn.running_before(3) && hang.running_before(3));
        let frame: [u64; 2] = [100, 200];
        let (_i2, si2) = ok!(push(&inn, frame.as_ptr()));
        assert_eq!(inn.retire_hardirq(si2, 1), 1);
        assert!(!inn.running_before(3));
        /* Gen 4. */
        let inn4: [u64; 2] = [7_096_786_816, 0];
        let hang4: [u64; 2] = [7_096_782_320, 0];
        let (_i3, _) = ok!(push(&inn, inn4.as_ptr()));
        let (_h2, _) = ok!(push(&hang, hang4.as_ptr()));
        let v4 = g17p_progress_verdict([
            (5, 7_096_786_816, inn.running_before(3), inn.vm_failed()),
            (6, 7_096_782_320, hang.running_before(3), hang.vm_failed()),
        ]);
        assert_eq!(
            v4,
            Some(Progress {
                suspects: both,
                guilty: 1u64 << 6,
                failed: 0,
            })
        );
        /* No running render: the blamed pair's front decides instead. */
        assert_eq!(g17p_progress_verdict([]), None);
    }

    /// The progress rule's cost, accepted: a slow innocent whose render is running at a restart,
    /// and whose next render is running at the next one with nothing of its pair retired in
    /// between, is convicted. A restart in between at which it runs nothing breaks the run, and
    /// a VM that had failed before comes first. The tiler starts are the J700 row's innocent
    /// renders (`test_g17p_progress_rule_j700_row`).
    #[test]
    fn test_g17p_progress_rule_slow_innocent() {
        use fence::FwTimes;
        use fw::{g17p_progress_verdict, Progress};
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(1, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let push = |p: *const u64| {
            Value::value(slot.push_full(
                &mut Value::value(slot.prepare(false))?,
                None,
                FwTimes::G17pRender(p),
            ))
        };
        let first: [u64; 2] = [7_093_672_330, 0];
        let second: [u64; 2] = [7_096_786_816, 0];
        let (_f1, s1) = ok!(push(first.as_ptr()));
        assert!(!slot.running_before(7));
        slot.note_running(7);
        assert_eq!(slot.mark_g17p_restart(false), (1, 0));
        assert_eq!(slot.retire_hardirq(s1, 1), 1);
        let (_f2, s2) = ok!(push(second.as_ptr()));
        assert!(slot.running_before(8));
        assert_eq!(
            g17p_progress_verdict([(5, 7_096_786_816, slot.running_before(8), false)]),
            Some(Progress {
                suspects: 1u64 << 5,
                guilty: 1u64 << 5,
                failed: 0,
            })
        );
        /* Running at restarts 7 and 9 only: not two in a row. */
        assert!(!slot.running_before(9));
        slot.note_running(8);
        assert_eq!(slot.mark_g17p_restart(false), (1, 0));
        assert_eq!(slot.retire_hardirq(s2, 1), 1);
        assert!(!slot.running_before(10));
        /* A VM that had failed before is guilty first, alone, even behind another's render. */
        assert_eq!(
            g17p_progress_verdict([
                (5, 7_093_672_330, true, false),
                (6, 7_096_786_816, false, true)
            ]),
            Some(Progress {
                suspects: (1u64 << 5) | (1u64 << 6),
                guilty: 1u64 << 6,
                failed: 1u64 << 6,
            })
        );
        assert!(!slot.vm_failed());
    }

    /// The J700 integ-11 core's render-shared row (boot 711e0fcd, 2026-12-10): the innocent,
    /// asid 5, renders on pair queues 0/1, the hang client, asid 6, on 2/3. Gen 3, firmware
    /// blamed queue 1: both running, asid 5's tiler started at 7954544260 (124681 us before the
    /// halt), asid 6's at 7954616411 (121675 us). The restart interrupts both. Both clients'
    /// next renders start as the GPU resumes, the innocent's starved behind the hang's, and
    /// nothing of either pair runs to its end. Gen 4, firmware blamed queue 3: asid 5 at
    /// 7957654729 (122091 us), asid 6 at 7957653557 (122140 us). Both pairs were running at
    /// both restarts with no progress between, so marking every running VM convicted both.
    /// Stock's suspect is the VM whose render started first, which the others wait behind
    /// (`culprit`): asid 6 at gen 4, and it alone is guilty.
    #[test]
    fn test_g17p_progress_rule_shared_starved() {
        use fence::FwTimes;
        use fw::{g17p_progress_verdict, progress_verdict, Progress};
        let new_slot = |qid| {
            kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(qid, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            )
        };
        let (inn, hang) = (ok!(new_slot(1)), ok!(new_slot(3)));
        let push = |slot: &fence::StampSlot, p: *const u64| {
            Value::value(slot.push_full(
                &mut Value::value(slot.prepare(false))?,
                None,
                FwTimes::G17pRender(p),
            ))
        };
        let both = (1u64 << 5) | (1u64 << 6);
        /* Gen 3, after the render-alone step's two recoveries. */
        let inn3: [u64; 2] = [7_954_544_260, 0];
        let hang3: [u64; 2] = [7_954_616_411, 0];
        let (_i1, si1) = ok!(push(&inn, inn3.as_ptr()));
        let (_h1, sh1) = ok!(push(&hang, hang3.as_ptr()));
        let v3 = g17p_progress_verdict([
            (5, 7_954_544_260, inn.running_before(2), inn.vm_failed()),
            (6, 7_954_616_411, hang.running_before(2), hang.vm_failed()),
        ]);
        assert_eq!(
            v3,
            Some(Progress {
                suspects: both,
                guilty: 0,
                failed: 0,
            })
        );
        inn.note_running(2);
        hang.note_running(2);
        assert_eq!(inn.mark_g17p_restart(false), (1, 0));
        assert_eq!(hang.mark_g17p_restart(false), (1, 0));
        assert_eq!(inn.retire_hardirq(si1, 1), 1);
        assert_eq!(hang.retire_hardirq(sh1, 1), 1);
        /* Gen 4: the next renders of both, neither finished. */
        let inn4: [u64; 2] = [7_957_654_729, 0];
        let hang4: [u64; 2] = [7_957_653_557, 0];
        let (_i2, _) = ok!(push(&inn, inn4.as_ptr()));
        let (_h2, _) = ok!(push(&hang, hang4.as_ptr()));
        assert!(inn.running_before(3) && hang.running_before(3));
        /* Every running VM a suspect alike: both convicted, as on the row. */
        assert_eq!(
            progress_verdict([(5, true, false), (6, true, false)]).map(|p| p.guilty),
            Some(both)
        );
        assert_eq!(
            g17p_progress_verdict([
                (5, 7_957_654_729, inn.running_before(3), inn.vm_failed()),
                (6, 7_957_653_557, hang.running_before(3), hang.vm_failed()),
            ]),
            Some(Progress {
                suspects: both,
                guilty: 1u64 << 6,
                failed: 0,
            })
        );
        /* integ-10b's row (boot 711e0fcd's arm 1): at gen 4 only the hang's render ran. */
        assert_eq!(
            g17p_progress_verdict([(6, 7_911_553_213, true, false)]).map(|p| p.guilty),
            Some(1u64 << 6)
        );
        /* The cost: had the starved innocent's render started first at gen 4, it would be the
         * one convicted, as stock's suspect would be. */
        assert_eq!(
            g17p_progress_verdict([
                (5, 7_957_653_557, true, false),
                (6, 7_957_654_729, true, false)
            ])
            .map(|p| p.guilty),
            Some(1u64 << 5)
        );
    }

    #[test]
    fn test_g17p_collateral_mark() {
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(10, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        assert!(!slot.collateral_before());
        let (_first, _) = ok!(slot.push(false));
        /* A restart blames the pair as collateral and drops its work: no retirement. */
        slot.note_collateral();
        assert!(slot.collateral_before());
        slot.abort_all(ECANCELED);
        assert!(slot.collateral_before());
        /* Its next work runs and retires: a later blame is a first one again. */
        let (_next, stamp) = ok!(slot.push(false));
        assert_eq!(slot.retire_hardirq(stamp, 1), 1);
        assert!(!slot.collateral_before());
        /* No G17P render record: no pass to read. */
        assert!(slot.running_start().is_none());
        assert!(slot.g17p_front().is_none());
    }

    /// The QoS table follows the commands in flight, as stock's accounting does: a data master
    /// with nothing in flight starts a busy interval (busy start and interval count), a busy one
    /// only counts the submission, a queue's last command to leave its slot (retired or rolled
    /// back) clears the queue's row, and a released QoS ID loses its scheduler page once no
    /// command in flight names it.
    #[test]
    fn test_sksm_qos_busy_intervals() {
        use qos::{QosOwner, SksmQos};
        let qos = ok!(kernel::sync::Arc::pin_init(SksmQos::new(), GFP_KERNEL));
        let mut table = ok!(KVec::from_elem(0u8, 0x1000, GFP_KERNEL));
        qos.set_table(table.as_mut_ptr());
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(40, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let compute = [QosOwner {
            qid: 40,
            qos: 40,
            dm: 2,
        }];
        let u64_at = |t: &KVec<u8>, o: usize| -> u64 {
            u64::from_le_bytes(ok!(ok!(t.get(o..o + 8)).try_into()))
        };
        let row =
            |t: &KVec<u8>, q: usize| -> [u8; 2] { ok!(ok!(t.get(q * 8..q * 8 + 2)).try_into()) };
        let publish = |owners: &[QosOwner]| -> u64 {
            let (_f, stamp) = ok!(slot.push(true));
            assert!(qos.publish(owners, 0x1234_0000, 3, 0x2000));
            assert!(slot.set_qos(stamp, &qos, owners));
            stamp
        };

        let s1 = publish(&compute);
        assert_eq!(row(&table, 40), [40, 3]);
        assert_eq!(u64_at(&table, 0x800 + 40 * 8), 0x1234_0000);
        assert_eq!(u64_at(&table, 0xe00), 1);
        assert_eq!(u64_at(&table, 0xe30), 1);
        ok!(table.get_mut(0xe18..0xe20)).fill(0);
        /* Busy: counted, no new interval. */
        let s2 = publish(&compute);
        assert_eq!(u64_at(&table, 0xe00), 1);
        assert_eq!(u64_at(&table, 0xe18), 0);
        assert_eq!(u64_at(&table, 0xe30), 2);
        assert_eq!(slot.retire_hardirq(s1, 1), 1);
        assert_eq!(row(&table, 40), [40, 3]);
        assert_eq!(slot.retire_hardirq(s2, 1), 1);
        assert_eq!(row(&table, 40), [0xff, 0]);
        /* Idle again: a new interval; a rollback ends the command and clears the row. */
        let s3 = publish(&compute);
        assert_eq!(u64_at(&table, 0xe00), 2);
        assert!(slot.rollback(s3, ECANCELED));
        assert_eq!(row(&table, 40), [0xff, 0]);
        /* A render's fragment and tiling queues start two intervals; owners may not repeat a
         * queue or a data master. */
        let render = [
            QosOwner {
                qid: 41,
                qos: 42,
                dm: 1,
            },
            QosOwner {
                qid: 42,
                qos: 42,
                dm: 0,
            },
        ];
        assert!(qos.publish(&render, 0x5678_0000, 3, 0x2000));
        assert_eq!(u64_at(&table, 0xe00), 4);
        assert_eq!(u64_at(&table, 0x600 + 42 * 4) & 0xffff_ffff, 2);
        assert!(!qos.publish(&[compute[0], compute[0]], 0x1234_0000, 3, 0x2000));
        /* A QoS ID released with its work in flight keeps its scheduler page until the work
         * ends; one with none loses it at once. */
        qos.forget(42);
        assert_eq!(u64_at(&table, 0x800 + 42 * 8), 0x5678_0000);
        qos.complete(&render);
        assert_eq!(row(&table, 41), [0xff, 0]);
        assert_eq!(row(&table, 42), [0xff, 0]);
        assert_eq!(u64_at(&table, 0x800 + 42 * 8), 0);
        qos.forget(40);
        assert_eq!(u64_at(&table, 0x800 + 40 * 8), 0);
    }

    /// The watchdog fails a hung command at once but leaves its QoS owner in the table until
    /// firmware retires it (`StampSlot::time_out_all`), as stock completes a timed-out command's
    /// QoS owner only once it is witnessed retired or its context's kill settled
    /// (`Queue::timeout`, g17/queue/compute.rs:2857-2884; `release_witnessed_inner`, 1756-1760).
    /// J700 fault-repro run1-i10b, round 1: `watchdog gave up on a compute command of asid 5
    /// (QID 32): at the head 30103 ms ... 1 commands in flight`. Firmware still held it, so
    /// its queue's row and its QoS ID's scheduler page must still name its owner. A restart's
    /// abort, which drops the work in firmware, completes them at once as before.
    #[test]
    fn test_watchdog_keeps_qos_until_retirement() {
        use kernel::dma_fence::RawDmaFence;
        use qos::{QosOwner, SksmQos};
        let qos = ok!(kernel::sync::Arc::pin_init(SksmQos::new(), GFP_KERNEL));
        let mut table = ok!(KVec::from_elem(0u8, 0x1000, GFP_KERNEL));
        qos.set_table(table.as_mut_ptr());
        let u64_at = |t: &KVec<u8>, o: usize| -> u64 {
            u64::from_le_bytes(ok!(ok!(t.get(o..o + 8)).try_into()))
        };
        let row =
            |t: &KVec<u8>, q: usize| -> [u8; 2] { ok!(ok!(t.get(q * 8..q * 8 + 2)).try_into()) };
        // SAFETY: the fence is live; `error` is read after it signalled.
        let error = |f: &kernel::dma_fence::Fence| unsafe { (*f.raw()).error };
        let compute = [QosOwner {
            qid: 32,
            qos: 33,
            dm: 2,
        }];
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(32, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let publish = || -> Option<(kernel::dma_fence::Fence, u64)> {
            let (f, stamp) = ok!(slot.push(true));
            assert!(qos.publish(&compute, 0x1234_0000, 3, 0x2000));
            assert!(slot.set_qos(stamp, &qos, &compute));
            Some((f, stamp))
        };
        let (f1, s1) = ok!(publish());
        let (f2, s2) = ok!(publish());
        /* The watchdog gives up: both fail now, the row keeps its owner. */
        slot.time_out_all(ETIMEDOUT);
        assert_eq!(slot.in_flight(), 0);
        assert_eq!(error(&f1), ETIMEDOUT.to_errno());
        assert_eq!(error(&f2), ETIMEDOUT.to_errno());
        assert_eq!(row(&table, 32), [33, 3]);
        /* The context goes: its QoS ID keeps its scheduler page while its work is held. */
        qos.forget(33);
        assert_eq!(u64_at(&table, 0x800 + 33 * 8), 0x1234_0000);
        /* Firmware retires the first: the second still holds the row. */
        assert_eq!(slot.retire_hardirq(s1, 1), 0);
        assert_eq!(row(&table, 32), [33, 3]);
        /* Then the second: the row and the released ID's scheduler page are cleared. */
        assert_eq!(slot.retire_hardirq(s2, 1), 0);
        assert_eq!(row(&table, 32), [0xff, 0]);
        assert_eq!(u64_at(&table, 0x800 + 33 * 8), 0);
        /* One that never retires completes when its slot goes (after its context's kill). */
        let (f3, _) = ok!(publish());
        slot.time_out_all(ETIMEDOUT);
        assert_eq!(row(&table, 32), [33, 3]);
        drop((f1, f2, f3));
        drop(slot);
        assert_eq!(row(&table, 32), [0xff, 0]);
        /* A restart's abort drops the work in firmware: its owners complete at once. */
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(32, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (f4, stamp) = ok!(slot.push(true));
        assert!(qos.publish(&compute, 0x1234_0000, 3, 0x2000));
        assert!(slot.set_qos(stamp, &qos, &compute));
        slot.abort_all(ECANCELED);
        assert_eq!(error(&f4), ECANCELED.to_errno());
        assert_eq!(row(&table, 32), [0xff, 0]);
    }

    /// A context's QoS ID comes from 2 up (0 and 1 are reserved); a given-back ID goes to the end
    /// of the line, and one whose fence firmware has not passed is reused only when no other is
    /// free, as stock's QoS IDs are (`QosIds::acquire`, `mmu::pick_returned`).
    #[test]
    fn test_sksm_qos_ids() {
        use qos::SksmQos;
        let qos = ok!(kernel::sync::Arc::pin_init(SksmQos::new(), GFP_KERNEL));
        assert_eq!(qos.acquire_id(0), Some(2));
        assert_eq!(qos.acquire_id(0), Some(3));
        qos.release_id(2, 0);
        /* An ID never given back goes first. */
        assert_eq!(qos.acquire_id(0), Some(4));
        /* 3 and 4 are held; every other ID of 2..128 can be taken. */
        let mut held = 2;
        while qos.acquire_id(0).is_some() {
            held += 1;
        }
        assert_eq!(held, 126);
        qos.release_id(10, 0);
        qos.release_id(11, 20);
        qos.release_id(12, 0);
        assert_eq!(qos.acquire_id(5), Some(10));
        assert_eq!(qos.acquire_id(5), Some(12));
        assert_eq!(qos.acquire_id(5), Some(11));
        assert_eq!(qos.acquire_id(5), None);
    }

    /// A reused graph keeps the context firmware still has its queue bound to until firmware
    /// consumed the new binding: the J700 crash was a pooled graph checked out by a new client
    /// freeing the context firmware's queue still named, whose page the first kick then read.
    #[test]
    fn test_context_binding_keeps_bound_context() {
        use queue::ContextBinding;
        /* The released client's context, which firmware has the queue bound to. */
        let mut b = ContextBinding::new(1u32);
        /* A new client checks the graph out: the bound context stays. */
        assert_eq!(b.rebind(2), None);
        assert_eq!(*b, 2);
        /* Another one before a kick: the second was never bound and goes. */
        assert_eq!(b.rebind(3), Some(2));
        /* Its first kick, or its install, was consumed: the first context can go. */
        assert_eq!(b.consumed(), Some(1));
        assert_eq!(b.consumed(), None);
        assert_eq!(b.rebind(4), None);
        assert_eq!(b.consumed(), Some(3));
    }

    #[test]
    fn test_g17p_restart_marks() {
        use fence::{FwTimes, G17pFront};
        use kernel::dma_fence::RawDmaFence;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(11, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let push = |p: *const u64| {
            Value::value(slot.push_full(
                &mut Value::value(slot.prepare(false))?,
                None,
                FwTimes::G17pRender(p),
            ))
        };
        // SAFETY: the fences are live; `error` is read after they signalled.
        let error = |f: &kernel::dma_fence::Fence| unsafe { (*f.raw()).error };
        /* Ran to its end, its stamp not stored yet; tiler started, fragment unwritten (the
         * hang); two not started. */
        let done: [u64; 2] = [100, 200];
        let hung: [u64; 2] = [300, 0];
        let mut later: [u64; 2] = [0, 0];
        let unrun: [u64; 2] = [0, 0];
        let (f1, s1) = ok!(push(done.as_ptr()));
        let (f2, _) = ok!(push(hung.as_ptr()));
        let (f3, _) = ok!(push(later.as_ptr()));
        let (f4, s4) = ok!(push(unrun.as_ptr()));
        /* Stock's `running` skips the finished one; `front` is the first unfinished one. */
        assert_eq!(slot.running_start(), Some(300));
        assert_eq!(slot.g17p_front(), Some(G17pFront::Started));
        /* A restart blames the pair as collateral; the hang is interrupted, the rest kept. */
        slot.note_collateral();
        assert_eq!(slot.mark_g17p_restart(false), (1, 2));
        /* The failed one is no longer running; the next fresh one has not started. */
        assert_eq!(slot.running_start(), None);
        assert_eq!(slot.g17p_front(), Some(G17pFront::Unstarted));
        /* After the restart: the first ran (its stamp), the second ends with ECANCELED behind
         * it, the third runs, and the last is retired without running. Only the executed ones
         * count as the pair's progress: the interrupted hang does not clear its mark. */
        assert_eq!(slot.retire_hardirq(s1, 1), 2);
        assert_eq!((error(&f1), error(&f2)), (0, ECANCELED.to_errno()));
        assert!(!slot.collateral_before());
        slot.note_collateral();
        later = [400, 500];
        core::hint::black_box(&later);
        assert_eq!(slot.retire_hardirq(s4, 1), 2);
        assert_eq!((error(&f3), error(&f4)), (0, ENODATA.to_errno()));
        assert!(!slot.collateral_before());
        /* A restart that drops all the pair's work leaves its mark: a repeat blame convicts. */
        let (f5, _) = ok!(push(hung.as_ptr()));
        slot.note_collateral();
        assert_eq!(slot.mark_g17p_restart(false), (1, 0));
        slot.retire_hardirq(s4, 1);
        assert_eq!(error(&f5), ECANCELED.to_errno());
        assert!(slot.collateral_before());
        /* A guilty VM's work all fails with EIO. */
        let (f6, _) = ok!(push(unrun.as_ptr()));
        assert_eq!(slot.mark_g17p_restart(true), (1, 0));
        slot.retire_hardirq(s4, 1);
        assert_eq!(error(&f6), EIO.to_errno());
        assert_eq!(slot.in_flight(), 0);
    }

    /// Stock's own `replay::decide` cases (g17/replay.rs:89-170), on `decide_replay`. Stock's
    /// `blamed` ones are left out: collateral blame does not refuse a replay here.
    #[test]
    fn test_g17p_replay_decide() {
        use fence::{decide_replay as decide, ReplayDecision as D, ReplayGroup as G};
        let group = |innocent, abandoned, exhausted| G {
            innocent,
            abandoned,
            exhausted,
            ran: false,
            lost: false,
        };
        const OK: G = G {
            innocent: true,
            abandoned: true,
            exhausted: false,
            ran: false,
            lost: false,
        };
        const RAN: G = G {
            abandoned: false,
            ran: true,
            ..OK
        };
        const LOST: G = G {
            abandoned: false,
            lost: true,
            ..OK
        };
        /* Every group abandoned and innocent is replayed; nothing retained never is. */
        assert_eq!(decide([OK].into_iter()), D::Replay);
        assert_eq!(decide([OK, OK, OK].into_iter()), D::Replay);
        assert_eq!(decide([].into_iter()), D::Refuse);
        /* Guilty work is never replayed. */
        assert_eq!(decide([group(false, true, false)].into_iter()), D::Refuse);
        assert_eq!(
            decide([OK, group(false, true, false)].into_iter()),
            D::Refuse
        );
        /* A live group waits and stops the walk. */
        assert_eq!(decide([OK, group(true, false, false)].into_iter()), D::Wait);
        assert_eq!(
            decide([group(true, false, false), group(false, true, false)].into_iter()),
            D::Wait
        );
        let mut seen = 0;
        let groups = [group(true, false, false), OK, OK]
            .into_iter()
            .inspect(|_| seen += 1);
        assert_eq!(decide(groups), D::Wait);
        assert_eq!(seen, 1);
        /* An exhausted successor refuses; an exhausted front is replayed (and fails). */
        assert_eq!(decide([OK, group(true, true, true)].into_iter()), D::Refuse);
        assert_eq!(decide([group(true, true, true), OK].into_iter()), D::Replay);
        assert_eq!(
            decide([group(true, true, true), group(true, true, true)].into_iter()),
            D::Replay
        );
        /* A group that ran after dropped ones fails the set; one that ran first retires. */
        assert_eq!(decide([OK, OK, RAN, RAN].into_iter()), D::Fail);
        assert_eq!(decide([OK, RAN, OK].into_iter()), D::Fail);
        assert_eq!(decide([group(true, true, true), RAN].into_iter()), D::Fail);
        assert_eq!(decide([RAN].into_iter()), D::Wait);
        assert_eq!(decide([RAN, OK].into_iter()), D::Wait);
        /* A started dropped group fails the set; failing still waits and refuses. */
        assert_eq!(decide([OK, LOST].into_iter()), D::Fail);
        assert_eq!(decide([LOST, OK].into_iter()), D::Fail);
        assert_eq!(
            decide([OK, RAN, group(true, false, false)].into_iter()),
            D::Wait
        );
        assert_eq!(
            decide([OK, RAN, group(false, true, false)].into_iter()),
            D::Refuse
        );
    }

    /// What a pending G17P command is to the replay decision, from its record. Render passes:
    /// the J700 integ-4p8 row's running render (gen 3, tiler 7093672330, fragment end unwritten)
    /// and `test_g17p_restart_marks`'s finished one. Compute words: stock's own retirement cases
    /// (g17/queue/compute/retirement.rs:547-680: `[10, 20]` ran, `[5, 5]` a zero-duration record),
    /// and a one-tick cancellation record, which stock's `CANCELLED_TICKS` names and never
    /// publishes again.
    #[test]
    fn test_g17p_restart_group() {
        use fence::{restart_group as group, ReplayGroup as G, RestartRecord as R};
        let ran = G {
            innocent: true,
            ran: true,
            ..G::default()
        };
        let abandoned = G {
            innocent: true,
            abandoned: true,
            ..G::default()
        };
        let lost = G {
            innocent: true,
            lost: true,
            ..G::default()
        };
        let live = G {
            innocent: true,
            ..G::default()
        };
        /* Renders: run to their end, never touched, or started and dropped. */
        assert_eq!(group(R::Render([100, 200]), true, true, false, 0), ran);
        assert_eq!(group(R::Render([0, 0]), true, true, false, 0), abandoned);
        assert_eq!(
            group(R::Render([7_093_672_330, 0]), true, true, false, 0),
            lost
        );
        /* Not kept by the restart: published after it, it is never run again. */
        assert_eq!(group(R::Render([0, 0]), true, false, false, 0), lost);
        /* Not retired yet, or failed. */
        assert_eq!(group(R::Render([0, 0]), false, true, false, 0), live);
        assert_eq!(
            group(R::Render([0, 0]), true, true, true, 0),
            G {
                innocent: false,
                ..G::default()
            }
        );
        /* Compute: words that start and end together never ran and run again. A record a tick
         * long, the restart's cancellation of a command firmware was running, did not run to its
         * end but may have started: it is dropped, never published again (stock publishes a
         * compute command again only on equal words, g17/queue/compute.rs:1622-1633). */
        assert_eq!(group(R::Compute([10, 20]), true, true, false, 0), ran);
        assert_eq!(group(R::Compute([5, 5]), true, true, false, 0), abandoned);
        assert_eq!(group(R::Compute([0, 0]), true, true, false, 0), abandoned);
        assert_eq!(group(R::Compute([5, 6]), true, true, false, 0), lost);
        assert_eq!(group(R::Compute([10, 0]), true, true, false, 0), lost);
        assert_eq!(group(R::None, true, true, false, 0), lost);
        /* Published again as often as it may be: replaying the set fails it instead. */
        assert_eq!(
            group(R::Render([0, 0]), true, true, false, fence::MAX_REPLAYS),
            G {
                exhausted: true,
                ..abandoned
            }
        );
        assert!(!group(R::Render([0, 0]), true, true, false, fence::MAX_REPLAYS - 1).exhausted);
    }

    /// A G17P queue's compute and render are decided apart after a restart, as stock decides each
    /// render pair and compute queue (`Queue::settle_engine`): a dropped command another engine's
    /// command waited for in firmware is never published again (`fence::consumed`, stock
    /// `has_firmware_consumer`), and that consumer fails at its retirement once the producer
    /// failed, though firmware ran it (`StampEntry::producer`, stock `check_firmware_producers`).
    /// A compute command that waits for nothing no longer fails the renders dropped beside it:
    /// decided together, as on J700 conc-fault-b arm 1 (asid 12, QID 48: "36 commands ... cannot
    /// all run again in order and fail"), they all failed.
    #[test]
    fn test_g17p_restart_engines_apart() {
        use fence::{decide_replay, FwTimes, ReplayDecision as D, SetMember};
        use kernel::dma_fence::RawDmaFence;
        extern "C" fn noop(_: *mut core::ffi::c_void) {}
        let worker = ok!(shim::Backlog::new(noop, core::ptr::null_mut()));
        let new_slot = |qid| {
            kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(qid, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            )
        };
        // SAFETY: the fences are live; `error` is read after they signalled.
        let error = |f: &kernel::dma_fence::Fence| unsafe { (*f.raw()).error };
        let decide = |slot: &fence::StampSlot, out: &mut KVec<SetMember>| {
            out.clear();
            slot.restart_set(out);
            decide_replay(out.iter().map(|m| m.group))
        };
        let mut members = KVec::new();
        ok!(members.reserve(fence::STAMP_RING_SIZE, GFP_KERNEL));
        let unrun: [u64; 2] = [0, 0];

        /* A render r1 and a compute command c1 that waits for it in firmware (`prior_render`),
         * both pending and unstarted at the restart. */
        let (rend, comp) = (ok!(new_slot(1)), ok!(new_slot(33)));
        rend.set_replay_worker(worker.as_raw());
        comp.set_replay_worker(worker.as_raw());
        let (r1, s1) = ok!(rend.push_full(
            &mut ok!(rend.prepare(false)),
            None,
            FwTimes::G17pRender(unrun.as_ptr()),
        ));
        let mut c1_words: [u64; 2] = [0, 0];
        let (c1, cs1) = ok!(comp.push_full(
            &mut ok!(comp.prepare(true)),
            None,
            FwTimes::G17pCompute([0; 2]),
        ));
        comp.set_ticks(cs1, c1_words.as_ptr());
        comp.set_kick(cs1, 0x301);
        rend.note_firmware_consumer(&r1);
        comp.set_producer(cs1, &r1);
        assert_eq!(rend.mark_g17p_restart(false), (0, 1));
        assert_eq!(comp.mark_g17p_restart(false), (0, 1));
        /* Firmware retires r1 without running it; c1's wait ends with that, and c1 runs. */
        assert_eq!(rend.retire_hardirq(s1, 1), 0);
        c1_words = [10, 20];
        core::hint::black_box(&c1_words);
        comp.note_compute_record(0x301, 10, 20);
        assert_eq!(comp.retire_hardirq(cs1, 1), 0);
        /* r1 has a consumer: never published again; its set fails. */
        assert_eq!(decide(&rend, &mut members), D::Fail);
        assert!(ok!(members.first()).group.lost);
        rend.abort_all(ENODATA);
        assert_eq!(error(&r1), ENODATA.to_errno());
        /* c1 ran before anything of its own engine was dropped: it retires as before, and fails
         * with ECANCELED, its producer having failed. */
        assert_eq!(decide(&comp, &mut members), D::Wait);
        assert!(ok!(members.first()).group.ran);
        comp.release_kept(ok!(members.first()).published);
        assert!(shim::fence_is_signaled(c1.raw()));
        assert_eq!(error(&c1), ECANCELED.to_errno());

        /* Renders r2 and r3 dropped beside a compute command c2 that waits for none of them, all
         * unstarted at the restart; c2 runs after it, between them in publication order. */
        let (rend, comp) = (ok!(new_slot(3)), ok!(new_slot(34)));
        rend.set_replay_worker(worker.as_raw());
        comp.set_replay_worker(worker.as_raw());
        let (r2, s2) = ok!(rend.push_full(
            &mut ok!(rend.prepare(false)),
            None,
            FwTimes::G17pRender(unrun.as_ptr()),
        ));
        let mut c2_words: [u64; 2] = [0, 0];
        let (c2, cs2) = ok!(comp.push_full(
            &mut ok!(comp.prepare(true)),
            None,
            FwTimes::G17pCompute([0; 2]),
        ));
        comp.set_ticks(cs2, c2_words.as_ptr());
        comp.set_kick(cs2, 0x302);
        let (r3, s3) = ok!(rend.push_full(
            &mut ok!(rend.prepare(false)),
            None,
            FwTimes::G17pRender(unrun.as_ptr()),
        ));
        assert_eq!(rend.mark_g17p_restart(false), (0, 2));
        assert_eq!(comp.mark_g17p_restart(false), (0, 1));
        assert_eq!(rend.retire_hardirq(s2, 1), 0);
        assert_eq!(rend.retire_hardirq(s3, 1), 0);
        c2_words = [30, 40];
        core::hint::black_box(&c2_words);
        comp.note_compute_record(0x302, 30, 40);
        assert_eq!(comp.retire_hardirq(cs2, 1), 0);
        /* Decided together, in publication order, c2 ran after a dropped render: all failed. */
        let mut joint = KVec::new();
        ok!(joint.reserve(2 * fence::STAMP_RING_SIZE, GFP_KERNEL));
        rend.restart_set(&mut joint);
        comp.restart_set(&mut joint);
        joint.sort_unstable_by_key(|m| m.published);
        assert_eq!(decide_replay(joint.iter().map(|m| m.group)), D::Fail);
        /* Apart: the renders are published again, and c2 retires as before. */
        assert_eq!(decide(&rend, &mut members), D::Replay);
        assert_eq!(decide(&comp, &mut members), D::Wait);
        comp.release_kept(ok!(members.first()).published);
        assert_eq!(error(&c2), 0);
        assert!(!shim::fence_is_signaled(r2.raw()) && !shim::fence_is_signaled(r3.raw()));
        rend.abort_all(ENODATA);
    }

    /// Work a G17P restart kept and firmware then retired unexecuted is held for its queue's
    /// decision, taken out, and published again under the fence it had; a replay push undone
    /// leaves that fence to its queue; work that ran first retires as before; a set where
    /// something ran after a dropped command fails. Compute is kept only when its words show it
    /// never ran, and fails as before when firmware does not retire it. Words as
    /// `test_g17p_restart_group`'s.
    #[test]
    fn test_g17p_restart_hold_and_replay() {
        use fence::{decide_replay, FwTimes, Parked, ReplayDecision, SetMember};
        use kernel::dma_fence::RawDmaFence;
        extern "C" fn noop(_: *mut core::ffi::c_void) {}
        let worker = ok!(shim::Backlog::new(noop, core::ptr::null_mut()));
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(1, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        slot.set_replay_worker(worker.as_raw());
        // SAFETY: the fences are live; `error` is read after they signalled.
        let error = |f: &kernel::dma_fence::Fence| unsafe { (*f.raw()).error };
        let signalled = |f: &kernel::dma_fence::Fence| shim::fence_is_signaled(f.raw());
        let push = |p: *const u64| {
            Value::value(slot.push_full(
                &mut Value::value(slot.prepare(false))?,
                None,
                FwTimes::G17pRender(p),
            ))
        };
        let set = |out: &mut KVec<SetMember>| {
            out.clear();
            slot.restart_set(out);
            decide_replay(out.iter().map(|m| m.group))
        };
        let mut members = KVec::new();
        ok!(members.reserve(fence::STAMP_RING_SIZE, GFP_KERNEL));
        let mut parked: KVec<Parked> = KVec::new();
        ok!(parked.reserve(fence::STAMP_RING_SIZE, GFP_KERNEL));
        let unrun: [u64; 2] = [0, 0];
        let mut first: [u64; 2] = [0, 0];
        /* Two renders kept, which firmware then retires without running: held, unsignalled. */
        let (f1, _) = ok!(push(first.as_ptr()));
        let (f2, s2) = ok!(push(unrun.as_ptr()));
        assert_eq!(slot.mark_g17p_restart(false), (0, 2));
        assert!(slot.kept_since().is_some());
        assert_eq!(slot.retire_hardirq(s2, 1), 0);
        assert!(!signalled(&f1) && !signalled(&f2));
        assert!(!slot.front_finished(s2));
        assert_eq!(set(&mut members), ReplayDecision::Replay);
        /* Taken out whole, in order, with their fences. */
        slot.take_set(&mut parked);
        assert_eq!(slot.in_flight(), 0);
        assert_eq!(parked.len(), 2);
        let p1 = ok!(parked.first());
        assert_eq!(p1.fence.raw(), f1.raw());
        assert!(slot.kept_since().is_none());
        /* Published again under its own fence, it runs and retires with it. */
        let mut prep = slot.prepare_replay(&p1.fence, false, p1.replays + 1, p1.watch);
        first = [100, 200];
        core::hint::black_box(&first);
        let (again, s3) = ok!(slot.push_full(&mut prep, None, FwTimes::G17pRender(first.as_ptr())));
        assert_eq!(again.raw(), f1.raw());
        assert!(slot.attach_timestamps(s3, None).is_none());
        assert_eq!(slot.retire_hardirq(s3, 1), 1);
        assert!(signalled(&f1));
        assert_eq!(error(&f1), 0);
        /* Dropped again after its last allowed republication: exhausted, so its set fails. */
        let (fx, sx) = ok!(push(unrun.as_ptr()));
        assert_eq!(slot.mark_g17p_restart(false), (0, 1));
        assert_eq!(slot.retire_hardirq(sx, 1), 0);
        let mut taken: KVec<Parked> = KVec::new();
        ok!(taken.reserve(fence::STAMP_RING_SIZE, GFP_KERNEL));
        slot.take_set(&mut taken);
        let px = ok!(taken.first());
        let mut prep = slot.prepare_replay(&px.fence, false, fence::MAX_REPLAYS, px.watch);
        let (again, sy) = ok!(slot.push_full(&mut prep, None, FwTimes::G17pRender(unrun.as_ptr())));
        assert_eq!(again.raw(), fx.raw());
        assert_eq!(slot.mark_g17p_restart(false), (0, 1));
        assert_eq!(slot.retire_hardirq(sy, 1), 0);
        assert_eq!(set(&mut members), ReplayDecision::Replay);
        assert!(ok!(members.first()).group.exhausted);
        slot.abort_all(ENODATA);
        assert_eq!(error(&fx), ENODATA.to_errno());
        /* A replay push undone leaves the fence to its queue, which ends it. */
        let p2 = ok!(parked.get(1));
        let mut prep = slot.prepare_replay(&p2.fence, false, p2.replays + 1, p2.watch);
        let (_, s4) = ok!(slot.push_full(&mut prep, None, FwTimes::G17pRender(unrun.as_ptr())));
        assert!(slot.rollback(s4, EIO));
        assert!(!signalled(&f2));
        p2.fence.set_error(ENODATA);
        p2.fence.signal();
        assert_eq!(error(&f2), ENODATA.to_errno());
        /* A kept render that runs after the restart retires as before. */
        let mut later: [u64; 2] = [0, 0];
        let (f5, s5) = ok!(push(later.as_ptr()));
        assert_eq!(slot.mark_g17p_restart(false), (0, 1));
        later = [100, 200];
        core::hint::black_box(&later);
        assert_eq!(slot.retire_hardirq(s5, 1), 0);
        assert_eq!(set(&mut members), ReplayDecision::Wait);
        let through = ok!(members.first()).published;
        slot.release_kept(through);
        assert!(signalled(&f5));
        assert_eq!(error(&f5), 0);
        /* Something that ran after a dropped one fails the set. */
        let mut ran: [u64; 2] = [0, 0];
        let (f6, _) = ok!(push(unrun.as_ptr()));
        let (f7, s7) = ok!(push(ran.as_ptr()));
        assert_eq!(slot.mark_g17p_restart(false), (0, 2));
        ran = [100, 200];
        core::hint::black_box(&ran);
        assert_eq!(slot.retire_hardirq(s7, 1), 0);
        assert_eq!(set(&mut members), ReplayDecision::Fail);
        slot.abort_all(ENODATA);
        assert_eq!(
            (error(&f6), error(&f7)),
            (ENODATA.to_errno(), ENODATA.to_errno())
        );
        /* Compute: kept only when its words show it never ran; failed as before when firmware
         * does not retire it. */
        let comp = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(44, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        comp.set_replay_worker(worker.as_raw());
        let zero: [u64; 2] = [5, 5];
        let started: [u64; 2] = [10, 20];
        let (c1, cs1) = ok!(comp.push_full(
            &mut ok!(comp.prepare(true)),
            None,
            FwTimes::G17pCompute([0; 2]),
        ));
        comp.set_ticks(cs1, started.as_ptr());
        let (c2, cs2) = ok!(comp.push_full(
            &mut ok!(comp.prepare(true)),
            None,
            FwTimes::G17pCompute([0; 2]),
        ));
        comp.set_ticks(cs2, zero.as_ptr());
        assert_eq!(comp.mark_g17p_restart(false), (1, 1));
        comp.retire_hardirq(cs1, 1);
        assert_eq!(error(&c1), ECANCELED.to_errno());
        assert!(!signalled(&c2));
        comp.fail_kept_compute(ECANCELED);
        assert_eq!(error(&c2), ECANCELED.to_errno());
        /* The worker goes only after the slots let it go. */
        slot.set_replay_worker(core::ptr::null_mut());
        comp.set_replay_worker(core::ptr::null_mut());
        drop(worker);
    }

    /// What a queue's close does with each SKSM graph (`queue::graph_release`). Released only
    /// when nothing of it remains for firmware; else quarantined while firmware runs, its
    /// context killed by a healthy firmware only if no kill of it was posted before, as stock
    /// kills a context only while none of it was published (`kill_releases_render`,
    /// `render_kill_eligible`, g17/runtime/compute_exit.rs:69-80, 478-487): a second kill made
    /// its firmware fault on the killed pair's own tiling queue.
    #[test]
    fn test_graph_release_kills_once() {
        use queue::{graph_release, GraphRelease};
        let quarantine = |kill| GraphRelease::Quarantine { kill };
        /* (healthy, stopped, drained, ack_unposted, killed, failed) */
        assert_eq!(
            graph_release(true, false, true, false, false, false, false),
            GraphRelease::Release
        );
        /* Work still in it: its context is killed, once. */
        assert_eq!(
            graph_release(true, false, false, false, false, false, false),
            quarantine(true)
        );
        assert_eq!(
            graph_release(true, false, false, false, true, false, false),
            quarantine(false)
        );
        /* A killed context's drained graph waits for the kill's acknowledgement, unkilled
         * again. */
        assert_eq!(
            graph_release(true, false, true, false, true, false, false),
            quarantine(false)
        );
        /* A channel-error ack firmware has not consumed names the queue: it stays. */
        assert_eq!(
            graph_release(true, false, true, true, false, false, false),
            quarantine(true)
        );
        /* An unhealthy firmware that still runs takes no release and no kill. */
        assert_eq!(
            graph_release(false, false, true, false, false, false, false),
            quarantine(false)
        );
        /* A stopped one runs nothing of it any more. */
        assert_eq!(
            graph_release(false, true, false, false, false, false, false),
            GraphRelease::Free
        );
        assert_eq!(
            graph_release(false, true, true, false, true, false, false),
            GraphRelease::Free
        );
    }

    /// A closed context whose compute failed is killed even when its graphs drained, as stock's
    /// `kill_route` takes the kill through its compute exit when `compute_failed`
    /// (g17/runtime/compute_exit.rs:124-134, 469-477, 742-747), and only once; its graphs then
    /// wait in the quarantine for that kill's acknowledgement, which a recovery does not stand
    /// in for (`quarantine_settled`). A drained one whose compute did not fail goes back as before.
    #[test]
    fn test_next_freelist_gen_wraps_nonzero() {
        use queue::next_freelist_gen;
        assert_eq!(next_freelist_gen(0), 1);
        assert_eq!(next_freelist_gen(1), 2);
        assert_eq!(next_freelist_gen(41), 42);
        assert_eq!(next_freelist_gen(u64::MAX), 1);
    }

    #[test]
    fn test_g17p_compute_pool_settled_before_release() {
        use queue::compute_quarantine_pool_settled;
        /* M5 and unused pools never hold quarantine after kill ack. */
        assert!(compute_quarantine_pool_settled(true, true, || false, false, false));
        assert!(compute_quarantine_pool_settled(false, false, || false, false, false));
        /* G17P used pool: clean drain with settled counters recycles without a restart. */
        assert!(compute_quarantine_pool_settled(false, true, || true, false, false));
        /* G17P used pool: unsettled counters stay quarantined until restart or stop. */
        assert!(!compute_quarantine_pool_settled(false, true, || false, false, false));
        assert!(compute_quarantine_pool_settled(false, true, || false, true, false));
        assert!(compute_quarantine_pool_settled(false, true, || false, false, true));
    }

    #[test]
    fn test_failed_context_killed_once_before_pooling() {
        use queue::{graph_release, quarantine_settled, GraphRelease};
        let quarantine = |kill| GraphRelease::Quarantine { kill };
        /* (healthy, stopped, drained, ack_unposted, killed, failed) */
        assert_eq!(
            graph_release(true, false, true, false, false, false, false),
            GraphRelease::Release
        );
        assert_eq!(
            graph_release(true, false, true, false, false, true, false),
            quarantine(true)
        );
        /* Its other graphs, after the first one's kill: no second kill. */
        assert_eq!(
            graph_release(true, false, true, false, true, true, false),
            quarantine(false)
        );
        /* A stopped firmware runs none of it. */
        assert_eq!(
            graph_release(false, true, true, false, false, true, false),
            GraphRelease::Free
        );
        /* (killed, kill_acked, drained, restarted, stopped): the killed graph stays until the
         * kill is acknowledged, whatever restarts happened, or until firmware stopped. */
        let never = || -> bool { false };
        assert!(!quarantine_settled(true, false, || true, false, false));
        assert!(!quarantine_settled(true, false, || true, true, false));
        assert!(quarantine_settled(true, true, never, false, false));
        assert!(quarantine_settled(true, false, never, false, true));
        /* Without a kill, as before: once drained, or after a recovery. */
        assert!(quarantine_settled(false, false, || true, false, false));
        assert!(quarantine_settled(false, false, never, true, false));
        assert!(!quarantine_settled(false, false, never, false, false));
    }

    /// A quarantined graph is never freed while firmware runs: its QIDs' firmware bindings name
    /// its queue records, rings and support pages, so once its context's kill is acknowledged it
    /// goes back to its pool as a released graph does, as stock returns a killed queue to service
    /// in place (`recycle_killed`, g17/queue/compute.rs:2497-2528).
    ///
    /// J700 integ-10b, the 4-way setX repro (bisect2/fault-repro/run1-i10b, 3 of 3 rounds): the
    /// watchdog gave up on seed0's compute on asid 5, its client closed, and its graphs went into
    /// the quarantine, its context killed. Its kill's acknowledgement let them go, freed with their
    /// QIDs, and 80 to 125 ms later the next new client broke: a shader read near VA 0 that no
    /// queue was blamed for, or a firmware crash reading NULL+8. On integ-10b again (occl-bisect
    /// 01-fresh-setX round 2) the firmware crashed reading +0x12 of an unmapped 16 KiB-aligned
    /// object in the host's firmware VA arena.
    #[test]
    fn test_quarantine_never_frees_while_firmware_runs() {
        use fw::restart_blamed_qid;
        use queue::{quarantine_exit, quarantine_settled, QuarantineExit};
        /* `quarantining SKSM compute qid=32 asid=5 drained=false submitted=11 prod=25 done=25`:
         * firmware consumed every item, the hung command never stamped, the teardown killed its
         * context. `quarantining SKSM render qid=1 asid=5 drained=true submitted=61
         * prod=8061051 done=8061051`: drained, its context killed. */
        let (prod, done) = (25u32, 25u32);
        let (rprod, rdone) = (8_061_051u32, 8_061_051u32);
        let undrained = || false;
        /* Both stay until the kill is acknowledged, a recovery or not. */
        assert!(!quarantine_settled(true, false, undrained, false, false));
        assert!(!quarantine_settled(true, false, || true, true, false));
        assert!(quarantine_settled(true, true, undrained, false, false));
        /* Then back to their pools, not freed, while firmware runs. */
        assert_eq!(
            quarantine_exit(false, || prod == done),
            QuarantineExit::Recycle
        );
        assert_eq!(
            quarantine_exit(false, || rprod == rdone),
            QuarantineExit::Recycle
        );
        /* A graph firmware still holds an item of waits; only a stopped firmware frees. */
        assert_eq!(quarantine_exit(false, || false), QuarantineExit::Keep);
        assert_eq!(quarantine_exit(true, || true), QuarantineExit::Free);
        assert_eq!(quarantine_exit(true, || false), QuarantineExit::Free);
        /* Round 1, 80 ms after the quarantine: `fw event tag=4 w=[0x0,0x0,0xffffffff,0x0]
         * fault_info=0x8269120211 fault_addr=0x1`, logged `recovery gen=1 blamed_qid=-1 asid=9
         * unit=0x1 R va=0x40`: asid 9, a client that started 46 ms after the quarantine, read VA
         * 0x40 through a shader's L1 (UL1C 0), on no queue firmware could name. */
        let finfo: u64 = 0x0082_6912_0211;
        assert_eq!(restart_blamed_qid(0xffff_ffff), -1);
        assert_eq!(((finfo >> 17) & 0x3f, (finfo >> 9) & 0xff), (9, 0x1));
        assert!(finfo & 0x10 != 0);
        assert_eq!(1u64 << 6, 0x40);
        /* occl-bisect round 2: `ESR 0x96000007, FAR 0xfffffc2007bcc012`: a level-3 translation
         * fault on a read, 0x12 into a 16 KiB-aligned object of the host's firmware VA arena. */
        let far: u64 = 0xffff_fc20_07bc_c012;
        let esr: u64 = 0x9600_0007;
        assert_eq!(esr & 0x3f, 0x07);
        assert_eq!(esr & (1 << 6), 0);
        assert_eq!(far.wrapping_sub(0xffff_fc20_0000_0000) & 0x3fff, 0x12);
    }

    /// Stock's compute failure is a firmware compute fault whose queue's commands are not yet
    /// witnessed retired (`Queue::fault_pending`, g17/queue/compute.rs:1018-1037), its witness
    /// the stored stamp or the fault's own when newer, over a consumed ring (`quarantined_retired`,
    /// g17/queue/compute/retirement.rs:206-226). The slot keeps the newest fault (`note_fault`).
    #[test]
    fn test_compute_fault_pending() {
        use queue::compute_fault_pending;
        /* Raw stamps: kick n stamps n * 0x100. Commands up to kick 7 published. */
        let target = 7 * 0x100;
        /* (fault, consumed, stored, target) */
        assert!(!compute_fault_pending(None, false, 0, target));
        /* Kick 5 failed, 6 and 7 never run: held. */
        assert!(compute_fault_pending(
            Some(5 * 0x100),
            true,
            4 * 0x100,
            target
        ));
        assert!(compute_fault_pending(
            Some(5 * 0x100),
            false,
            4 * 0x100,
            target
        ));
        /* The last kick failed and firmware consumed the ring: its fault witnesses it. */
        assert!(!compute_fault_pending(
            Some(7 * 0x100),
            true,
            6 * 0x100,
            target
        ));
        /* ... but not while firmware still holds an item of it. */
        assert!(compute_fault_pending(
            Some(7 * 0x100),
            false,
            6 * 0x100,
            target
        ));
        /* A later stamp stored after the fault witnesses everything. */
        assert!(!compute_fault_pending(
            Some(5 * 0x100),
            true,
            7 * 0x100,
            target
        ));
        /* Across the stamp wrap. */
        assert!(!compute_fault_pending(
            Some(0x100),
            true,
            0xffff_ff00,
            0x100
        ));
        assert!(compute_fault_pending(
            Some(0xffff_ff00),
            true,
            0xffff_fe00,
            0x100
        ));

        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(32, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        assert_eq!(slot.compute_fault(), None);
        slot.note_compute_fault(5 * 0x100);
        slot.note_compute_fault(3 * 0x100);
        assert_eq!(slot.compute_fault(), Some(5 * 0x100));
        slot.note_compute_fault(0);
        assert_eq!(slot.compute_fault(), Some(5 * 0x100));
        slot.note_compute_fault(9 * 0x100);
        assert_eq!(slot.compute_fault(), Some(9 * 0x100));
    }

    /// The J700 integ-8 wide dEQP-VK pass at `--jobs 4` (2026-12-10, kernel 6b33ef837a52,
    /// wide-cts/out/a_sync and g_renderpass): two G17P restarts each found asid 6 guilty of a GPU
    /// page fault, and its queues stayed bound to firmware; 1.5 s after the second, the firmware
    /// crashed (EL1t, ESR 0x96000004, FAR 0x8, its thread `agx_scheduler`) with commands of
    /// asids 5 and 6 in flight. Stock closes a failed VM's queues for its open client once the
    /// restart is over (`close_failed_owners`, g17/runtime/compute_exit.rs:489-550): who, and
    /// when (`queue::failed_open_owner`).
    #[test]
    fn test_g17p_failed_open_owner() {
        use fw::restart_blamed_qid;
        use queue::{failed_open_owner, OpenOwner};
        /* The UAT fault_info fields `run_classic_recovery` decodes: the ASID in bits [22:17],
         * the unit in [16:9], a read when bit 4 is set. */
        let asid = |finfo: u64| ((finfo >> 17) & 0x3f) as u32;
        let unit = |finfo: u64| ((finfo >> 9) & 0xff) as u32;
        /* gen 1 (a_sync): `fw event tag=4 w=[0x0,0x0,0x22,0x0] fault_info=0x81a90c0211
         * fault_addr=0x0`, logged as `recovery gen=1 blamed_qid=34 asid=6 unit=0x1 R L0 rsn=0
         * va=0x0`: a shader's read of VA 0 (UL1C instance 0). */
        let gen1: u64 = 0x0081_a90c_0211;
        assert_eq!(restart_blamed_qid(0x22), 34);
        assert_eq!((asid(gen1), unit(gen1), gen1 & 0x10 != 0), (6, 0x1, true));
        /* gen 2 (g_renderpass): `w=[0x1,0x0,0x21,0x0] fault_info=0x81a90c2211`, logged as
         * `recovery gen=2 blamed_qid=33 asid=6 unit=0x11 R L0 rsn=0 va=0x0` (UL1C instance 1);
         * asid 8's render was running on queues 6/7 at the halt. */
        let gen2: u64 = 0x0081_a90c_2211;
        assert_eq!(restart_blamed_qid(0x21), 33);
        assert_eq!((asid(gen2), unit(gen2), gen2 & 0x10 != 0), (6, 0x11, true));
        /* A page fault names its VM guilty (`g17p_restart_verdict`): asid 6, both times. */
        let guilty = (1u64 << asid(gen1)) | (1u64 << asid(gen2));
        assert_eq!(guilty, 1u64 << 6);
        let failed = |a: u32| guilty & (1u64 << a) != 0;
        /* (g17p, vm_failed, open, holds, healthy, recovering). Asid 6's queue (compute QID 34
         * at gen 1, 33 at gen 2), open and holding graphs: closed once the recovery has ended,
         * looked at again while it runs. */
        assert_eq!(
            failed_open_owner(true, failed(6), true, true, true, false),
            OpenOwner::Close
        );
        assert_eq!(
            failed_open_owner(true, failed(6), true, true, true, true),
            OpenOwner::Later
        );
        /* The bystanders keep their queues: asid 8, whose running render the halt cut, and
         * asid 5, in flight at the crash. */
        for a in [5, 8] {
            assert_eq!(
                failed_open_owner(true, failed(a), true, true, true, false),
                OpenOwner::Keep
            );
        }
        /* Not on M5 or Classic: stock leaves M5 out (it takes published work back through its
         * recovery target). */
        assert_eq!(
            failed_open_owner(false, failed(6), true, true, true, false),
            OpenOwner::Keep
        );
        /* Not once its client destroyed it or its drop began, nor once the kernel closed it;
         * not without firmware state; not on firmware that crashed or was stopped. */
        assert_eq!(
            failed_open_owner(true, failed(6), false, true, true, false),
            OpenOwner::Keep
        );
        assert_eq!(
            failed_open_owner(true, failed(6), true, false, true, false),
            OpenOwner::Keep
        );
        assert_eq!(
            failed_open_owner(true, failed(6), true, true, false, false),
            OpenOwner::Keep
        );
        assert_eq!(
            failed_open_owner(true, failed(6), true, true, false, true),
            OpenOwner::Keep
        );
    }

    /// Only a queue's first close gives its firmware state back (`queue::Closed`), as only a
    /// context's first close counts in stock (`Context::note_closed`, `is_closed`,
    /// g17/context.rs:938-950). After the kernel closed asid 6's queue for its open client, the
    /// client's own close (the queue's drop) releases, kills and frees nothing again: no
    /// second SchedulerStateRelease, ContextKill or FreeListRelease, and its QID, which
    /// another queue may hold by then, is not freed twice.
    #[test]
    fn test_queue_closes_once() {
        use queue::Closed;
        /* Closed for its open client after a restart convicted its VM, then by its client. */
        let mut c = Closed::default();
        assert_eq!(c, Closed::Open);
        assert!(c.close(true));
        assert_eq!(c, Closed::ForOpenClient);
        assert!(!c.close(false));
        assert_eq!(c, Closed::ForOpenClient);
        /* A later restart that convicts the VM again closes nothing. */
        assert!(!c.close(true));
        /* Closed by its client first: the kernel finds it closed. */
        let mut c = Closed::default();
        assert!(c.close(false));
        assert_eq!(c, Closed::ByClient);
        assert!(!c.close(true));
        assert_eq!(c, Closed::ByClient);
    }

    /// A G17P restart that finds a VM guilty fails its commands with EIO and keeps none, then
    /// tells the backlog worker of each queue of it (`StampSlot::kick_worker`), which closes
    /// the queue for its open client (`Queue::close_for_open_client`): asid 6's queues at the
    /// J700 integ-8 restarts (`test_g17p_failed_open_owner`). Once the queue's drop let its
    /// worker go, the slot tells nobody.
    #[test]
    fn test_g17p_guilty_restart_tells_worker() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use kernel::dma_fence::RawDmaFence;
        use kernel::time::{delay::fsleep, Delta};
        static RUNS: AtomicU32 = AtomicU32::new(0);
        extern "C" fn count(_: *mut core::ffi::c_void) {
            RUNS.fetch_add(1, Ordering::AcqRel);
        }
        /* Whether the worker ran since `before` runs, within `ms`. */
        let ran_since = |before: u32, ms: u32| {
            for _ in 0..ms {
                if RUNS.load(Ordering::Acquire) != before {
                    return true;
                }
                fsleep(Delta::from_millis(1));
            }
            RUNS.load(Ordering::Acquire) != before
        };
        let worker = ok!(shim::Backlog::new(count, core::ptr::null_mut()));
        /* Compute QID 33, blamed at gen 2. */
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(33, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        slot.set_replay_worker(worker.as_raw());
        // SAFETY: the fence is live; `error` is read after it signalled.
        let error = |f: &kernel::dma_fence::Fence| unsafe { (*f.raw()).error };
        let (f, _) = ok!(slot.push(true));
        let before = RUNS.load(Ordering::Acquire);
        assert_eq!(slot.mark_g17p_restart(true), (1, 0));
        slot.abort_all(EIO);
        assert_eq!(error(&f), EIO.to_errno());
        assert_eq!(slot.in_flight(), 0);
        slot.kick_worker();
        assert!(ran_since(before, 1000));
        /* The queue's drop clears the worker before it stops it. */
        slot.set_replay_worker(core::ptr::null_mut());
        let settled = RUNS.load(Ordering::Acquire);
        slot.kick_worker();
        assert!(!ran_since(settled, 20));
        drop(worker);
    }

    /// A G17P restart keeps the renders that had not started, and firmware runs them after it:
    /// the first publication after it still waits in firmware for the newest one
    /// (`Queue::keep_surviving_kicks`), as stock waits for every retained render whose fence has
    /// not signalled. A kick the restart failed, or that retired, is forgotten. The running
    /// render's tiler start is the J700 integ-4p8 render-shared row's (gen 3, asid 5, pair queues
    /// 0/1, so FS queue 1); the finished pass is `test_g17p_restart_marks`'s and the kicks follow
    /// `test_m5_compute_record_ticks`'s G17P one. Neither log nor stock gives real kick words.
    #[test]
    fn test_g17p_restart_keeps_surviving_kicks() {
        use fence::FwTimes;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(1, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let push = |p: *const u64, kick: u64| {
            let pushed = Value::value(slot.push_full(
                &mut Value::value(slot.prepare(false))?,
                None,
                FwTimes::G17pRender(p),
            ));
            if let Some((_, stamp)) = pushed.as_ref() {
                slot.set_kick(*stamp, kick);
            }
            pushed
        };
        let done: [u64; 2] = [100, 200];
        let running: [u64; 2] = [7_093_672_330, 0];
        let unrun: [u64; 2] = [0, 0];
        let (k1, k2, k3, k4) = (
            0x200_0000_0009,
            0x200_0000_000a,
            0x200_0000_000b,
            0x200_0000_000c,
        );
        let (_f1, _) = ok!(push(done.as_ptr(), k1));
        let (_f2, _) = ok!(push(running.as_ptr(), k2));
        let (_f3, s3) = ok!(push(unrun.as_ptr(), k3));
        let (_f4, s4) = ok!(push(unrun.as_ptr(), k4));
        /* Without a restart nothing was kept: the queue's own record of its last kick stands. */
        assert_eq!(slot.surviving_kick(), None);
        /* The restart fails the running render and keeps the two that had not started. */
        assert_eq!(slot.mark_g17p_restart(false), (1, 2));
        assert_eq!(slot.surviving_kick(), Some(k4));
        assert_eq!(
            queue::surviving_kick(Some((1, k4)), slot.surviving_kick()),
            Some((1, k4))
        );
        /* The done, interrupted and first kept ones retire; the newest kept one still runs. */
        assert_eq!(slot.retire_hardirq(s3, 1), 3);
        assert_eq!(slot.surviving_kick(), Some(k4));
        /* Once it retired, no wait is left. */
        assert_eq!(slot.retire_hardirq(s4, 1), 1);
        assert_eq!(slot.surviving_kick(), None);
        assert_eq!(queue::surviving_kick(Some((1, k4)), None), None);
        /* A guilty VM's kept render fails with the rest of its work: forgotten. */
        let (_f5, _) = ok!(push(unrun.as_ptr(), k4 + 1));
        assert_eq!(slot.mark_g17p_restart(true), (1, 0));
        assert_eq!(slot.surviving_kick(), None);
        /* G17P compute fails at a restart: the queue's last compute kick is forgotten. */
        let comp = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(44, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (_c, cs) = ok!(comp.push_full(
            &mut ok!(comp.prepare(true)),
            None,
            FwTimes::G17pCompute([0; 2]),
        ));
        comp.set_kick(cs, k1);
        assert_eq!(comp.mark_g17p_restart(false), (1, 0));
        assert_eq!(comp.surviving_kick(), None);
        assert_eq!(
            queue::surviving_kick(Some((44, k1)), comp.surviving_kick()),
            None
        );
    }

    #[test]
    fn test_progress_since() {
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(16, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        /* Idle: nothing to watch. */
        assert_eq!(slot.progress_since(), None);
        let before = fence::now_ns();
        let (_, s1) = ok!(slot.push(true));
        let first = ok!(slot.progress_since());
        assert!(first >= before);
        /* A command queued behind a pending one does not move the clock. */
        let (_, s2) = ok!(slot.push(true));
        assert_eq!(slot.progress_since(), Some(first));
        /* The first one retires: the next one starts about now. */
        assert_eq!(slot.retire_hardirq(s1, 1), 1);
        assert!(ok!(slot.progress_since()) >= first);
        /* A moved stage is progress too; on an idle slot it is nothing. */
        let later = fence::now_ns();
        slot.note_progress(later);
        assert_eq!(slot.progress_since(), Some(later));
        assert_eq!(slot.retire_hardirq(s2, 1), 1);
        assert_eq!(slot.progress_since(), None);
        slot.note_progress(fence::now_ns());
        assert_eq!(slot.progress_since(), None);
        /* An aborted slot is idle. */
        let _ = ok!(slot.push(true));
        assert!(slot.progress_since().is_some());
        slot.abort_all(ETIMEDOUT);
        assert_eq!(slot.progress_since(), None);
    }

    #[test]
    fn test_fw_wait_sources() {
        use kernel::dma_fence::RawDmaFence;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(5, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (f, _) = ok!(slot.push(true));
        /* A command never exported is waited for on the host. */
        // SAFETY: `f` holds a reference.
        assert_eq!(unsafe { fence::fw_source(f.raw()) }, None);
        let src = fence::FwSource {
            qid: 37,
            ts: 0x12_3456_789a,
            render: true,
            vm: 3,
            gen: 2,
            has_host_ts: false,
        };
        fence::export_source(&f, src);
        // SAFETY: `f` holds a reference.
        assert_eq!(unsafe { fence::fw_source(f.raw()) }, Some(src));
        assert_eq!(src.dep_word(), 0x12_3456_789a | (37 << 40));
        /* A different channel or pair lacks the first one's parent dependency. Only
         * another kick on the same channel or pair may elide the input wait. */
        let mut waits = queue::FwWaits::new();
        assert!(waits.adopt(&f, src.vm, false));
        assert!(waits.untaken());
        for (compute, channel) in [(true, 0), (false, 1), (true, 2), (false, 0), (true, 1)] {
            let mut deps = [(0, 0, 0); 8];
            assert!(waits.settled(compute, channel, src.gen));
            assert_eq!(waits.take(compute, channel, &mut deps), 1);
            assert_eq!(deps[0], (src.qid, src.ts, if compute { 1 } else { 2 }));
            assert!(!waits.untaken());
            assert!(waits.settled(compute, channel, src.gen));
            assert_eq!(waits.take(compute, channel, &mut deps), 0);
        }
        assert!(!waits.settled(true, 0, src.gen + 1));
        /* The highest QID decodes whole, apart from the source's flags. */
        let (f2, s2) = ok!(slot.push(false));
        let top = fence::FwSource {
            qid: crate::chip::MAX_QIDS - 1,
            render: false,
            ..src
        };
        fence::export_source(&f2, top);
        // SAFETY: `f2` holds a reference.
        assert_eq!(unsafe { fence::fw_source(f2.raw()) }, Some(top));
        /* Another driver's fence never is. */
        let stub = shim::fence_stub();
        // SAFETY: `stub` holds a reference.
        assert_eq!(unsafe { fence::fw_source(stub.raw()) }, None);
        /* Only fences that have not signalled are leaves. */
        let mut leaves = [const { None }; 8];
        assert_eq!(shim::fence_leaves(&f, &mut leaves), Some(1));
        assert_eq!(shim::fence_leaves(&stub, &mut leaves[1..]), Some(0));
        assert_eq!(leaves[0].as_ref().map(|l| l.raw()), Some(f.raw()));
        assert_eq!(slot.retire_hardirq(s2, 1), 2);
        assert_eq!(shim::fence_leaves(&f, &mut leaves[1..]), Some(0));
    }

    /// A source exported while its producer slot has pending host-written timestamps
    /// (`FwSource::has_host_ts`) is adopted in firmware by a non-query-accessing consumer
    /// (renders or `NO_QUERY_ACCESS` computes), and falls back to a host wait for a
    /// query-accessing compute consumer.
    #[test]
    fn test_fw_wait_host_ts_decoupling() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{publication_waits, settle_inputs, FwWaits};
        const VM: u32 = 9;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(11, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (f, _) = ok!(slot.push(true));
        let src = fence::FwSource {
            qid: 11,
            ts: 0x200,
            render: false,
            vm: VM,
            gen: 4,
            has_host_ts: true,
        };
        fence::export_source(&f, src);
        // SAFETY: `f` holds a reference.
        assert_eq!(unsafe { fence::fw_source(f.raw()) }, Some(src));

        /* Query-accessing consumer: refuses firmware adoption and keeps the host wait. */
        let mut qa_waits = FwWaits::new();
        assert!(!qa_waits.adopt(&f, VM, false));
        assert!(!qa_waits.untaken());
        assert!(!qa_waits.has_host_ts());

        /* Non-query-accessing / render consumer: adopts the firmware wait. */
        let mut nqa_waits = FwWaits::new();
        assert!(nqa_waits.adopt(&f, VM, true));
        assert!(nqa_waits.untaken());
        assert!(nqa_waits.has_host_ts());
        let mut deps = [(0, 0, 0); 8];
        assert!(nqa_waits.settled(false, 0, src.gen));
        assert_eq!(nqa_waits.take(false, 0, &mut deps), 1);
        assert_eq!(deps[0], (src.qid, src.ts, 1));

        /* Deferred settle_inputs: same split between non-query and query-accessing consumers. */
        let mut inputs = KVec::new();
        ok!(inputs.push(f.clone(), GFP_KERNEL));
        let mut host = KVec::new();
        let mut failed = false;
        let mut fw_nqa = FwWaits::new();
        ok!(settle_inputs(
            &mut inputs,
            &mut host,
            &mut failed,
            true,
            true,
            &mut fw_nqa,
            VM,
            src.gen,
        ));
        assert!(host.is_empty() && !failed && fw_nqa.untaken() && fw_nqa.has_host_ts());

        let mut fw_qa = FwWaits::new();
        ok!(settle_inputs(
            &mut inputs,
            &mut host,
            &mut failed,
            true,
            false,
            &mut fw_qa,
            VM,
            src.gen,
        ));
        assert_eq!((host.len(), inputs.len()), (1, 0));
        assert!(!fw_qa.untaken() && !fw_qa.has_host_ts());

        /* publication_waits does not stall on a kept sibling when a published leaf has_host_ts
         * and the consumer accesses queries. */
        let mut pubs = KVec::new();
        assert!(!ok!(publication_waits(&f, VM, false, &mut pubs)));
        assert!(pubs.is_empty());

        slot.abort_all(ECANCELED);
    }

    /// Transitive `has_host_ts` tracking on a consumer queue (`ForeignTsWriters`), out-of-order
    /// slot retirement preservation via `OutFence` leaves, recomputation of `FwWaits::has_host_ts()`
    /// in `settled()`, inline capacity bounds, and `Deferred` `no_query_access` gating.
    #[test]
    fn test_fw_wait_transitive_host_ts_and_settle() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{deferred_no_query_access, ForeignTsWriters, FwWaits, FOREIGN_TS_MAX};
        const VM: u32 = 12;

        /* Producer queue P exports a fence with pending host-written timestamps. */
        let slot_p = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(31, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (f_p, s_p) = ok!(slot_p.push(true));
        let src_p = fence::FwSource {
            qid: 31,
            ts: 0x300,
            render: false,
            vm: VM,
            gen: 7,
            has_host_ts: true,
        };
        fence::export_source(&f_p, src_p);

        /* Consumer queue Q adopts P's fence with NO_QUERY_ACCESS and retains it in
         * `ForeignTsWriters` without heap allocation. */
        let mut q_waits = FwWaits::new();
        assert!(q_waits.adopt(&f_p, VM, true));
        assert!(q_waits.has_host_ts());
        assert!(q_waits.settled(false, 0, src_p.gen));
        let mut q_foreign = ForeignTsWriters::new();
        assert!(q_foreign.can_record(&q_waits));
        let mut deps = [(0, 0, 0); 8];
        assert_eq!(q_waits.take(false, 0, &mut deps), 1);
        q_foreign.record(&q_waits);

        /* Subsequent query-reading submit on Q sees the pending foreign timestamp writer. */
        let pending = q_foreign.first_pending();
        assert!(pending.is_some());
        assert_eq!(pending.as_ref().map(|f| f.raw()), Some(f_p.raw()));
        assert!(q_foreign.has_pending());

        /* Queue Q exports its own slot fence with `has_host_ts = slot_q.host_timestamps_pending()`
         * (`false`) and arms its visible output fence over `[f_q1, snapshot_pending()]`. */
        let slot_q = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(32, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (f_q1, s_q1) = ok!(slot_q.push(false));
        assert!(!slot_q.host_timestamps_pending());
        fence::export_source(
            &f_q1,
            fence::FwSource {
                qid: 32,
                ts: 0x400,
                render: true,
                vm: VM,
                gen: 7,
                has_host_ts: slot_q.host_timestamps_pending(),
            },
        );
        let snap = q_foreign.snapshot_pending();
        let foreign_f = ok!(snap[0].as_ref());
        assert_eq!(foreign_f.raw(), f_p.raw());
        let out_q1 = ok!(shim::OutFence::new()).arm(&[f_q1.raw(), foreign_f.raw()], None);

        /* Out-of-order retirement: retire Q's slot BEFORE P's host write completes.
         * Q's visible output fence must stay unsignalled until P retires, so a query-reading
         * 3rd queue R still keeps a host wait instead of skipping Q's fence, while a
         * non-query queue Q2 still adopts P in firmware without a host stall. */
        assert_eq!(slot_q.retire_hardirq(s_q1, 1), 1);
        assert!(shim::fence_is_signaled(f_q1.raw()));
        assert!(!shim::fence_is_signaled(out_q1.raw()));
        let mut r_waits = FwWaits::new();
        assert!(!r_waits.adopt(&out_q1, VM, false));
        let mut q2_waits = FwWaits::new();
        assert!(q2_waits.adopt(&out_q1, VM, true));
        assert!(q2_waits.has_host_ts());

        /* Another FwWaits still holding f_p untaken (to verify settled() recomputes has_host_ts). */
        let mut untaken_waits = FwWaits::new();
        assert!(untaken_waits.adopt(&f_p, VM, true));
        assert!(untaken_waits.has_host_ts());

        /* Push Q's second command before P retires, wrapped with P in out_q2. */
        let (f_q2, s_q2) = ok!(slot_q.push(false));
        fence::export_source(
            &f_q2,
            fence::FwSource {
                qid: 32,
                ts: 0x401,
                render: true,
                vm: VM,
                gen: 7,
                has_host_ts: slot_q.host_timestamps_pending(),
            },
        );
        let out_q2 = ok!(shim::OutFence::new()).arm(&[f_q2.raw(), f_p.raw()], None);

        /* Once P's fence signals (after P's host timestamps are written), out_q1 signals,
         * Q's foreign writer clears, out_q2 drops its signalled P leaf so even query-reading R
         * adopts f_q2 in firmware, and `FwWaits::settled()` clears `has_host_ts`. */
        assert_eq!(slot_p.retire_hardirq(s_p, 1), 1);
        assert!(shim::fence_is_signaled(out_q1.raw()));
        assert!(!shim::fence_is_signaled(out_q2.raw()));
        assert!(q_foreign.first_pending().is_none());
        assert!(!q_foreign.has_pending());
        assert!(untaken_waits.settled(true, 0, src_p.gen));
        assert!(!untaken_waits.has_host_ts());
        assert!(q_waits.settled(false, 0, src_p.gen));
        assert!(!q_waits.has_host_ts());
        assert!(r_waits.adopt(&out_q2, VM, false));
        assert!(!r_waits.has_host_ts());

        /* Inline capacity guard: FOREIGN_TS_MAX distinct foreign contexts fit, a 4th unsignalled
         * context is rejected by `can_record()` instead of being dropped, and updating an
         * existing context still fits. */
        let mut cap_foreign = ForeignTsWriters::new();
        let mut cap_slots: KVec<kernel::sync::Arc<fence::StampSlot>> = KVec::new();
        let mut cap_stamps: KVec<u64> = KVec::new();
        for i in 0..=FOREIGN_TS_MAX {
            let slot = ok!(kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(40 + i as u32, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            ));
            let (f, s) = ok!(slot.push(true));
            fence::export_source(
                &f,
                fence::FwSource {
                    qid: 40 + i as u32,
                    ts: 0x500 + i as u64,
                    render: false,
                    vm: VM,
                    gen: 7,
                    has_host_ts: true,
                },
            );
            let mut w = FwWaits::new();
            assert!(w.adopt(&f, VM, true));
            if i < FOREIGN_TS_MAX {
                assert!(cap_foreign.can_record(&w));
                cap_foreign.record(&w);
            } else {
                assert!(!cap_foreign.can_record(&w));
                assert!(w.first_host_ts_fence().is_some());
                /* Retiring one existing context reopens a slot for the 4th writer. */
                assert_eq!(ok!(cap_slots.first()).retire_hardirq(*ok!(cap_stamps.first()), 1), 1);
                assert!(cap_foreign.can_record(&w));
                cap_foreign.record(&w);
            }
            ok!(cap_slots.push(slot, GFP_KERNEL));
            ok!(cap_stamps.push(s, GFP_KERNEL));
        }
        for (slot, s) in cap_slots.iter().zip(cap_stamps.iter()).skip(1) {
            assert_eq!(slot.retire_hardirq(*s, 1), 1);
        }

        /* Deferred worker `no_query_access` requires both KICK flag and per-compute flags. */
        let mut render_cmd = ring::DecodedCmd::zeroed();
        render_cmd.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        let mut comp_nqa = ring::DecodedCmd::zeroed();
        comp_nqa.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        comp_nqa.compute.compute_flags =
            uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS;
        let mut comp_qa = ring::DecodedCmd::zeroed();
        comp_qa.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        assert!(!deferred_no_query_access(false, &[render_cmd.clone()]));
        assert!(deferred_no_query_access(true, &[render_cmd.clone(), comp_nqa.clone()]));
        assert!(!deferred_no_query_access(true, &[render_cmd, comp_nqa, comp_qa]));

        assert_eq!(slot_q.retire_hardirq(s_q2, 1), 1);
    }

    #[test]
    fn test_compute_placement() {
        use queue::{compute_spread, CompThrough, ComputeLog, ComputeMark};
        use ring::{COST_AUTO, COST_HEAVY, COST_LIGHT};

        assert!(compute_spread(COST_HEAVY, false));
        assert!(!compute_spread(COST_LIGHT, true));
        for cost in [0, COST_AUTO] {
            assert!(!compute_spread(cost, false));
            assert!(compute_spread(cost, true));
        }

        let mut log = ok!(ComputeLog::new());
        let mark = |seq, ch| ComputeMark {
            seq,
            ch,
            kick: 10 + seq,
            stamp: seq,
        };
        for (seq, ch) in [(1, 1), (2, 0), (3, 1), (4, 2)] {
            log.note(mark(seq, ch));
        }
        // C5 names C2, so C1 is required but neither C3 nor C4 is.
        let at = |back, ch| log.compute_prior(5, back, ch);
        assert_eq!(at(3, 1), CompThrough::At(mark(1, 1)));
        assert_eq!(at(3, 2), CompThrough::Nothing);
        assert_eq!(at(2, 1), CompThrough::At(mark(3, 1)));
        assert_eq!(at(1, 2), CompThrough::Newest);
        assert_eq!(at(5, 1), CompThrough::Nothing);
        assert_eq!(at(0, 1), CompThrough::Nothing);

        log.note(mark(130, 0));
        assert_eq!(log.compute_prior(131, 130, 1), CompThrough::Newest);
    }

    /// A compute kick's channel, as stock picks it (`compute_direct`, g17/runtime.rs:4040-4090).
    #[test]
    fn test_m5_sibling_visibility() {
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(32, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let mut channel = queue::ComputeVisibility::default();
        let (_, first) = ok!(slot.push(true));
        channel.publish(first, false);
        let (_, second) = ok!(slot.push(true));
        channel.publish(second, false);
        let (_, third) = ok!(slot.push(true));
        channel.publish(third, true);
        slot.retire_hardirq(first, 0);
        assert!(channel.pending(&slot).is_some());
        slot.retire_hardirq(second, 0);
        assert!(channel.pending(&slot).is_none());
        assert_eq!(slot.in_flight(), 1);
        slot.retire_hardirq(third, 0);
    }

    #[test]
    fn test_compute_channel() {
        use queue::compute_channel as pick;
        /* A kick that does not fan out, or finds the primary idle, stays on it. */
        assert_eq!(pick(false, &[(5, 1), (0, 0)], true), Some(0));
        assert_eq!(pick(true, &[(0, 3), (2, 1)], true), Some(0));
        /* So does one while fewer than two kicks are in flight. */
        assert_eq!(pick(true, &[(1, 3)], true), Some(0));
        /* Every channel busy, and one may be added: a new sibling. */
        assert_eq!(pick(true, &[(2, 3)], true), None);
        assert_eq!(pick(true, &[(1, 3), (1, 2)], true), None);
        /* Else the least loaded, the one that took a kick longest ago first. */
        assert_eq!(pick(true, &[(2, 3), (0, 1)], true), Some(1));
        assert_eq!(pick(true, &[(1, 3), (1, 2), (1, 4)], false), Some(1));
        assert_eq!(pick(true, &[(2, 3)], false), Some(0));
    }

    /// An SKSM queue's compute and render graphs are built on the backlog worker, never in a
    /// KICK, as stock builds a queue's compute state and render pair on its publication worker
    /// (g17/runtime.rs:4838-4896, g17/runtime/render/prepare.rs:921-922).
    #[test]
    fn test_sksm_graph_from_worker() {
        use queue::sksm_graph_from_worker as from_worker;
        /* A KICK whose SKSM queue has no graph yet keeps the command for the worker. */
        assert!(from_worker(false, false, true));
        /* The worker builds it; with a graph a KICK publishes directly. */
        assert!(!from_worker(false, false, false));
        assert!(!from_worker(false, true, true));
        assert!(!from_worker(false, true, false));
        /* Classic has no per-queue graph. */
        assert!(!from_worker(true, false, true));
        assert!(!from_worker(true, false, false));
    }

    /// A KICK that keeps an SKSM queue's first render command for the backlog worker takes the
    /// queue's render-graph claim itself, once, as stock's SUBMIT claims a context's render pool
    /// before the pair is built (g17/runtime/render/prepare.rs:209-224): the claim counts against
    /// the calling process, which the worker is not.
    #[test]
    fn test_sksm_render_claim_at_kick() {
        use queue::sksm_render_claim_at_kick as at_kick;
        /* No graph and no claim: the KICK claims. */
        assert!(at_kick(false, false, false));
        /* Claimed already (an earlier kept KICK), or the graph is built: nothing more. */
        assert!(!at_kick(false, false, true));
        assert!(!at_kick(false, true, true));
        assert!(!at_kick(false, true, false));
        /* Classic renders take a VM's render pair instead. */
        assert!(!at_kick(true, false, false));
    }

    /// A write-combined firmware object takes no cache maintenance, as stock cleans only its
    /// cacheable `FwCoherent` objects (`FwObject::stored`, g16/object.rs:178-184); a write-back one
    /// is still cleaned, within its bounds.
    #[test]
    fn test_wc_fw_obj_no_clean() {
        let mut buf = [0u8; 256];
        let p = buf.as_mut_ptr();
        let wb = fw::FwObj::kunit_view(p, 256, false);
        let wc = fw::FwObj::kunit_view(p, 256, true);
        assert!(wb.kunit_cleans(0, 256));
        assert!(wb.kunit_cleans(64, 64));
        assert!(!wb.kunit_cleans(200, 64));
        assert!(!wb.kunit_cleans(0, 0));
        assert!(!wc.kunit_cleans(0, 256));
        assert!(!wc.kunit_cleans(64, 64));
        /* Both are safe to call: the write-back view cleans the buffer, the WC one nothing. */
        wb.clean_all();
        wb.clean_range_nodsb(0, 64);
        wc.clean_all();
        wc.clean_range(0, 64);
    }

    /// M5 compute kicks' QueueConfigs go to an object firmware reads through a cached leaf, one
    /// that differs from the uncached records' only in its cache attribute (as stock's
    /// `set_fw_cached_prefix` checks), while the notifications, the install's configuration and
    /// every tick firmware writes stay uncached. G17P keeps its configurations in `records`.
    #[test]
    fn test_m5_comp_cfg_records_fw_cached() {
        use queue::{sksm_comp_cfg_at as at, CompCfgAt};
        const ATTR_SHIFT: u32 = 2;
        const ATTR_MASK: u64 = 7;
        const CACHED: u64 = 0;
        const UNCACHED: u64 = 2;
        let attr = |pte: u64| (pte >> ATTR_SHIFT) & ATTR_MASK;
        let cfg = fw::FW_OBJ_WC_FW_CACHED_PTE;
        let records = fw::fw_obj_wc_pte(false);
        let ticks = fw::fw_obj_wc_pte(true);
        assert_eq!(cfg, uat::PTE_FW_CACHED_RW);
        assert_eq!(records, uat::PTE_FW_SHARED_RW);
        assert_eq!(ticks, uat::PTE_GPU_FW_SHARED_RW);
        assert_eq!(attr(cfg), CACHED);
        assert_eq!(attr(records), UNCACHED);
        assert_eq!(attr(ticks), UNCACHED);
        /* Same access, AF, UXN, GPU access and global bit: only the cache attribute changes. */
        assert_eq!(cfg ^ records, (CACHED ^ UNCACHED) << ATTR_SHIFT);
        /* M5: every slot's configuration is in the cached object, 4 KiB apart. */
        for slot in 0..64 {
            assert_eq!(at(true, slot), CompCfgAt::Cached(slot * 0x1000));
            /* G17P unchanged: the start of its 8 KiB slot in the uncached records. */
            assert_eq!(at(false, slot), CompCfgAt::Records(slot * 0x2000));
        }
        /* All compute graph slots fit within the Descriptor retention budget. */
        let mut pool = fw::FwPoolInner::default();
        for _ in 0..fw::SKSM_COMP_GRAPH_SLOTS {
            assert!(pool.reserve_cached(CachedFamily::Descriptor, queue::SKSM_COMP_CFG_BYTES));
        }
        assert_eq!(
            pool.cached.desc_bytes,
            fw::SKSM_COMP_GRAPH_SLOTS * queue::SKSM_COMP_CFG_BYTES
        );
        assert!(pool.cached.desc_bytes <= fw::FW_CACHED_DESC_MAX_BYTES);
    }

    /// The M5 configuration object holds every record slot's QueueConfig whole, aligned and
    /// apart from its neighbours', in whole pages; in the uncached records a G17P configuration
    /// stays apart from the predecessor, the announcement and the ticks of its slot.
    #[test]
    fn test_m5_comp_cfg_records_layout() {
        use queue::{
            sksm_comp_cfg_at as at, CompCfgAt, SKSM_COMP_ANN_OFF, SKSM_COMP_CFG_BYTES,
            SKSM_COMP_CFG_STRIDE, SKSM_COMP_PRED_OFF, SKSM_QUEUE_CONFIG_BYTES,
        };
        assert_eq!(SKSM_QUEUE_CONFIG_BYTES, 0xc0);
        assert_eq!(SKSM_COMP_CFG_STRIDE, 0x1000);
        assert_eq!(SKSM_COMP_CFG_BYTES, 64 * 0x1000);
        assert_eq!(SKSM_COMP_CFG_BYTES % chip::PAGE_SIZE, 0);
        assert_eq!(SKSM_COMP_PRED_OFF, 0x400);
        assert_eq!(SKSM_COMP_ANN_OFF, 0x800);
        let mut end = 0usize;
        for slot in 0..64 {
            let off = ok!(match at(true, slot) {
                CompCfgAt::Cached(off) => Some(off),
                CompCfgAt::Records(_) => None,
            });
            /* Aligned for the encoder's 64-bit fields and to a cache line of its own. */
            assert_eq!(off % 0x100, 0);
            assert!(off >= end);
            end = off + SKSM_QUEUE_CONFIG_BYTES;
            assert!(end <= (slot + 1) * SKSM_COMP_CFG_STRIDE);
            assert!(end <= SKSM_COMP_CFG_BYTES);
            let rec = ok!(match at(false, slot) {
                CompCfgAt::Records(rec) => Some(rec),
                CompCfgAt::Cached(_) => None,
            });
            /* G17P: configuration, predecessor, announcement and ticks of the slot are apart. */
            let regions = [
                (rec, SKSM_QUEUE_CONFIG_BYTES),
                (rec + SKSM_COMP_PRED_OFF, 0x40),
                (rec + SKSM_COMP_ANN_OFF, 0x40),
                (rec + 0x1000, 0x10),
            ];
            for (i, &(a, alen)) in regions.iter().enumerate() {
                assert!(a + alen <= (slot + 1) * 0x2000);
                for &(b, blen) in &regions[i + 1..] {
                    assert!(a + alen <= b || b + blen <= a);
                }
            }
        }
        /* Past the last slot: nothing. */
        let last = ok!(match at(true, 63) {
            CompCfgAt::Cached(last) => Some(last),
            CompCfgAt::Records(_) => None,
        });
        assert_eq!(last + SKSM_COMP_CFG_STRIDE, SKSM_COMP_CFG_BYTES);
    }

    /// A graph's retained charge counts its configuration object on M5, exactly, and nothing
    /// more on G17P, whose 128 KiB high context is its only extra object, as before.
    #[test]
    fn test_retained_bytes_counts_cfg_records() {
        use queue::{retained_bytes, SKSM_COMP_CFG_BYTES};
        let objs = [0x20000usize, 0x100000, 0xc000, 0x4000, 0x80000];
        let base: u64 = objs.iter().map(|&s| s as u64).sum();
        /* M5: no high context, the configuration object. */
        assert_eq!(
            retained_bytes(
                objs.iter().copied(),
                [None, Some(SKSM_COMP_CFG_BYTES)].into_iter()
            ),
            base + 0x40000
        );
        /* G17P: the high context, no configuration object. */
        assert_eq!(
            retained_bytes(objs.iter().copied(), [Some(0x20000), None].into_iter()),
            base + 0x20000
        );
        /* Render: no extra object. */
        assert_eq!(retained_bytes(objs.iter().copied(), core::iter::empty()), base);
    }

    /// A queue's deferred publication runs on a kthread worker of its own at the lowest real-time
    /// priority, bound to no CPU, as stock's submission worker (`asahi_g17_rt_sub_create`,
    /// g17/rt_events.c:310-333: `kthread_create_worker(0, ...)`, `sched_set_fifo_low`), not on a
    /// nice -20 kworker of a high-priority workqueue, which woke on the submitting CPU and
    /// preempted the submitter while it built a graph.
    #[test]
    fn test_backlog_worker_rt_unbound() {
        const SCHED_FIFO: i32 = 1;
        let r = shim::backlog_selftest();
        assert!(r.is_ok());
        let Ok((cpus, policy, prio, online)) = r else {
            return;
        };
        /* Bound to no CPU: every online one allowed. */
        assert_eq!(cpus, online);
        assert!(cpus >= 1);
        /* Real-time, at the lowest priority (`sched_set_fifo_low`). */
        assert_eq!(policy, SCHED_FIFO);
        assert_eq!(prio, 1);
    }

    /// Capacity-derived `uclamp_min` steering for blocking syncobj waiters and backlog workers:
    /// preserves 512 on symmetric CPUs and systems whose non-top cores already sit below 512,
    /// while exceeding higher non-top capacities (such as M5 Max's 794-capacity M-cores) with
    /// thermal headroom below top capacity (1024).
    #[test]
    fn test_top_cpu_util_min() {
        use fw::{backlog_cpu_util_min, top_cpu_util_min, WAIT_UTIL_MIN_BASE, WAIT_UTIL_MIN_CAP};
        /* Symmetric or degenerate capacity tables fall back to 512, with no backlog override. */
        assert_eq!(top_cpu_util_min(0, 1024), WAIT_UTIL_MIN_BASE);
        assert_eq!(top_cpu_util_min(0, 0), WAIT_UTIL_MIN_BASE);
        assert_eq!(top_cpu_util_min(1024, 1024), WAIT_UTIL_MIN_BASE);
        assert_eq!(backlog_cpu_util_min(0, 1024), 0);
        assert_eq!(backlog_cpu_util_min(1024, 1024), 0);

        /* Non-top capacities below 512 (e.g. E-cores at 456 or 510 vs 1024) keep 512. */
        assert_eq!(top_cpu_util_min(456, 1024), 512);
        assert_eq!(top_cpu_util_min(510, 1024), 512);
        assert_eq!(backlog_cpu_util_min(456, 1024), 512);

        /* M5 Max (M-cores 794 vs P/Super-cores 1024): strictly above 794, capped at 896 < 1024. */
        let m5 = top_cpu_util_min(794, 1024);
        assert_eq!(m5, WAIT_UTIL_MIN_CAP);
        assert!(m5 > 794 && m5 < 1024);
        assert_eq!(backlog_cpu_util_min(794, 1024), WAIT_UTIL_MIN_CAP);

        /* Intermediate and high non-top capacities always stay strictly above non-top and <= top. */
        assert_eq!(top_cpu_util_min(512, 1024), 768);
        assert_eq!(top_cpu_util_min(600, 1024), 812);
        assert_eq!(top_cpu_util_min(920, 1024), 921);
        assert_eq!(top_cpu_util_min(1023, 1024), 1024);
        assert_eq!(top_cpu_util_min(300, 500), 301);

        /* Live host/KUnit capacity lookup produces valid bounds and a legal uclamp value. */
        let (non_top, top) = shim::cpu_capacity_bounds();
        assert!(top <= 1024);
        assert!(non_top <= top);
        let live = top_cpu_util_min(non_top, top);
        assert!((WAIT_UTIL_MIN_BASE..=1024).contains(&live));
        if non_top > 0 && non_top < top {
            assert!(live > non_top);
        }
    }

    /// When a backlog dependency fence signals before `arm()` attaches its callback, the worker
    /// retries publication once immediately in the same turn and falls back to `kick()` once that
    /// one-shot budget is spent; timed retries (`Retry`/`Later`) always yield via `kick()`.
    #[test]
    fn test_backlog_signal_during_arm_retry() {
        use queue::{backlog_arm_action, BacklogArmAction};
        /* Armed wait: sleep until the callback fires. */
        assert_eq!(backlog_arm_action(true, true, false, 1), BacklogArmAction::Done);
        assert_eq!(backlog_arm_action(true, true, false, 0), BacklogArmAction::Done);
        /* Signalled during arm with budget: immediate in-worker retry. */
        assert_eq!(
            backlog_arm_action(true, false, false, 1),
            BacklogArmAction::RetryNow
        );
        /* Signalled during arm after budget spent: yield via normal kick fallback. */
        assert_eq!(backlog_arm_action(true, false, false, 0), BacklogArmAction::Kick);
        /* Non-wait timed retry (`Next::Retry` / `Next::Later`): always kick. */
        assert_eq!(backlog_arm_action(false, false, true, 1), BacklogArmAction::Kick);
        /* Idle / Done: finish turn cleanly. */
        assert_eq!(backlog_arm_action(false, false, false, 1), BacklogArmAction::Done);
    }

    /// GPU memory is admitted with stock's limits for user VMs without idle reclaim (memacct.rs
    /// `Ledger::admit`): a user object, a GEM object or a userptr, stays within half of RAM per
    /// client and 67% per device, counting user objects only, and a refusal takes nothing. Kernel
    /// objects are counted but never refused, and stay out of the user objects' check. Every
    /// release gives its bytes back, also after the creating file went (an exported BO its importer
    /// frees), and an import counts nothing.
    #[test]
    fn test_mem_ledger_unreclaimable() {
        use kernel::sync::Arc;
        let page = 1u64 << 14;
        /* Stock's shares of RAM. */
        assert_eq!(
            gem::pct_of(16 << 30, gem::CLIENT_UNRECLAIMABLE_PCT),
            8 << 30
        );
        assert_eq!(gem::pct_of(199, gem::CLIENT_UNRECLAIMABLE_PCT), 99);
        assert_eq!(gem::pct_of(100 * page, gem::UNRECLAIMABLE_PCT), 67 * page);
        let ledger = ok!(Arc::new(gem::Ledger::new(67 * page, 50 * page), GFP_KERNEL));
        let a = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));
        let b = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));

        /* A client stops at its half: one page more is refused, and nothing is taken. */
        let a1 = ok!(gem::MemReservation::user(&ledger, 50 * page, &a));
        assert_eq!(
            gem::MemReservation::user(&ledger, page, &a).err(),
            Some(ENOMEM)
        );
        assert_eq!(
            (a.unreclaimable(), ledger.totals()),
            (50 * page, (50 * page, 0))
        );
        assert_eq!(a.bytes(), (50 * page, 0));
        /* The device stops at 67% across clients. */
        let b1 = ok!(gem::MemReservation::user(&ledger, 17 * page, &b));
        assert_eq!(
            gem::MemReservation::user(&ledger, page, &b).err(),
            Some(ENOMEM)
        );
        assert_eq!(b.unreclaimable(), 17 * page);
        drop(b1);

        /* Kernel objects are never refused, even past the device's limit, and user objects still
         * get their whole share beside them. */
        let k = gem::MemReservation::kernel(&ledger, 80 * page);
        assert_eq!(ledger.totals(), (50 * page, 80 * page));
        assert_eq!(ledger.device_used(), 130 * page);
        let b2 = ok!(gem::MemReservation::user(&ledger, 17 * page, &b));
        assert_eq!(ledger.totals(), (67 * page, 80 * page));
        assert_eq!(b.unreclaimable(), 17 * page);
        let k2 = gem::MemReservation::kernel(&ledger, page);
        assert_eq!(
            gem::MemReservation::user(&ledger, page, &b).err(),
            Some(ENOMEM)
        );

        /* Every release gives its bytes back: the creating file can go first (an exported BO
         * its importer frees later), and an import counts nothing. */
        drop(b);
        let imported = gem::MemReservation::none();
        drop(b2);
        drop(imported);
        drop(k);
        drop(k2);
        assert_eq!(ledger.totals(), (50 * page, 0));
        drop(a1);
        assert_eq!(ledger.totals(), (0, 0));
        assert_eq!((a.unreclaimable(), a.bytes()), (0, (0, 0)));
    }

    /// Classic: a free shared slot goes first to the waiting queue of another VM at the highest
    /// class, as stock's G16 engine serves the pending command of the highest queue priority
    /// (g16/engine.rs:860-883); a waiter counts while its fence is unsignalled, and for a grace
    /// after, so one whose kick ended cannot hold the slot back.
    #[test]
    fn test_classic_priority_order() {
        use fw::{
            classic_outranked as outranked, classic_waiter_live as live,
            CLASSIC_WAITER_GRACE_NS as GRACE,
        };
        /* MEDIUM (2) of VM 1 yields to HIGH (1) of VM 2, not to its own VM or an equal or lower
         * class. */
        assert!(outranked(1, 2, [(2, 1)]));
        assert!(!outranked(1, 2, [(1, 1)]));
        assert!(!outranked(1, 2, [(2, 2)]));
        assert!(!outranked(1, 2, [(2, 3)]));
        assert!(!outranked(1, 1, [(2, 1), (3, 2)]));
        assert!(outranked(1, 3, [(2, 3), (3, 2)]));
        assert!(!outranked(1, 2, core::iter::empty::<(u32, u8)>()));
        /* A waiter on an unsignalled fence counts however long; else for the grace only. */
        assert!(live(Some(false), 0, 10 * GRACE));
        assert!(live(None, 100, 100 + GRACE - 1));
        assert!(!live(None, 100, 100 + GRACE));
        assert!(live(Some(true), 100, 100));
        assert!(!live(Some(true), 100, 100 + GRACE));
    }

    /// An M5 graph's install is published, then the command waits for firmware to consume it
    /// without holding anything: a KICK keeps it for the backlog worker and never waits, and the
    /// worker tries again at the next event pass with the queue's lock released, as stock returns
    /// EAGAIN from `install_m5` and retries its publication (g17/queue/compute.rs:3819-3830,
    /// 3871-3872), instead of sleeping on it in 1 ms steps under the lock.
    #[test]
    fn test_m5_install_never_waits_in_kick() {
        use queue::{consume_wait as wait, ConsumeWait as W};
        const B: u64 = 1_000_000;
        /* Consumed: the command goes on, from a KICK or the worker. */
        assert_eq!(wait(true, true, 0, B), W::Proceed);
        assert_eq!(wait(true, false, 0, B), W::Proceed);
        assert_eq!(wait(true, false, B, B), W::Proceed);
        /* A KICK keeps it for the worker, however long the install has been pending. */
        assert_eq!(wait(false, true, 0, B), W::KeepForWorker);
        assert_eq!(wait(false, true, B, B), W::KeepForWorker);
        assert_eq!(wait(false, true, u64::MAX, B), W::KeepForWorker);
        /* The worker tries again until the bound, counted from the publish. */
        assert_eq!(wait(false, false, 0, B), W::RetryLater);
        assert_eq!(wait(false, false, B - 1, B), W::RetryLater);
        assert_eq!(wait(false, false, B, B), W::TimedOut);
        assert_eq!(wait(false, false, u64::MAX, B), W::TimedOut);
    }

    /// A pending M5 install is tried again at the next firmware event pass, as stock's publication
    /// waits on its `progress` domain, which each event pass notifies (g17/runtime.rs:5038-5063,
    /// 5427-5449; g17/runtime/events.rs:725-735): nothing runs while firmware is quiet, the
    /// backlog worker runs as soon as a pass does, a pass the EAGAIN asks for ends the wait as
    /// stock's `queue_events` does (g17/runtime.rs:5061), and one admission slice is the fallback
    /// (g17/preparation.rs:110-115).
    #[test]
    fn test_m5_install_retry_on_event_pass() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use kernel::dma_fence::RawDmaFence;
        use kernel::time::{delay::fsleep, Delta};
        use queue::{install_slice_ns as slice, ADMISSION_SLICE_NS as S};

        /* The fallback: one slice, or what is left of the install's bound when that is less. */
        assert_eq!(slice(0, 10 * S), S);
        assert_eq!(slice(10 * S - 3, 10 * S), 3);
        assert_eq!(slice(0, S / 2), S / 2);

        /// Counts the backlog's runs.
        ///
        /// # Safety
        ///
        /// `ctx` is the test's `AtomicU32`, which outlives the backlog that calls this.
        unsafe extern "C" fn ran(ctx: *mut core::ffi::c_void) {
            // SAFETY: `ctx` is the test's counter, which outlives the backlog.
            unsafe { &*ctx.cast::<AtomicU32>() }.fetch_add(1, Ordering::AcqRel);
        }
        let runs = AtomicU32::new(0);
        let p = shim::Progress::new();
        assert!(p.is_ok());
        let Ok(p) = p else { return };
        let ctx = (&raw const runs).cast_mut().cast::<core::ffi::c_void>();
        let b = shim::Backlog::new(ran, ctx);
        assert!(b.is_some());
        let Some(b) = b else { return };
        const LONG: u64 = 1_000_000_000_000;

        /* A pass since the sample: no fence, the caller checks again at once. */
        let seen = p.observe();
        p.notify();
        assert!(matches!(p.wait(seen, LONG), Ok(None)));

        /* Firmware quiet: the worker waits for the next pass, and nothing runs. */
        let seen = p.observe();
        let f = p.wait(seen, LONG);
        assert!(matches!(f, Ok(Some(_))));
        let Ok(Some(f)) = f else { return };
        assert!(b.arm(0, &f));
        fsleep(Delta::from_millis(5));
        assert_eq!(runs.load(Ordering::Acquire), 0);
        assert!(!shim::fence_is_signaled(f.raw()));
        /* A second waiter of the same pass shares its fence. */
        let g = p.wait(seen, LONG);
        assert!(matches!(&g, Ok(Some(g)) if g.raw() == f.raw()));

        /* The next pass wakes it at once. */
        p.notify();
        assert!(shim::fence_is_signaled(f.raw()));
        let mut waited = 0;
        while runs.load(Ordering::Acquire) == 0 && waited < 1000 {
            fsleep(Delta::from_millis(1));
            waited += 1;
        }
        assert_eq!(runs.load(Ordering::Acquire), 1);

        /* Firmware consumes an install without an event: the pass the EAGAIN asked for, run on a
         * work item as `Firmware::request_event_pass` runs it, ends the wait, not the slice. */
        /// Runs one event pass's notification.
        ///
        /// # Safety
        ///
        /// `ctx` is the test's `shim::Progress`, which outlives the work item.
        unsafe extern "C" fn pass(ctx: *mut core::ffi::c_void) {
            // SAFETY: `ctx` is the test's progress object, which outlives the work item.
            unsafe { &*ctx.cast::<shim::Progress>() }.notify();
        }
        let pw = shim::work_alloc(pass, (&raw const p).cast_mut().cast::<core::ffi::c_void>());
        assert!(!pw.is_null());
        if pw.is_null() {
            return;
        }
        let seen = p.observe();
        let k = p.wait(seen, LONG);
        assert!(matches!(k, Ok(Some(_))));
        if let Ok(Some(k)) = k {
            assert!(b.arm(0, &k));
            assert!(shim::work_queue(pw));
            assert!(shim::fence_wait(k.raw(), 1000).is_ok());
            let mut waited = 0;
            while runs.load(Ordering::Acquire) == 1 && waited < 1000 {
                fsleep(Delta::from_millis(1));
                waited += 1;
            }
            assert_eq!(runs.load(Ordering::Acquire), 2);
        }
        shim::work_disable(pw);
        shim::work_destroy(pw);

        /* No pass at all: the slice ends the wait. */
        let seen = p.observe();
        let h = p.wait(seen, 1_000_000);
        assert!(matches!(h, Ok(Some(_))));
        let Ok(Some(h)) = h else { return };
        assert!(shim::fence_wait(h.raw(), 1000).is_ok());
    }

    /// Classic: a render pair is leased on the backlog worker, which takes a zeroed pair or the
    /// VM's own first and only maps it, else makes, zeroes and maps one, so a KICK never zeroes
    /// or allocates a pair (beyond stock's G16, which builds the arena in its submit,
    /// g16/resources.rs:2676-2684). The worker never leases another VM's data unzeroed.
    #[test]
    fn test_classic_lease_on_worker() {
        use fw::{
            classic_pair_pick as pick, classic_pair_ready as ready, pair_lease, PairLease::*,
        };
        use vm::classic_ready_inline as inline;
        const UID: u64 = 7;
        /* What a lease takes first, with nothing to zero: a zeroed pair or the VM's own. */
        assert_eq!(ready(&[Owned(0)], UID), Some(0));
        assert_eq!(ready(&[Owned(UID)], UID), Some(0));
        assert_eq!(ready(&[New], UID), None);
        assert_eq!(ready(&[Owned(3)], UID), None);
        assert_eq!(ready(&[Taken, New, Owned(3)], UID), None);
        assert_eq!(ready(&[New, Owned(3), Owned(0)], UID), Some(2));
        /* A pipe without a pool is a new pair, not a zeroed one. */
        assert_eq!(pair_lease(None), New);
        assert_eq!(pair_lease(Some(0)), Owned(0));
        assert_eq!(pair_lease(Some(3)), Owned(3));
        /* The worker takes what a KICK leaves, and zeroes another VM's data first. */
        assert_eq!(pick(&[New, Owned(3)], UID), Some((0, false)));
        assert_eq!(pick(&[Owned(3), New], UID), Some((0, true)));
        assert_eq!(pick(&[Taken, Taken], UID), None);
        /* A pair the VM holds: a KICK renders on it only once its pool is made and mapped here;
         * the worker maps it, zeroed or the VM's own. */
        assert!(inline(true, true, false));
        assert!(!inline(true, false, false));
        assert!(!inline(false, false, false));
    }

    /// Classic: a backlog worker prepares a VM's render pair (lease, pool, idle wait, zeroing)
    /// without the pair's lock, marked preparing, so a second queue's KICK on that VM takes the
    /// lock at once and keeps its render for the worker instead of waiting for the preparation
    /// (`Vm::ensure_classic_render_ready`). A failed preparation puts the pair back and clears the
    /// mark; with nothing to prepare the worker only maps, under the lock.
    #[test]
    fn test_classic_kick_during_preparation() {
        use core::sync::atomic::{AtomicBool, Ordering};
        use vm::{kick_lease, prepare_unlocked};
        let m = KBox::pin_init(kernel::new_mutex!(None::<u32>), GFP_KERNEL);
        assert!(m.is_ok());
        let Ok(m) = m else { return };
        let preparing = AtomicBool::new(false);

        /* Nothing leased: a KICK looks under the lock and finds no pair. */
        assert_eq!(kick_lease(&m, &preparing, |s| s.is_some()), Some(false));

        /* A worker prepares: meanwhile the lock is free, and a second queue's KICK keeps its
         * render instead of waiting. */
        let mut free = false;
        let mut kick = Some(true);
        let r = prepare_unlocked(
            &m,
            &preparing,
            |s| s.is_none(),
            |taken| {
                free = m.try_lock().is_some();
                kick = kick_lease(&m, &preparing, |s| s.is_some());
                (Some(taken.map_or(1, |t| t + 1)), Ok(()))
            },
            |s| if s.is_some() { Ok(()) } else { Err(ENODEV) },
        );
        assert!(free);
        assert_eq!(kick, None);
        assert_eq!(r, Ok(()));
        assert!(!preparing.load(Ordering::Acquire));
        /* Prepared: a KICK uses the pair inline. */
        assert_eq!(kick_lease(&m, &preparing, |s| *s), Some(Some(1)));

        /* Nothing to prepare: the worker only finishes, under the lock, and marks nothing. */
        let mut prepared = false;
        let mut marked = true;
        let r = prepare_unlocked(
            &m,
            &preparing,
            |s| s.is_none(),
            |t| {
                prepared = true;
                (t, Ok(()))
            },
            |_| {
                marked = preparing.load(Ordering::Acquire);
                Ok(())
            },
        );
        assert!(!prepared);
        assert!(!marked);
        assert_eq!(r, Ok(()));

        /* A failed preparation puts the pair back and clears the mark: the next try goes on
         * from it. */
        *m.lock() = None;
        let r = prepare_unlocked(
            &m,
            &preparing,
            |s| s.is_none(),
            |_| (Some(5), Err(ENOMEM)),
            |_| Ok(()),
        );
        assert_eq!(r, Err(ENOMEM));
        assert!(!preparing.load(Ordering::Acquire));
        assert_eq!(*m.lock(), Some(5));
    }

    /// Classic: after a GPU recovery a pair's pass buffers (TPC and scenes) are zeroed once before
    /// its next render, by the backlog worker: a KICK keeps that render for it instead of zeroing
    /// them itself, and renders inline again once they are zeroed or a render of the new
    /// generation was published (`Vm::ensure_classic_render_ready`).
    #[test]
    fn test_classic_recovery_scrub_on_worker() {
        use vm::{classic_ready_inline as inline, classic_recovery_scrub as pending};
        /* No recovery since the pair's last render: nothing to zero, the KICK renders. */
        assert!(!pending(3, 3, 3));
        assert!(inline(true, true, pending(3, 3, 3)));
        /* A recovery since: the KICK keeps the render, the worker zeroes. */
        assert!(pending(3, 3, 4));
        assert!(!inline(true, true, pending(3, 3, 4)));
        assert!(!inline(true, false, pending(3, 3, 4)));
        /* Zeroed for this generation: the KICK renders again. */
        assert!(!pending(3, 4, 4));
        assert!(inline(true, true, pending(3, 4, 4)));
        /* A render published in this generation needs none either. */
        assert!(!pending(4, 3, 4));
        /* Another recovery after the zeroing: zero again. */
        assert!(pending(3, 4, 5));
    }

    /// SKSM: a command whose descriptor or record slot firmware has not consumed yet is kept for
    /// the backlog worker instead of polling in the KICK, as stock's publication returns EAGAIN
    /// from `item_capacity` and waits for an event pass (g17/queue/compute.rs:3261-3270,
    /// g17/runtime.rs:5038-5063); the worker waits about half a second, as the KICK's poll did.
    #[test]
    fn test_sksm_slot_reuse_on_worker() {
        use queue::{
            consume_wait as wait, sksm_item_consumed as consumed, ConsumeWait as W,
            SLOT_REUSE_LIMIT_NS as B,
        };
        /* Produced up to 10, firmware done up to 6: an item ending at 5 is consumed, 8 not. */
        assert!(consumed(10, 6, 5));
        assert!(!consumed(10, 6, 8));
        /* Consumed: the command goes on, from a KICK or the worker. */
        assert_eq!(wait(consumed(10, 6, 5), true, 0, B), W::Proceed);
        assert_eq!(wait(consumed(10, 6, 5), false, B, B), W::Proceed);
        /* Not yet: a KICK keeps it however long it has waited; the worker tries again until
         * the bound, then times out as the poll did. */
        assert_eq!(wait(consumed(10, 6, 8), true, 0, B), W::KeepForWorker);
        assert_eq!(wait(consumed(10, 6, 8), true, 2 * B, B), W::KeepForWorker);
        assert_eq!(wait(consumed(10, 6, 8), false, B - 1, B), W::RetryLater);
        assert_eq!(wait(consumed(10, 6, 8), false, B, B), W::TimedOut);
        assert_eq!(B, 500_000_000);
    }

    /// A kept command waits first for what it was kept behind (another VM's Classic work, a
    /// firmware event pass), whose error is not its own, as stock's G16 engine keeps a command
    /// behind another VM's work pending without failing it (g16/engine.rs:3-13); an input that
    /// ended with an error still cancels it, as stock cancels a job whose input failed
    /// (g16/queue.rs:33-35).
    #[test]
    fn test_kept_gate_error_is_not_the_commands() {
        use kernel::dma_fence::RawDmaFence;
        use queue::next_wait;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(6, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (pending, _) = ok!(slot.push(true));
        let failed_gate = ok!(shim::OutFence::new()).arm(&[core::ptr::null_mut()], Some(EIO));
        let failed_input = ok!(shim::OutFence::new()).arm(&[core::ptr::null_mut()], Some(EIO));
        assert!(shim::fence_is_signaled(failed_gate.raw()));

        /* A pending gate is waited for first. */
        let mut gate = Some(pending.clone());
        let mut waits = KVec::new();
        let mut failed = false;
        let next = next_wait(&mut gate, &mut waits, &mut failed);
        assert_eq!(next.map(|f| f.raw()), Some(pending.raw()));
        assert!(!failed);
        /* A gate that ended with an error: dropped, the command not failed. */
        gate = Some(failed_gate);
        assert!(next_wait(&mut gate, &mut waits, &mut failed).is_none());
        assert!(gate.is_none());
        assert!(!failed);
        /* An input that ended with an error cancels the command. */
        assert!(waits.push(failed_input, GFP_KERNEL).is_ok());
        assert!(next_wait(&mut gate, &mut waits, &mut failed).is_none());
        assert!(waits.is_empty());
        assert!(failed);
        slot.abort_all(ECANCELED);
    }

    /// A queue keeps every kick its KICKs keep, oldest first, however many: stock's scheduler
    /// takes every job a submit brings and only its publication waits, for a credit
    /// (g17/job.rs:940-990), so no KICK waits for room. Past the 64 kicks a KICK used to wait
    /// behind, every one is still taken; the oldest goes and comes back without moving the rest;
    /// the room the taken ones left goes, in order; and a drained queue starts empty again.
    #[test]
    fn test_kept_kicks_unbounded() {
        use crate::queue::Fifo;
        let mut f: Fifo<u32> = Fifo::new();
        assert!(f.is_empty());
        assert!(f.pop_front().is_none());
        for i in 0..1000u32 {
            ok!(f.reserve());
            assert!(f.push_back(i).is_ok());
        }
        for i in 0..500u32 {
            assert_eq!(f.pop_front(), Some(i));
        }
        /* Back as the oldest, into the slot the last take left: no room needed. */
        f.put_back(499);
        assert_eq!(f.first().copied(), Some(499));
        if let Some(v) = f.first_mut() {
            *v = 498;
        }
        assert_eq!(f.pop_front(), Some(498));
        /* More behind them: the taken ones' room goes, and the order stays. */
        for i in 1000..1600u32 {
            ok!(f.reserve());
            assert!(f.push_back(i).is_ok());
        }
        for i in 500..1600u32 {
            assert_eq!(f.pop_front(), Some(i));
        }
        assert!(f.is_empty());
        /* Drained: a new oldest needs room again, and goes in. */
        ok!(f.reserve());
        assert!(f.push_front(7).is_ok());
        ok!(f.reserve());
        assert!(f.push_back(8).is_ok());
        let mut all = [0u32; 2];
        for (slot, v) in all.iter_mut().zip(f.take_all()) {
            *slot = v;
        }
        assert_eq!(all, [7, 8]);
        assert!(f.is_empty());
    }

    /// A publication that takes a queue's last kept kick and cannot publish it yet (its pass slot
    /// busy, a WorkNode or ring room to wait for) puts it back however long the backlog was:
    /// draining a store grown past 64 kicks frees nothing the put-back needs, so the kick keeps
    /// its place ahead of every later one and is never failed in the requeue (it was, with
    /// ENOMEM, its render never run while its out-fence signalled). Only an idle queue, which
    /// took nothing, frees the store; a stock scheduler never drops a job it could not publish.
    #[test]
    fn test_requeue_after_drain_keeps_kick() {
        use crate::queue::Fifo;
        let mut f: Fifo<u32> = Fifo::new();
        /* Depth 16 on Classic: 8 renders in flight, 8 kept, churned well past 64 kicks. */
        let mut next = 0u32;
        for _ in 0..8 {
            ok!(f.reserve());
            assert!(f.push_back(next).is_ok());
            next += 1;
        }
        for i in 0..200u32 {
            /* The worker: room before the take, the take, the publication. */
            ok!(f.reserve());
            assert_eq!(f.pop_front(), Some(i));
            /* The next KICK keeps one more behind them. */
            ok!(f.reserve());
            assert!(f.push_back(next).is_ok());
            next += 1;
        }
        /* The KICKs stop. The worker publishes all but the last... */
        for i in 200..207u32 {
            ok!(f.reserve());
            assert_eq!(f.pop_front(), Some(i));
        }
        /* ...takes the last, which drains the store, finds it cannot publish it yet, and puts
         * it back. */
        ok!(f.reserve());
        assert_eq!(f.pop_front(), Some(207));
        assert!(f.is_empty());
        f.put_back(207);
        assert!(!f.is_empty());
        assert_eq!(f.first().copied(), Some(207));
        /* A KICK keeps one more meanwhile: it comes after the kick put back. */
        ok!(f.reserve());
        assert!(f.push_back(208).is_ok());
        ok!(f.reserve());
        assert_eq!(f.pop_front(), Some(207));
        ok!(f.reserve());
        assert_eq!(f.pop_front(), Some(208));
        assert!(f.is_empty());
        /* Idle, nothing taken: the grown store goes, and kicks are kept again. */
        f.trim();
        assert!(f.is_empty());
        assert!(f.pop_front().is_none());
        ok!(f.reserve());
        assert!(f.push_back(209).is_ok());
        /* The only kick of a trimmed store, taken and put back. */
        ok!(f.reserve());
        assert_eq!(f.pop_front(), Some(209));
        f.put_back(209);
        assert_eq!(f.first().copied(), Some(209));
        assert_eq!(f.pop_front(), Some(209));
        assert!(f.is_empty());
        /* trim keeps what is kept. */
        ok!(f.reserve());
        assert!(f.push_back(210).is_ok());
        f.trim();
        assert_eq!(f.pop_front(), Some(210));
    }

    /// A kick that waits for another queue's kick the backlog keeps unpublished (as it keeps one
    /// past the VM's WorkNodes) waits only for that kick's publication, holding nothing, then in
    /// firmware, as stock's publication waits for a source's ready fence (`ready_fences`,
    /// g17/runtime/backend.rs:395-410): never on the host for its completion. It is published
    /// only after the producer is; a producer cancelled before its publication fails it, as an
    /// input that failed does.
    #[test]
    fn test_kept_producer_is_waited_for_in_firmware() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{next_wait, publication_waits, settle_inputs, FwWaits};
        const VM: u32 = 3;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(6, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (child, _) = ok!(slot.push(true));
        let src = fence::FwSource {
            qid: 6,
            ts: 0x41,
            render: false,
            vm: VM,
            gen: 0,
            has_host_ts: false,
        };
        fence::export_source(&child, src);
        /* The producer's KICK is kept: its outputs get an output fence not resolved yet. */
        let kept = ok!(shim::OutFence::new()).defer();
        shim::out_keep(&kept, VM, 0x1000, 1);
        assert!(shim::out_published(&kept, VM + 1).is_none());
        /* No kick to wait for in firmware yet: the consumer waits for its publication. */
        let mut fw = FwWaits::new();
        assert!(!fw.adopt(&kept, VM, false));
        let mut waits = KVec::new();
        assert!(ok!(publication_waits(&kept, VM, false, &mut waits)));
        let published = ok!(waits.as_slice().first()).clone();
        assert!(!shim::fence_is_signaled(published.raw()));
        /* On the worker before the producer is published: it waits for that, and adopts
         * nothing. */
        let mut inputs = KVec::new();
        assert!(inputs.push(kept.clone(), GFP_KERNEL).is_ok());
        let mut failed = false;
        let mut before = KVec::new();
        ok!(settle_inputs(
            &mut inputs,
            &mut before,
            &mut failed,
            true,
            false,
            &mut fw,
            VM,
            0
        ));
        assert_eq!((before.len(), inputs.len()), (1, 1));
        assert!(!fw.untaken());
        /* The producer is published: the consumer waits for its kick in firmware, not on the
         * host. */
        shim::out_resolve(&kept, &[child.raw()], None);
        assert!(shim::fence_is_signaled(published.raw()));
        assert!(shim::out_published(&kept, VM).is_none());
        let mut after = KVec::new();
        ok!(settle_inputs(
            &mut inputs,
            &mut after,
            &mut failed,
            true,
            false,
            &mut fw,
            VM,
            0
        ));
        assert!(after.is_empty());
        assert!(fw.untaken());
        assert!(!failed);
        /* With no command left to carry it, the input is a host wait. */
        let mut fw2 = FwWaits::new();
        let mut host = KVec::new();
        ok!(settle_inputs(
            &mut inputs,
            &mut host,
            &mut failed,
            false,
            false,
            &mut fw2,
            VM,
            0
        ));
        assert_eq!((host.len(), inputs.len()), (1, 0));
        /* A producer cancelled before its publication fails the consumer. */
        let dropped = ok!(shim::OutFence::new()).defer();
        shim::out_keep(&dropped, VM, 0x1000, 2);
        let mut waits = KVec::new();
        assert!(ok!(publication_waits(&dropped, VM, false, &mut waits)));
        shim::out_resolve(&dropped, &[], Some(ECANCELED));
        let mut gate = None;
        assert!(next_wait(&mut gate, &mut waits, &mut failed).is_none());
        assert!(failed);
        slot.abort_all(ECANCELED);
    }

    /// SKSM: with every WorkNode of the VM held, a KICK keeps the command for the backlog worker
    /// instead of waiting, as stock's publication waits for a free work state, holding nothing
    /// (g17/runtime.rs:4280-4292). It waits on the holder nearest done while that is pending,
    /// else on the next event pass; the worker's bound stays `wait_ms`.
    #[test]
    fn test_sksm_wn_claim_on_worker() {
        use queue::{consume_wait as wait, wn_wait_on as on, ConsumeWait as W, WnWaitOn};
        /* What to wait on: the holder while it is pending, else the next event pass. */
        assert_eq!(on(Some(false)), WnWaitOn::Holder);
        assert_eq!(on(Some(true)), WnWaitOn::NextPass);
        assert_eq!(on(None), WnWaitOn::NextPass);
        /* None free: a KICK keeps the command; the worker waits up to the bound. */
        const B: u64 = 2_000_000_000;
        assert_eq!(wait(false, true, 0, B), W::KeepForWorker);
        assert_eq!(wait(false, true, B, B), W::KeepForWorker);
        assert_eq!(wait(false, false, B - 1, B), W::RetryLater);
        assert_eq!(wait(false, false, B, B), W::TimedOut);
    }

    /// SKSM: a command that finds its work ring full is kept for the backlog worker instead of
    /// waiting in the KICK, as stock's publication waits for work-ring room off its submit
    /// (g17/runtime.rs:5020-5034); the worker waits for event passes up to the 10 ms the KICK's
    /// 40 tries 250 us apart took, EAGAIN then.
    #[test]
    fn test_sksm_ring_room_on_worker() {
        use queue::{
            consume_wait as wait, install_slice_ns as slice, ConsumeWait as W,
            RING_ROOM_LIMIT_NS as B,
        };
        assert_eq!(B, 40 * 250_000);
        /* Full: a KICK keeps the command; the worker tries again until the bound. */
        assert_eq!(wait(false, true, 0, B), W::KeepForWorker);
        assert_eq!(wait(false, false, B - 1, B), W::RetryLater);
        assert_eq!(wait(false, false, B, B), W::TimedOut);
        /* It waits for the next event pass at most what is left of the bound. */
        assert_eq!(slice(0, B), B);
        assert_eq!(slice(B - 1_000, B), 1_000);
    }

    /// M5: a command whose compute or render pool must grow, or be made, is kept for the backlog
    /// worker, which waits for the newest kick still using the pool to retire, then for firmware
    /// to drain it, and grows it, as stock grows and makes pools on its publication worker
    /// (g17/runtime.rs:2262-2268). The drain's bound stays half a second.
    #[test]
    fn test_m5_pool_growth_on_worker() {
        use queue::{
            consume_wait as wait, pool_wait, ConsumeWait as W, PoolWait, POOL_DRAIN_LIMIT_NS as B,
        };
        /* A KICK never grows a pool, nor waits for one. */
        assert_eq!(pool_wait(true, Some(1u32)), PoolWait::KeepForWorker);
        assert_eq!(pool_wait(true, None::<u32>), PoolWait::KeepForWorker);
        /* The worker waits for the pool's newest kick to retire, then grows. */
        assert_eq!(pool_wait(false, Some(1u32)), PoolWait::Retire(1));
        assert_eq!(pool_wait(false, None::<u32>), PoolWait::Grow);
        /* Firmware's drain: waited for up to the old poll's 10 000 tries 50 us apart. */
        assert_eq!(B, 10_000 * 50_000);
        assert_eq!(wait(false, false, B - 1, B), W::RetryLater);
        assert_eq!(wait(false, false, B, B), W::TimedOut);
    }

    /// M5: an in-fence firmware was to wait for, whose kick a recovery since may have killed, is
    /// waited for by the host off the KICK: the KICK keeps the rest of itself, that fence among
    /// its inputs, for the backlog worker, as stock's publication waits for a submission's
    /// sources (g17/runtime.rs:4875-4890).
    #[test]
    fn test_m5_killed_in_fence_on_worker() {
        use queue::{fw_settle as settle, FwSettle};
        /* Signalled: dropped, whatever its generation. */
        assert_eq!(settle(true, 3, 3), FwSettle::Drop);
        assert_eq!(settle(true, 2, 3), FwSettle::Drop);
        /* Pending, of this generation: firmware waits for it. */
        assert_eq!(settle(false, 3, 3), FwSettle::Firmware);
        /* Pending, from before a recovery: the host waits, off the KICK. */
        assert_eq!(settle(false, 2, 3), FwSettle::Host);
    }

    /// SKSM: a compute command that may read queries orders after the queue's earlier work that
    /// carries host-written timestamps; while that work is pending, the KICK keeps the command
    /// for the backlog worker behind the first such fence still pending, instead of waiting, as
    /// stock's publication waits for such writers (g17/queue/mod.rs:1005-1050).
    #[test]
    fn test_ts_barrier_on_worker() {
        use kernel::dma_fence::RawDmaFence;
        use queue::first_unsignalled;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(6, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (pending, _) = ok!(slot.push(true));
        let done = ok!(shim::OutFence::new()).arm(&[core::ptr::null_mut()], None);
        assert!(shim::fence_is_signaled(done.raw()));
        /* The first still pending is waited behind; signalled ones are passed over. */
        let fences = [None, Some(done.clone()), Some(pending.clone())];
        assert_eq!(
            first_unsignalled(&fences).map(|f| f.raw()),
            Some(pending.raw())
        );
        /* All retired: nothing to wait behind, the command goes on. */
        assert!(first_unsignalled(&[None, Some(done)]).is_none());
        assert!(first_unsignalled(&[]).is_none());
        slot.abort_all(ECANCELED);
        assert!(first_unsignalled(&fences).is_none());
    }

    /// M5: the TA mesh rendering buffer a task-stage render needs is allocated at the graph's first
    /// such render on the backlog worker, as stock allocates it at publication
    /// (g17/queue/render/memory.rs:752-768): a KICK keeps that render for the worker; once the
    /// buffer is there a KICK renders inline.
    #[test]
    fn test_m5_mesh_storage_on_worker() {
        use queue::prepare_on_worker as kept;
        /* Not allocated yet: a KICK keeps the render, the worker allocates. */
        assert!(kept(false, true));
        assert!(!kept(false, false));
        /* Allocated: nothing to keep. */
        assert!(!kept(true, true));
        assert!(!kept(true, false));
    }

    /// Classic: a KICK never maps a render pair. Mapping a pair's 122 MiB measured about 2 ms of
    /// CPU in the KICK on J773g; only a pair already mapped in the VM is rendered on inline. A
    /// pair to lease, even a zeroed one, or the VM's own pair unmapped, goes to the backlog
    /// worker, which maps it without the pair's lock, as SKSM builds its graphs there.
    #[test]
    fn test_classic_kick_never_maps() {
        use vm::classic_ready_inline as inline;
        /* Mapped here, nothing to zero: inline. */
        assert!(inline(true, true, false));
        /* Made but not mapped here (zeroed, or the VM's own): the worker maps it. */
        assert!(!inline(true, false, false));
        /* No pool yet: the worker makes and maps it. */
        assert!(!inline(false, false, false));
        assert!(!inline(false, true, false));
    }

    /// Classic: a UMA pool's freelist and page list are written in place a few KiB at a time, as
    /// stock seeds them (g16/slots.rs:208-238), with the same words the kvmalloc'd temporaries
    /// held: one seed per 4 KiB page of the 32 MiB pool, then zeroes; one row per 2 MiB, 64 bytes
    /// apart, then zeroes.
    #[test]
    fn test_classic_uma_seed_in_place() {
        use vm::classic_uma_seed_qword as q;
        const GVA: u64 = 0x70_0400_0000;
        /* Freelist: 8192 seeds of 128 KiB / 8 words, the rest zero. */
        assert_eq!(q(false, 0, GVA), GVA);
        assert_eq!(q(false, 1, GVA), GVA + 0x1000);
        assert_eq!(q(false, 8191, GVA), GVA + 8191 * 0x1000);
        assert_eq!(q(false, 8192, GVA), 0);
        assert_eq!(q(false, 0x20000 / 8 - 1, GVA), 0);
        /* Page list: a row every 64 bytes for 16 rows, nothing between or after. */
        assert_eq!(q(true, 0, GVA), (1u64 << 61) | GVA);
        assert_eq!(q(true, 1, GVA), 0);
        assert_eq!(q(true, 8, GVA), (1u64 << 61) | (GVA + 0x20_0000));
        assert_eq!(q(true, 15 * 8, GVA), (1u64 << 61) | (GVA + 15 * 0x20_0000));
        assert_eq!(q(true, 16 * 8, GVA), 0);
    }

    /// SKSM: a render whose target the graph's record and TPC objects do not hold is kept for the
    /// backlog worker, which grows them, as stock grows a render's target buffers at publication
    /// (g17/runtime/render/prepare.rs:956); a target they hold renders inline. Reuses the rule of
    /// every allocation a KICK leaves to the worker (`prepare_on_worker`).
    #[test]
    fn test_sksm_target_growth_on_worker() {
        use queue::prepare_on_worker as kept;
        /* Held: inline, from a KICK or the worker. */
        assert!(!kept(true, true));
        assert!(!kept(true, false));
        /* To grow: a KICK keeps the render; the worker grows. */
        assert!(kept(false, true));
        assert!(!kept(false, false));
    }

    /// Classic: a VM's first compute is kept for the backlog worker, which makes the VM's compute
    /// pool (about 32 MiB allocated, zeroed and mapped), beyond stock's G16, which makes it in its
    /// submit (g16/resources.rs:2585-2610): a KICK never allocates. Once the pool is there, a KICK
    /// publishes the VM's computes inline.
    #[test]
    fn test_classic_compute_pool_on_worker() {
        use queue::prepare_on_worker as kept;
        /* No pool yet: the KICK keeps the compute, the worker makes the pool. */
        assert!(kept(false, true));
        assert!(!kept(false, false));
        /* Made and mapped: inline. */
        assert!(!kept(true, true));
    }

    /// A graph build writes only the words it sets into its new firmware objects, with no clear
    /// first: `fw_alloc` hands out zeroed pages (`alloc_page(__GFP_ZERO)`, and a write-combined
    /// view's cleaned out of the caches), never memory as a previous owner left it. Stock clears
    /// each kernel object once, when it allocates it (g17/object.rs:119-190, `with_object`);
    /// this is that one clear. Single pages, multi-page cacheable objects and write-combined
    /// ones, each also after a dirtied object of its size went back.
    #[test]
    fn test_fw_alloc_zeroed() {
        for &(size, wc) in &[
            (chip::PAGE_SIZE, false),
            (0xc000, false),
            (0xc000, true),
            (0x1c000, true),
        ] {
            for _ in 0..2 {
                let (cpu, pages, handle) = ok!(if wc {
                    shim::fw_alloc_wc(core::ptr::null_mut(), size)
                } else {
                    shim::fw_alloc(core::ptr::null_mut(), size)
                });
                // SAFETY: `fw_alloc` maps `size` bytes at `cpu` until `fw_free(handle)`.
                let bytes = unsafe { core::slice::from_raw_parts_mut(cpu, size) };
                let nonzero = bytes.iter().filter(|&&b| b != 0).count();
                /* Dirty it before it goes back: the next round's allocation may get its pages. */
                bytes.fill(0xa5);
                shim::fw_free(handle);
                assert_eq!(pages.len(), size.div_ceil(chip::PAGE_SIZE));
                assert_eq!(nonzero, 0);
            }
        }
    }

    /// SKSM compute: a pooled graph's pool is scrubbed before a VM maps it only when a VM may
    /// have written it since it was zeroed. The bulk the idle shrink freed comes back fresh
    /// (`restore_bulk`: zero blocks, seeded tables) and goes to its next VM without the scrub,
    /// which rewrote zeroes over its 21 MiB of blocks on G17P; once a VM mapped it, the next
    /// owner's bind scrubs it, as before.
    #[test]
    fn test_sksm_pool_scrub_after_restore() {
        let mut p = queue::BulkScrub::default();
        /* Created: mapped into its VM at once. */
        p.mapped();
        assert!(!p.usable());
        /* Returned and shrunk, then restored: bound without a scrub, then mapped. */
        p.fresh();
        assert!(p.usable());
        p.mapped();
        /* Its next owner scrubs it. */
        assert!(!p.usable());
        /* A graph whose bulk was never restored keeps the scrub. */
        assert!(!queue::BulkScrub::default().usable());
    }

    /// SKSM render: as a compute pool, a render graph's bulk (PB scratch and discard pages, TVB,
    /// TPC, state and target records, and on G17P its USC pool) is scrubbed before a VM maps it
    /// only when a VM may have written it. The bulk the idle shrink freed comes back fresh
    /// (`restore_bulk`) and goes to its next VM without the scrub; the retained set (kick rings,
    /// descriptors, metrics, PB graph) is cleared at every bind, as before.
    #[test]
    fn test_sksm_render_bulk_scrub_after_restore() {
        let mut b = queue::BulkScrub::default();
        /* Created: mapped into its VM at once; its next owner scrubs it. */
        b.mapped();
        assert!(!b.usable());
        /* Shrunk, then restored on a checkout: bound without the bulk scrub. */
        b.fresh();
        assert!(b.usable());
        /* That owner mapped it: the one after it scrubs. */
        b.mapped();
        assert!(!b.usable());
    }

    /// SKSM compute: a dirty pool is never handed out. A pool given back is scrubbed by the scrub
    /// worker, off the give-back and off any KICK, and its next checkout maps it as it is only
    /// once the worker zeroed it; one that is dirty, being scrubbed or could not be scrubbed is
    /// replaced with a fresh pool rather than waited for. A scrub that ends after its pool was
    /// replaced changes nothing.
    #[test]
    fn test_sksm_dirty_pools_never_handed_out() {
        let mut b = queue::BulkScrub::default();
        /* A VM used it and gave it back: dirty, for the worker. */
        b.mapped();
        assert!(!b.usable());
        assert!(b.pending());
        /* The worker is zeroing it: still not handed out, and not begun twice. */
        let g1 = ok!(b.begin());
        assert!(!b.usable());
        assert!(!b.pending());
        assert!(b.begin().is_none());
        /* Zeroed: the next checkout maps it as it is, and its next owner dirties it again. */
        b.finish(g1, true);
        assert!(b.usable());
        b.mapped();
        assert!(!b.usable());
        /* A checkout during a scrub replaces the pool: the scrub's late end changes nothing. */
        let g2 = ok!(b.begin());
        b.dropped();
        b.fresh();
        assert!(b.usable());
        b.mapped();
        b.finish(g2, true);
        assert!(!b.usable());
        assert!(b.pending());
        /* A failed scrub is not handed out, and the worker leaves it to the next checkout. */
        let g3 = ok!(b.begin());
        b.finish(g3, false);
        assert!(!b.usable());
        assert!(!b.pending());
        /* A pool no VM ever mapped is not taken for clean. */
        assert!(!queue::BulkScrub::default().usable());
    }

    /// SKSM render: a dirty bulk is never handed out either. The scrub worker holds a render
    /// graph out of its slot, which stays in use, while it zeroes the whole bulk, records
    /// included, as a Classic pair is held while it is zeroed. A checkout takes the lowest free
    /// slot whose graph's bulk is ready (fresh, or zeroed by the worker), else another pooled
    /// graph, whose bulk it makes anew rather than wait, and never the slot the worker holds.
    #[test]
    fn test_sksm_render_dirty_bulks_never_handed_out() {
        /* Slot 0 warm but dirty, slot 1 warm and scrubbed: slot 1. */
        assert_eq!(fw::render_checkout_slot(0, 0b10, 0b11), Some(1));
        /* With slot 1 in use, the dirty one is taken as a pooled graph: its bulk is made anew. */
        assert_eq!(fw::render_checkout_slot(0b10, 0b10, 0b11), Some(0));
        /* The worker holds slot 0 (in use) and slot 1 is in use: an empty slot gets a new graph,
         * rather than a wait for the worker. */
        assert_eq!(fw::render_checkout_slot(0b11, 0, 0), Some(2));
        /* Zeroed by the worker: ready; mapped by its next owner: dirty again. */
        let mut b = queue::BulkScrub::default();
        b.mapped();
        let g = ok!(b.begin());
        assert!(!b.usable());
        b.finish(g, true);
        assert!(b.usable());
        b.mapped();
        assert!(!b.usable());
    }

    /// G17P: a render that has firmware change the cores' power first is kept for the backlog
    /// worker, which takes and gives back the power as stock does at publication
    /// (g17/runtime/render.rs:938-950, 1004-1040): a pair's first render at its class registers
    /// it under a core power hold, and a release that did not retire is given back again first.
    /// A pair registered at the class, with no release pending, renders inline.
    #[test]
    fn test_g17p_render_power_on_worker() {
        use queue::{g17p_render_power_waits as waits, prepare_on_worker as kept};
        /* Never registered, or registered at another class: kept from a KICK, held on the worker. */
        assert!(waits(None, 2, false));
        assert!(waits(Some(1), 2, false));
        assert!(kept(!waits(None, 2, false), true));
        assert!(!kept(!waits(None, 2, false), false));
        /* Registered at the class: inline, unless a release is still to be given back. */
        assert!(!waits(Some(2), 2, false));
        assert!(!kept(!waits(Some(2), 2, false), true));
        assert!(waits(Some(2), 2, true));
        assert!(kept(!waits(Some(2), 2, true), true));
    }

    /// G17P: the tiler heap of a render with mesh shading grows on the backlog worker, as stock
    /// grows it at publication (`host_growth_target`, g17/runtime/render/prepare.rs:925-990).
    /// The step is planned without allocating; only a growth is kept from a KICK. An idle pair
    /// always grows to the floor; a busy one grows unless it was deferred within the last
    /// second, and is deferred when the device's memory does not admit the growth.
    #[test]
    fn test_g17p_tvb_growth_on_worker() {
        use queue::{prepare_on_worker as kept, tvb_step as step, TvbStep};
        /* (blocks, required, idle, deferred, admitted) */
        assert_eq!(step(64, 64, true, false, true), TvbStep::Hold);
        assert_eq!(step(80, 64, false, false, true), TvbStep::Hold);
        assert_eq!(
            step(48, 64, true, true, false),
            TvbStep::Grow { idle: true }
        );
        assert_eq!(step(48, 64, false, true, true), TvbStep::Hold);
        assert_eq!(step(48, 64, false, false, false), TvbStep::Defer);
        assert_eq!(
            step(48, 64, false, false, true),
            TvbStep::Grow { idle: false }
        );
        /* Only a growth is kept from a KICK; the worker grows inline. */
        for s in [TvbStep::Hold, TvbStep::Defer, TvbStep::Grow { idle: true }] {
            let grows = matches!(s, TvbStep::Grow { .. });
            assert_eq!(kept(!grows, true), grows);
            assert!(!kept(!grows, false));
        }
    }

    /// G17P: automatic high-water tiler heap growth (`g17p_tvb_auto_target` and `tvb_auto_step`),
    /// matching stock `automatic_target_for`: grow to 3x demand once 2x demand no longer fits,
    /// capped at `G17P_PB_NORMAL_BLOCKS`, and respect deferral/headroom even on an idle pair.
    #[test]
    fn test_g17p_tvb_auto_growth() {
        use queue::{g17p_tvb_auto_target as target, tvb_auto_step as step, TvbStep};
        /* 48 initial blocks = 192 pages: <= 96 pages (half) holds, 97 pages grows to 73 blocks. */
        assert_eq!(target(0, 48), None);
        assert_eq!(target(96, 48), None);
        assert_eq!(target(97, 48), Some(73));
        /* Full 48-block overflow (192 pages) triples to 144 blocks; next overflow (576) to 432. */
        assert_eq!(target(192, 48), Some(144));
        assert_eq!(target(576, 144), Some(432));
        /* Clamped to normal maximum (1118 blocks) and holds once reached. */
        assert_eq!(target(2000, 432), Some(cmd::G17P_PB_NORMAL_BLOCKS));
        assert_eq!(target(4000, cmd::G17P_PB_NORMAL_BLOCKS), None);
        /* Optional growth defers/holds on headroom or retry window even when idle. */
        assert_eq!(
            step(48, 144, true, false, true),
            TvbStep::Grow { idle: true }
        );
        assert_eq!(
            step(48, 144, false, false, true),
            TvbStep::Grow { idle: false }
        );
        assert_eq!(step(48, 144, true, true, true), TvbStep::Hold);
        assert_eq!(step(48, 144, true, false, false), TvbStep::Defer);
        assert_eq!(step(144, 144, true, false, true), TvbStep::Hold);
    }

    /// A18 Pro: a command another client's job keeps out of mesh admission is never waited for in
    /// the KICK. It is kept behind that job's fence for the backlog worker, as stock admits at
    /// publication (g17/queue/admission.rs:1473-1538), with its place in line (its ticket). A job
    /// admitted but not yet committed has no fence: a KICK keeps the command without one, and
    /// only the worker polls the job until it is committed, which its submitter is about to do.
    #[test]
    fn test_mesh_admission_on_worker() {
        use fw::{mesh_behind, MeshAdmission};
        let job = ok!(admission::Job::new());
        let ticket = admission::Ticket::new(job.clone());
        /* Admitted, not committed: no fence yet. The KICK keeps; the worker polls. */
        assert!(job.fence().is_none());
        assert!(matches!(
            mesh_behind(job.fence(), true),
            Some(MeshAdmission::Behind(None))
        ));
        assert!(mesh_behind(job.fence(), false).is_none());
        /* Committed: the command waits behind the job's fence, kept from a KICK. */
        ticket.commit(&shim::fence_stub());
        assert!(matches!(
            mesh_behind(job.fence(), true),
            Some(MeshAdmission::Behind(Some(_)))
        ));
        assert!(matches!(
            mesh_behind(job.fence(), false),
            Some(MeshAdmission::Behind(Some(_)))
        ));
        assert!(job.wait_committed(0).is_ok());
        /* The stub fence has signalled: the job has ended. */
        assert!(job.ended());
        /* A job whose command was never committed ends when its ticket goes, at once. */
        let other = ok!(admission::Job::new());
        drop(admission::Ticket::new(other.clone()));
        assert!(other.ended());
        assert!(other.wait_committed(0).is_ok());
    }

    /// Classic: a render whose pair's next pass slot still holds a job is never waited for in the
    /// KICK. It is kept behind the pair's oldest pending fence for the backlog worker, as stock's
    /// G16 engine keeps a command pending until its slot is free (g16/engine.rs:3-13). Once that
    /// fence has signalled, the job's TA stamp and read cursors follow within the drain budget:
    /// a KICK keeps the render without a fence, and only the worker polls the slot.
    #[test]
    fn test_classic_pass_slot_on_worker() {
        use vm::classic_slot_gate as gate;
        /* A job in flight: behind its fence, from a KICK or on the worker. */
        assert!(matches!(
            gate(Some(shim::fence_stub()), true),
            Some(Some(_))
        ));
        assert!(matches!(
            gate(Some(shim::fence_stub()), false),
            Some(Some(_))
        ));
        /* Its fence signalled, its stamps still to follow: kept, and only the worker polls. */
        assert!(matches!(gate(None, true), Some(None)));
        assert!(gate(None, false).is_none());
    }

    /// A KICK never waits for a firmware recovery at the kick gate: it keeps the command for the
    /// backlog worker, which waits for the recovery to end (up to 12 s, as before) and
    /// publishes, as stock's submit queues the job and its engine, frozen for the recovery,
    /// publishes it after (g16/engine.rs:1151-1179, 1229-1231; g16/recovery.rs:578, 688).
    #[test]
    fn test_kick_gate_never_waits_in_a_kick() {
        use fw::{kick_gate_step as step, KickGateStep};
        /* No recovery: enter, from a KICK or elsewhere. */
        assert_eq!(step(false, true), KickGateStep::Enter);
        assert_eq!(step(false, false), KickGateStep::Enter);
        /* A recovery: a KICK keeps the command; the worker waits for its end. */
        assert_eq!(step(true, true), KickGateStep::Keep);
        assert_eq!(step(true, false), KickGateStep::Wait);
    }

    /// Classic: a command that finds a submit channel full is kept for the backlog worker instead
    /// of polling in the KICK, as SKSM's are (`test_sksm_ring_room_on_worker`): the worker waits
    /// for event passes, which Classic's event ring runs, up to the same 10 ms, EAGAIN then. It
    /// takes room on the channels it took before, in the same order.
    #[test]
    fn test_classic_ring_room_on_worker() {
        use fw::SubmitRing::Classic;
        use queue::{
            classic_room_rings as rings, consume_wait as wait, ConsumeWait as W,
            RING_ROOM_LIMIT_NS as B,
        };
        assert!(rings(true) == (Classic(2), None));
        assert!(rings(false) == (Classic(1), Some(Classic(0))));
        assert_eq!(wait(false, true, 0, B), W::KeepForWorker);
        assert_eq!(wait(false, false, B - 1, B), W::RetryLater);
        assert_eq!(wait(false, false, B, B), W::TimedOut);
    }

    /// The driver's pinned pages come in chunks of up to 2^`max_order` pages; a chunk larger than
    /// a page that the allocator refuses caps every later one below its order, down to single
    /// pages, and only a refused single page fails the object.
    #[test]
    fn test_mem_chunk_fallback() {
        use shim::{chunk_order as order, fill_chunks as fill};
        assert_eq!(order(1, 6), 0);
        assert_eq!(order(64, 6), 6);
        assert_eq!(order(63, 6), 5);
        assert_eq!(order(100, 0), 0);
        /* Everything granted: 100 pages in chunks of 64, 32 and 4. */
        let mut seen = [0u32; 16];
        let mut n = 0usize;
        let chunks = fill(100, 6, |o| {
            if let Some(slot) = seen.get_mut(n) {
                *slot = o;
            }
            n += 1;
            Ok(())
        });
        assert_eq!(chunks, Ok(3));
        assert_eq!(&seen[..3], &[6, 5, 2]);
        /* Nothing above order 2: 16 and 8 refused once each, then five chunks of 4. */
        let mut seen = [0u32; 16];
        let mut n = 0usize;
        let chunks = fill(20, 6, |o| {
            if let Some(slot) = seen.get_mut(n) {
                *slot = o;
            }
            n += 1;
            if o > 2 {
                Err(ENOMEM)
            } else {
                Ok(())
            }
        });
        assert_eq!(chunks, Ok(5));
        assert_eq!(n, 7);
        assert_eq!(&seen[..7], &[4, 3, 2, 2, 2, 2, 2]);
        /* A single page refused fails the object; any other error at once. */
        assert_eq!(fill(3, 6, |_| Err(ENOMEM)), Err(ENOMEM));
        let mut tries = 0u32;
        let failed = fill(64, 6, |_| {
            tries += 1;
            Err(EINVAL)
        });
        assert_eq!(failed, Err(EINVAL));
        assert_eq!(tries, 1);
    }

    /// A chunk larger than a page never enters direct reclaim or retries: it may only wake
    /// kswapd, so a chunk the free lists cannot give fails at once and the object falls back to
    /// smaller ones. A single page is a GFP_KERNEL allocation, which may reclaim. Every chunk is
    /// zeroed and charged only when the object is accounted.
    #[test]
    fn test_mem_chunk_no_direct_reclaim() {
        for account in [false, true] {
            let [direct, kswapd, zero, charged, noretry] = shim::mem_chunk_gfp(0, account);
            assert!(direct);
            assert!(kswapd);
            assert!(zero);
            assert_eq!(charged, account);
            assert!(!noretry);
            for order in 1..=shim::MEM_CHUNK_MAX_ORDER {
                let [direct, kswapd, zero, charged, noretry] = shim::mem_chunk_gfp(order, account);
                assert!(!direct);
                assert!(kswapd);
                assert!(zero);
                assert_eq!(charged, account);
                assert!(noretry);
            }
        }
    }

    /// Chunked, accounted pinned pages are zeroed when they are handed out, also right after a
    /// dirtied object of the same size went back, and every object is freed once.
    #[test]
    fn test_mem_alloc_chunks_zeroed() {
        let opts = shim::MemOpts {
            map: shim::MemMap::WriteBack,
            max_order: 6,
            account: true,
        };
        let live = shim::mem_live();
        let size = 70 * chip::PAGE_SIZE;
        for _ in 0..2 {
            let (cpu, pages, handle) = ok!(shim::mem_alloc(core::ptr::null_mut(), size, opts));
            assert_eq!(shim::mem_live(), live + 1);
            // SAFETY: `mem_alloc` maps `size` bytes at `cpu` until `fw_free(handle)`.
            let bytes = unsafe { core::slice::from_raw_parts_mut(cpu, size) };
            let nonzero = bytes.iter().filter(|&&b| b != 0).count();
            bytes.fill(0x5a);
            shim::fw_free(handle);
            assert_eq!(pages.len(), 70);
            assert_eq!(nonzero, 0);
            assert_eq!(shim::mem_live(), live);
        }
    }

    /// A graph's pinned pages go only after they left the firmware lower table, with the TLBI
    /// (`release_after_unmap`, as `free_bulk` and the graphs' drops order it); pages a scrub job
    /// still holds go back when the job ends, never before.
    #[test]
    fn test_pinned_pages_free_order() {
        use core::cell::Cell;
        struct Bulk<'a> {
            step: &'a Cell<u32>,
            freed_at: &'a Cell<u32>,
        }
        impl Drop for Bulk<'_> {
            fn drop(&mut self) {
                self.freed_at.set(self.step.get());
                self.step.set(self.step.get() + 1);
            }
        }
        let (step, unmapped_at, freed_at) = (Cell::new(1u32), Cell::new(0u32), Cell::new(0u32));
        let bulk = Bulk {
            step: &step,
            freed_at: &freed_at,
        };
        queue::release_after_unmap(
            || {
                unmapped_at.set(step.get());
                step.set(step.get() + 1);
            },
            bulk,
        );
        assert_eq!((unmapped_at.get(), freed_at.get()), (1, 2));

        /* The bulk's pool, which a scrub job also holds: freed once both let go. */
        let live = shim::mem_live();
        let pages = ok!(shim::PinnedPages::new(
            core::ptr::null_mut(),
            4 * chip::PAGE_SIZE
        ));
        let mem = ok!(kernel::sync::Arc::new(pages, GFP_KERNEL));
        assert_eq!(shim::mem_live(), live + 1);
        let job = mem.clone();
        queue::release_after_unmap(|| (), mem);
        assert_eq!(shim::mem_live(), live + 1);
        drop(job);
        assert_eq!(shim::mem_live(), live);
    }

    /// A graph's pinned pages are zeroed when they are handed out, also right after a written
    /// object of the same size went back; writes reach them page by page; ranges are
    /// page-aligned and inside the object.
    #[test]
    fn test_pinned_pages_zeroed() {
        let pg = chip::PAGE_SIZE;
        for _ in 0..2 {
            let mem = ok!(shim::PinnedPages::new_mapped(core::ptr::null_mut(), 5 * pg));
            let cpu = ok!(mem.cpu());
            /* Read afresh after each write, which goes through the C side. */
            // SAFETY: `new_mapped` maps all `5 * pg` bytes at `cpu` while `mem` lives.
            let at = |i: usize| unsafe { core::ptr::read_volatile(cpu.add(i)) };
            let nonzero = (0..5 * pg).filter(|&i| at(i) != 0).count();
            assert_eq!(nonzero, 0);
            assert!(mem.write(pg - 2, &[0xa5; 4]).is_ok());
            assert_eq!([at(pg - 2), at(pg - 1), at(pg), at(pg + 1)], [0xa5; 4]);
            assert!(mem.zero(pg - 1, 2).is_ok());
            assert_eq!(
                [at(pg - 2), at(pg - 1), at(pg), at(pg + 1)],
                [0xa5, 0, 0, 0xa5]
            );
            assert!(mem.write(5 * pg - 1, &[1, 2]).is_err());
            assert_eq!(mem.size(), 5 * pg);
            assert_eq!(ok!(mem.range(pg, 2 * pg)).len(), 2);
            assert!(mem.range(1, pg).is_err());
            assert!(mem.range(4 * pg, 2 * pg).is_err());
            /* Dirty it before it goes back: the next round may get its pages. */
            assert!(mem.write(0, &[0x5a; 64]).is_ok());
        }
    }

    /// Classic: a UMA pool's freelist and page list are seeded into pinned pages, as the SKSM
    /// pools' tables are, with the words `classic_uma_seed_qword` gives: one seed per 4 KiB page
    /// of the pool, then zeroes; one row per 2 MiB, 64 bytes apart.
    #[test]
    fn test_classic_uma_seed_pinned() {
        use vm::{classic_uma_seed_qword as q, COMPUTE_LIST_BYTES, COMPUTE_STATE_BYTES};
        const GVA: u64 = 0x70_0400_0000;
        let state = ok!(shim::PinnedPages::new_mapped(
            core::ptr::null_mut(),
            COMPUTE_STATE_BYTES
        ));
        let list = ok!(shim::PinnedPages::new_mapped(
            core::ptr::null_mut(),
            COMPUTE_LIST_BYTES
        ));
        assert!(vm::Vm::seed_uma_tables(&state, &list, GVA).is_ok());
        let (sp, lp) = (ok!(state.cpu()), ok!(list.cpu()));
        // SAFETY: both objects are mapped whole at `sp` and `lp` while they live.
        let qword =
            |p: *mut u8, i: usize| unsafe { core::ptr::read_volatile(p.add(i * 8).cast::<u64>()) };
        for i in [0usize, 1, 8191, 8192, COMPUTE_STATE_BYTES / 8 - 1] {
            assert_eq!(qword(sp, i), q(false, i, GVA));
        }
        for i in [0usize, 1, 8, 15 * 8, 16 * 8, COMPUTE_LIST_BYTES / 8 - 1] {
            assert_eq!(qword(lp, i), q(true, i, GVA));
        }
    }

    /// A queue's compute and render graphs share its context's work storage (`SksmContext`), so
    /// they take their WorkNode words from the context's one sequence (`WnWords`, stock
    /// `WorkStates::next`). However their claims interleave, and through node reuse and several
    /// generations, a node never gets a word it already had, nor an older one; a sequence per graph
    /// gave it one whenever the two graphs' sequences stood apart. Two queues of one VM (two
    /// contexts) never hold the same node at once, and each keeps its own order.
    #[test]
    fn test_wn_words_per_context() {
        let mut table = vm::WnTable::new();
        let contexts = [queue::WnWords::new(), queue::WnWords::new()];
        /* Each context's newest word of each node, and the nodes held, oldest first. */
        let mut newest = [[0u32; 64]; 2];
        let mut held = [usize::MAX; 4];
        for i in 0..(64 * 6 + 5) {
            /* Queue 0's compute and render claim in turn; queue 1 every third time. */
            let c = if i % 3 == 2 { 1 } else { 0 };
            let (idx, word) = ok!(ok!(contexts.get(c)).claim_with(|next| table.claim(next)));
            assert_eq!(idx, (word & 63) as usize);
            assert!(idx < vm::SKSM_WN_COUNT);
            assert!(word >= 0x40);
            assert!(!held.contains(&idx));
            let last = ok!(newest.get_mut(c).and_then(|n| n.get_mut(idx)));
            assert!(word > *last);
            *last = word;
            /* Four in flight: the oldest completes and goes back. */
            let [oldest, a, b, d] = held;
            table.release(oldest);
            held = [a, b, d, idx];
        }
        /* Queue 0's words reached generation 4: its nodes were reused generation after generation. */
        assert!(ok!(newest.first()).iter().any(|&w| w >= 0x100));
    }

    /// The backlog worker builds a queue's graphs without holding its lock: a second KICK during
    /// a build takes the lock at once, as stock's submit never waits for its publication worker
    /// (g17/runtime.rs:4838-4896). What was built is put in place under the lock, or handed back
    /// when it is not wanted any more.
    #[test]
    fn test_build_outside_queue_lock() {
        use queue::{build_unlocked, Built};
        let m = KBox::pin_init(kernel::new_mutex!(None::<u32>), GFP_KERNEL);
        assert!(m.is_ok());
        let Ok(m) = m else { return };
        /* A second KICK during the build gets the lock. */
        let mut free_during_build = false;
        let r = build_unlocked(
            &m,
            |s| s.is_none().then_some(7u32),
            |w| {
                free_during_build = m.try_lock().is_some();
                Ok(w * 2)
            },
            |s, t| {
                if s.is_none() {
                    *s = Some(t);
                    None
                } else {
                    Some(t)
                }
            },
        );
        assert!(free_during_build);
        assert_eq!(r, Ok(Built::Installed));
        assert_eq!(*m.lock(), Some(14));

        /* Nothing wanted: nothing built. */
        let mut built = false;
        let r = build_unlocked(
            &m,
            |s| s.is_none().then_some(1u32),
            |w| {
                built = true;
                Ok(w)
            },
            |_, t| Some(t),
        );
        assert!(!built);
        assert_eq!(r, Ok(Built::Nothing));

        /* Put in place by someone else while it was built: handed back. */
        *m.lock() = None;
        let r = build_unlocked(
            &m,
            |s| s.is_none().then_some(3u32),
            |w| {
                *m.lock() = Some(1);
                Ok(w)
            },
            |s, t| if s.is_none() { None } else { Some(t) },
        );
        assert_eq!(r, Ok(Built::Returned(3)));
        assert_eq!(*m.lock(), Some(1));

        /* A failed build leaves the state alone. */
        *m.lock() = None;
        let r = build_unlocked(
            &m,
            |_| Some(0u32),
            |_| Err::<u32, _>(ENOMEM),
            |_, t| Some(t),
        );
        assert_eq!(r, Err(ENOMEM));
        assert_eq!(*m.lock(), None);
    }

    /// A Classic render pair a VM gave back is never leased to another VM before it is zeroed:
    /// a lease takes a zeroed pair (or its own VM's) first and only maps it; otherwise one it
    /// must zero before mapping; never one the scrub worker holds.
    #[test]
    fn test_classic_pair_zeroed_before_lease() {
        use fw::{classic_pair_pick as pick, PairLease::*};
        let (a, b) = (11u64, 22u64);
        /* VM A gave pair 0 back, not zeroed yet: B gets it only to zero it first. */
        assert_eq!(pick(&[Owned(a)], b), Some((0, true)));
        /* While the worker zeroes it, nobody gets it. */
        assert_eq!(pick(&[Taken], b), None);
        /* Zeroed: B only maps it. */
        assert_eq!(pick(&[Owned(0)], b), Some((0, false)));
        /* A zeroed pair, or B's own, goes before a dirty or new one. */
        assert_eq!(pick(&[Owned(a), New, Owned(0)], b), Some((2, false)));
        assert_eq!(pick(&[Owned(a), Owned(b)], b), Some((1, false)));
        /* A dirty pair for its own VM needs no zeroing. */
        assert_eq!(pick(&[Owned(a)], a), Some((0, false)));
        /* No clean pair: the lowest free, new (fresh pages) or dirty (zeroed first). */
        assert_eq!(pick(&[Taken, New, Owned(a)], b), Some((1, false)));
        assert_eq!(pick(&[Taken, Owned(a), New], b), Some((1, true)));
        /* Never a dirty pair of another VM without its zeroing, whatever the mix. */
        let mixes: [&[fw::PairLease]; 4] = [
            &[Owned(a), Taken],
            &[Taken, Owned(a), Owned(33)],
            &[Owned(a), New],
            &[Owned(33), Owned(a), Taken, New],
        ];
        for m in mixes {
            if let Some((i, zero)) = pick(m, b) {
                let dirty = matches!(*ok!(m.get(i)), Owned(o) if o != 0 && o != b);
                assert!(!dirty || zero);
                assert!(*ok!(m.get(i)) != Taken);
            }
        }
    }

    /// What mapping a Classic render pair's ~122 MiB (7808 16 KiB pages, `CLASSIC_RENDER_POOL_
    /// BYTES`) into a VM costs on its own, without the zeroing a lease no longer does: timed and
    /// logged, the mapping checked.
    #[test]
    fn test_classic_pair_map_cost() {
        let pages = vm::CLASSIC_RENDER_POOL_BYTES / 16384;
        let pt = uat::PgTable::new(core::ptr::null_mut());
        assert!(pt.is_ok());
        let Ok(mut pt) = pt else { return };
        let mut list: KVVec<u64> = KVVec::new();
        assert!(list.reserve(pages, GFP_KERNEL).is_ok());
        for i in 0..pages {
            assert!(list
                .push(0x8_0000_0000 + (i as u64) * 16384, GFP_KERNEL)
                .is_ok());
        }
        let va = 0x70_1000_0000u64;
        let t0 = shim::timer_ns();
        let r = pt.map_fw_pages(va, &list, uat::PTE_GPU_SHARED_RW);
        let ns = shim::timer_ns().saturating_sub(t0);
        assert!(r.is_ok());
        pr_info!(
            "aurora: KUnit: mapping a Classic render pair ({} pages, {} MiB) took {} us\n",
            pages,
            vm::CLASSIC_RENDER_POOL_BYTES >> 20,
            ns / 1000
        );
        assert_eq!(pt.lookup(va) & uat::PTE_ADDR_MASK, 0x8_0000_0000);
        let last = va + ((pages - 1) as u64) * 16384;
        assert_eq!(
            pt.lookup(last) & uat::PTE_ADDR_MASK,
            0x8_0000_0000 + ((pages - 1) as u64) * 16384
        );
        assert_eq!(pt.unmap_range(va, (pages as u64) * 16384), pages as u64);
        let freed = pt.take_freed_pt();
        uat::PgTable::free_pt_pages(core::ptr::null_mut(), freed);
    }

    /// What the backlog worker allocates for a file's kicks is charged to the memory cgroup the
    /// file was opened in, and the worker's own is back after (stock memacct.rs `charging`,
    /// `charging_restores_the_memory_cgroup`).
    #[test]
    fn test_memcg_charging() {
        let file_cg = shim::MemCgroup::current();
        let before = shim::memcg_active();
        let (inside, nested) = file_cg.charging(|| {
            /* KUnit runs in a kernel thread, without an mm: it takes the active cgroup. */
            let nested = shim::MemCgroup::current();
            (shim::memcg_active(), nested.as_ptr())
        });
        assert_eq!(inside, file_cg.as_ptr());
        assert_eq!(nested, file_cg.as_ptr());
        assert_eq!(shim::memcg_active(), before);
        /* Through a file's memory, as `publish_backlog` charges it, nested included. */
        let mem = gem::FileMem::new();
        let r = mem.charging(|| file_cg.charging(shim::memcg_active) == file_cg.as_ptr());
        assert!(r);
        assert_eq!(shim::memcg_active(), before);
    }

    /// Claims that count against the calling process are taken in the KICK that keeps work for
    /// the backlog worker, never by the worker: a Classic VM's render pair (a refusal fails the
    /// KICK, ENOSPC, as stock's refused share is "no room", g16/vm.rs:309-314) and an M5 sibling
    /// channel's QID (a refusal keeps the KICK on its bound channels, as a sibling stock cannot
    /// bind does, g17/runtime.rs:2370-2372).
    #[test]
    fn test_claims_at_kick() {
        use queue::{classic_render_claim_at_kick as pair, sibling_claim_at_kick as sib};
        /* A Classic VM without its pair or a kept claim: the KICK claims, once. */
        assert!(pair(false, false));
        assert!(!pair(false, true));
        assert!(!pair(true, false));
        assert!(!pair(true, true));
        /* Two compute channels, one bound: a kept compute KICK claims a QID for a sibling. */
        assert!(sib(true, 2, 1, false));
        assert!(!sib(true, 2, 1, true));
        assert!(!sib(true, 2, 2, false));
        assert!(!sib(false, 2, 1, false));
        /* G17P has one compute channel per queue. */
        assert!(!sib(true, 1, 1, false));

        /* A refused render pair is ENOSPC. */
        let spec = ok!(chip::lookup_by_id(0x8132));
        let quota = ok!(file::FileQuota::new(spec));
        let mut held: KVec<file::QuotaClaim> = KVec::new();
        while let Ok(c) = quota.claim(file::QuotaKind::ClassicRenderPair) {
            ok!(held.push(c, GFP_KERNEL));
        }
        assert_eq!(
            quota.claim(file::QuotaKind::ClassicRenderPair).err(),
            Some(ENOSPC)
        );
    }

    #[test]
    fn test_m5_compute_fanout() {
        use queue::pick_compute_channel as pick;

        let mut cmd = ring::DecodedCmd::zeroed();
        let two = [(2, 1), (1, 2)];
        assert_eq!(cmd.compute.compute_flags, 0);
        assert_eq!(pick(&cmd, false, true, &two[..1], true, true), None);
        // After binding the first sibling, the worker cannot request another
        // claim. The next KICK can immediately request the third channel.
        assert_eq!(pick(&cmd, false, true, &two, false, true), Some(1));
        assert_eq!(pick(&cmd, false, true, &two, true, true), None);
        let three = [(2, 1), (1, 2), (0, 0)];
        assert_eq!(pick(&cmd, false, true, &three, false, false), Some(2));
        assert_eq!(pick(&cmd, false, true, &two, true, false), Some(1));
        assert_eq!(pick(&cmd, true, true, &two, true, true), Some(0));
        assert_eq!(pick(&cmd, false, false, &two, true, true), Some(0));
        cmd.compute.prior_compute = 1;
        assert_eq!(pick(&cmd, false, true, &two, true, true), Some(0));
    }

    /// A sibling compute channel is bound on the backlog worker, never in a KICK, as stock adds
    /// one on its publication worker (`try_add_compute_sibling` in `compute_packet`,
    /// g17/runtime.rs:4995): the KICK takes its QID claim and keeps the command; the worker binds
    /// under that claim and claims nothing itself.
    #[test]
    fn test_compute_sibling_from_worker() {
        use queue::{sibling_bind, SiblingBind};
        /* A KICK claims (if it holds none yet) and keeps the command, whatever it holds. */
        assert_eq!(sibling_bind(true, false), SiblingBind::ClaimAndKeep);
        assert_eq!(sibling_bind(true, true), SiblingBind::ClaimAndKeep);
        /* The worker binds under a KICK's claim, and without one binds nothing. */
        assert_eq!(sibling_bind(false, true), SiblingBind::Bind);
        assert_eq!(sibling_bind(false, false), SiblingBind::NoSibling);
        /* A kept compute KICK of a queue that can still add a channel holds one claim. */
        assert!(queue::sibling_claim_at_kick(true, 2, 1, false));
        assert!(!queue::sibling_claim_at_kick(true, 2, 1, true));
    }

    /// An M5 Max queue's second render pair is bound on the backlog worker, never in a KICK, as
    /// stock builds a claimed sibling pair on its publication worker (`ensure_render`,
    /// g17/runtime/render/prepare.rs:921-950): a KICK whose render takes the pair unbound takes
    /// its render-graph claim and keeps the render; a KICK kept whole takes it too while the pair
    /// is claimed and unbound.
    #[test]
    fn test_render_sibling_from_worker() {
        use queue::{render_sibling_claim_at_kick as at_kick, sibling_bind, SiblingBind};
        /* The pick: a KICK claims and keeps, the worker binds under that claim or not at all. */
        assert_eq!(sibling_bind(true, false), SiblingBind::ClaimAndKeep);
        assert_eq!(sibling_bind(false, true), SiblingBind::Bind);
        assert_eq!(sibling_bind(false, false), SiblingBind::NoSibling);
        /* A kept KICK: renders, two pairs, the second claimed and unbound, no claim yet. */
        assert!(at_kick(true, 2, true, false, false));
        assert!(!at_kick(true, 2, true, false, true));
        assert!(!at_kick(true, 2, true, true, false));
        assert!(!at_kick(true, 2, false, false, false));
        assert!(!at_kick(false, 2, true, false, false));
        /* The M5 Pro and the G17P keep one pair per queue. */
        assert!(!at_kick(true, 1, true, false, false));
    }

    /// The M5 Pro keeps one render pair per queue at depth 64, and the M5 Max takes two at 32
    /// each, as stock gives them (`pairs_for_clusters`, `render_depth_for`, g17/pairs.rs:43-67).
    /// Both must see the attachment ranges of split passes.
    #[test]
    fn test_render_pairs_per_board() {
        let pro = ok!(chip::select_t6050(0x0b03_1100, 0x0011_020a));
        let max = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
        assert_eq!(pro.render_pairs(), 1);
        assert_eq!(max.render_pairs(), 2);
        assert_eq!(ok!(chip::lookup_by_id(0x6030)).render_pairs(), 1);
        assert_eq!(queue::render_depth(true, pro.render_pairs()), 64);
        assert_eq!(queue::render_depth(true, 1), queue::sksm_render_slots(true));
        assert_eq!(queue::render_depth(true, max.render_pairs()), 32);
        assert_eq!(queue::render_depth(false, 1), 32);
        assert!(ring::RenderLimits::of(pro).attachments);
        assert!(ring::RenderLimits::of(max).attachments);
    }

    /// Classic takes a render's fragment attachments, which its firmware gets in the FS
    /// microsequence as stock writes them: each range 128-byte granular with its block count,
    /// then the count, and the finalize record's flag (`render_attachments_for`,
    /// g16/encode/render.rs:918-938). G17P, with one pair, is not offered them.
    #[test]
    fn test_compute_ti_spill_launch_profile() {
        for (chip_id, spill) in [(0x6030, true), (0x8132, false), (0x8140, false)] {
            let spec = ok!(chip::lookup_by_id(chip_id));
            let profile = abi::select_profile(spec, core::ptr::null_mut());
            assert_eq!(profile.compute_ti_spill_launch, spill);
        }
        assert!(!abi::PROFILE_HAL300_27_0.compute_ti_spill_launch);
        assert!(!abi::PROFILE_HAL300_27_2.compute_ti_spill_launch);
        assert!(!abi::PROFILE_HAL300_27_3.compute_ti_spill_launch);
    }

    #[test]
    fn test_classic_fragment_attachments() {
        for (id, classic) in [(0x8132, true), (0x6030, true), (0x8140, false)] {
            let spec = ok!(chip::lookup_by_id(id));
            assert_eq!(ring::RenderLimits::of(spec).attachments, classic);
        }
        let get32 = |q: &[u8], off: usize| -> u32 {
            q.get(off..off + 4)
                .and_then(|b| <[u8; 4]>::try_from(b).ok())
                .map_or(0, u32::from_le_bytes)
        };
        let get64 = |q: &[u8], off: usize| -> u64 {
            u64::from(get32(q, off)) | (u64::from(get32(q, off + 4)) << 32)
        };
        let ranges = [
            (0x10_d700_0040u64, 0x10_d700_0040 + 0x7e_9000),
            (0x10_d500_0000, 0x10_d500_0000 + 0x80),
            (0x10_d600_0000, 0x10_d600_0000 + 0x1f_a400),
        ];
        for (g15, finalize) in [(false, 0x288usize), (true, 0x280)] {
            let mut q = [0u8; 0x380];
            cmd::encode_classic_fs_attachments(&mut q, g15, &ranges);
            assert_eq!(get64(&q, 0xa8), 0x10_d700_0000);
            assert_eq!(get32(&q, 0xb0), 0x7e_9080 / 128);
            assert_eq!(get32(&q, 0xb4), 0x0001_0018);
            assert_eq!(get64(&q, 0xb8), 0x10_d500_0000);
            assert_eq!(get32(&q, 0xc0), 1);
            assert_eq!(get32(&q, 0xd0), 0x1f_a400 / 128);
            assert_eq!(get32(&q, 0x1a8), 3);
            assert_eq!(q.get(finalize + 0xa4).copied(), Some(1));
            /* None: no count, no flag. */
            let mut q = [0u8; 0x380];
            cmd::encode_classic_fs_attachments(&mut q, g15, &[]);
            assert_eq!(get32(&q, 0x1a8), 0);
            assert_eq!(q.get(finalize + 0xa4).copied(), Some(0));
        }
    }

    /// A render takes a pair of its queue as stock's admission picks one for an owner
    /// (`acquire_for`; `a_shallow_two_pair_queue_stays_on_its_busy_pair`,
    /// `an_unsustained_two_pair_queue_stays_on_one_pair_until_full`,
    /// g17/queue/admission.rs:2729-2772).
    #[test]
    fn test_render_pair() {
        use queue::render_pair;
        let depth = queue::render_depth(true, 2);
        /* A queue's first render takes its own pair, its second pair claimed. */
        assert_eq!(render_pair(&[(0, 0, false), (0, 0, false)], depth, None, false), 0);
        /* Short renders stay on the busy pair up to its depth, then take the idle one. */
        assert_eq!(render_pair(&[(1, 5, false), (0, 0, false)], depth, None, false), 0);
        assert_eq!(
            render_pair(&[(depth - 1, 5, false), (0, 0, false)], depth, None, false),
            0
        );
        assert_eq!(
            render_pair(&[(depth, 5, false), (0, 0, false)], depth, None, false),
            1
        );
        assert_eq!(render_pair(&[(3, 5, false), (7, 6, false)], depth, None, false), 1);
        /* Sustained heavy renders: a busy pair holds one more, then the idle pair takes the
         * next, or the least loaded busy one. */
        assert_eq!(render_pair(&[(1, 5, true), (0, 0, false)], depth, None, false), 0);
        assert_eq!(render_pair(&[(2, 5, true), (0, 0, false)], depth, None, false), 1);
        assert_eq!(render_pair(&[(2, 5, true), (1, 6, false)], depth, None, false), 1);
        assert_eq!(render_pair(&[(3, 5, true), (2, 6, false)], depth, None, false), 1);
        /* Idle pairs: the one that took a render last. Full pairs: the least loaded. */
        assert_eq!(render_pair(&[(0, 5, false), (0, 6, false)], depth, None, false), 1);
        assert_eq!(
            render_pair(&[(depth, 6, false), (depth, 5, false)], depth, None, false),
            0
        );
        /* A queue holding one pair keeps it. */
        assert_eq!(render_pair(&[(depth, 5, true)], depth, None, false), 0);
    }

    /// Six independent small renders sharing a common prior render with disjoint attachments
    /// spread evenly across pair 0 and pair 1 even when `heavy_run == 0` (`sustained == false`),
    /// while dependent renders stay on pair 0 and keep full class-2 TA waits.
    #[test]
    fn test_render_pair_independent_burst() {
        use queue::{cross_pair_prior, independent_render_burst, render_pair};
        let depth = queue::render_depth(true, 2);
        let mk_render = |rseq: u64, prior: u64, att_base: u64| {
            let mut c = ring::DecodedCmd::zeroed();
            c.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
            c.rseq = rseq;
            c.render.ta_prior_render = prior;
            c.render.frag_prior_render = prior;
            c.attachments.ranges[0] = (att_base, att_base + 0x1000);
            c.attachments.count = 1;
            c
        };

        /* 6 independent renders sharing prior render 10 (distances 1..=6), disjoint attachments. */
        let mut burst: KVec<ring::DecodedCmd> = KVec::new();
        for i in 0..6u64 {
            ok!(burst.push(mk_render(11 + i, 1 + i, 0x10_0000 + i * 0x10000), GFP_KERNEL));
        }
        let mut pairs = [(0usize, 0u64, false), (0usize, 0u64, false)];
        let mut seq = 0u64;
        let mut picked = [0usize; 6];
        for ci in 0..6usize {
            assert!(independent_render_burst(&burst, ci));
            let p = render_pair(&pairs, depth, None, true);
            picked[ci] = p;
            seq += 1;
            pairs[p].0 += 1;
            pairs[p].1 = seq;
            if ci > 0 {
                assert_eq!(cross_pair_prior(&burst[ci], true), Some(10));
            }
            /* Every member still carries its render barrier (full same-pair class-2 TA wait). */
            assert_ne!(burst[ci].render.ta_prior_render, 0);
        }
        assert_eq!(picked, [0, 1, 0, 1, 0, 1]);
        assert_eq!((pairs[0].0, pairs[1].0), (3, 3));

        /* 6 dependent renders (each depends on the immediately preceding render, back == 1):
         * not an independent burst, so with heavy_run == 0 all stay on pair 0 with full waits. */
        let mut chain: KVec<ring::DecodedCmd> = KVec::new();
        for i in 0..6u64 {
            ok!(chain.push(mk_render(11 + i, 1, 0x10_0000 + i * 0x10000), GFP_KERNEL));
        }
        let mut dep_pairs = [(0usize, 0u64, false), (0usize, 0u64, false)];
        let mut dep_seq = 0u64;
        for ci in 0..6usize {
            assert!(!independent_render_burst(&chain, ci));
            let p = render_pair(&dep_pairs, depth, None, false);
            assert_eq!(p, 0);
            dep_seq += 1;
            dep_pairs[p].0 += 1;
            dep_pairs[p].1 = dep_seq;
        }
        assert_eq!((dep_pairs[0].0, dep_pairs[1].0), (6, 0));

        /* Overlapping attachments prevent burst spreading; join pins to the overlapping pair. */
        let mut overlap: KVec<ring::DecodedCmd> = KVec::new();
        ok!(overlap.push(mk_render(11, 1, 0x10_0000), GFP_KERNEL));
        ok!(overlap.push(mk_render(12, 2, 0x10_0800), GFP_KERNEL));
        assert!(!independent_render_burst(&overlap, 0));
        assert!(!independent_render_burst(&overlap, 1));
        assert_eq!(render_pair(&[(1, 1, false), (0, 0, false)], depth, Some(0), true), 0);

        /* Compute-mediated dependency R0 -> C -> R1 is not independent. */
        let mut mediated: KVec<ring::DecodedCmd> = KVec::new();
        ok!(mediated.push(mk_render(11, 1, 0x10_0000), GFP_KERNEL));
        let mut comp = ring::DecodedCmd::zeroed();
        comp.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        comp.rseq = 11;
        comp.cseq = 1;
        comp.compute.prior_render = 1;
        ok!(mediated.push(comp, GFP_KERNEL));
        let mut r1 = mk_render(12, 2, 0x20_0000);
        r1.cseq = 1;
        r1.render.ta_prior_compute = 1;
        ok!(mediated.push(r1, GFP_KERNEL));
        assert!(!independent_render_burst(&mediated, 0));
        assert!(!independent_render_burst(&mediated, 2));
    }

    /// Renders of a queue's two pairs are ordered by their footprints as stock plans an owner's
    /// own renders (`an_own_overlap_prefers_its_pair`,
    /// `overlaps_on_two_own_pairs_prefer_the_newer_and_never_wait`, g17/hazard.rs:225-250), and
    /// a render joining a full pair goes to the other (`pick_for`, g17/queue/admission.rs).
    /// Live-render overlap and recovery clear must use `render_depth(true, pairs)`
    /// rather than dividing by `RENDER_PAIRS_MAX`: on 1-pair M5 Pro (64-slot window),
    /// stamps 32..63 belong to pair 0, not an absent pair 1.
    #[test]
    fn test_render_live_pair_indexing() {
        use queue::{clear_live_render_pair, find_live_render_overlap, Footprint, LiveRender};

        let fp = |start: u64| {
            let mut cmd = ring::DecodedCmd::zeroed();
            cmd.attachments.ranges[0] = (start, start + 0x1000);
            cmd.attachments.count = 1;
            Footprint::of(&cmd)
        };
        let a = ok!(fp(0x10_0000));

        /* 1-pair M5 Pro: 64-entry window for pair 0; pair 1 retired is u64::MAX. */
        // The full live windows exceed the kernel stack. Use the queue storage type.
        let mut live1: KVVec<Option<LiveRender>> = KVVec::new();
        ok!(live1.resize(64, None, GFP_KERNEL));
        live1[45] = Some(LiveRender {
            stamp: 45,
            seq: 10,
            ord: 45,
            fs_kick: (7, 0x4500),
            footprint: a,
        });
        assert_eq!(
            find_live_render_overlap(&live1, 1, [0, u64::MAX], &a, Some(0), 0),
            Some((0, (7, 0x4500), 45))
        );
        assert_eq!(
            find_live_render_overlap(&live1, 1, [0, u64::MAX], &a, None, 0),
            Some((0, (7, 0x4500), 45))
        );
        /* Clearing absent pair 1 is a no-op; clearing pair 0 clears slots 32..63 too. */
        clear_live_render_pair(&mut live1, 1, 1);
        assert!(live1[45].is_some());
        clear_live_render_pair(&mut live1, 0, 1);
        assert!(live1[45].is_none());

        /* 2-pair M5 Max: two 32-entry windows (pair 0 = 0..32, pair 1 = 32..64). */
        let mut live2: KVVec<Option<LiveRender>> = KVVec::new();
        ok!(live2.resize(64, None, GFP_KERNEL));
        live2[5] = Some(LiveRender {
            stamp: 5,
            seq: 1,
            ord: 5,
            fs_kick: (3, 0x500),
            footprint: a,
        });
        live2[32 + 9] = Some(LiveRender {
            stamp: 9,
            seq: 2,
            ord: 12,
            fs_kick: (4, 0x900),
            footprint: a,
        });
        assert_eq!(
            find_live_render_overlap(&live2, 2, [0, 0], &a, Some(0), 0),
            Some((0, (3, 0x500), 5))
        );
        assert_eq!(
            find_live_render_overlap(&live2, 2, [0, 0], &a, Some(1), 0),
            Some((1, (4, 0x900), 12))
        );
        clear_live_render_pair(&mut live2, 0, 2);
        assert!(live2[5].is_none());
        assert!(live2[32 + 9].is_some());
        clear_live_render_pair(&mut live2, 1, 2);
        assert!(live2[32 + 9].is_none());
    }

    #[test]
    fn test_render_join() {
        use queue::{render_join, render_pair, Footprint};
        let fp = |start: u64, whole: bool| {
            let mut cmd = ring::DecodedCmd::zeroed();
            cmd.attachments.ranges[0] = (start, start + 0x1000);
            cmd.attachments.count = 1;
            if whole {
                cmd.render.render_flags =
                    uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS;
            }
            Footprint::of(&cmd)
        };
        assert!(Footprint::of(&ring::DecodedCmd::zeroed()).is_none());
        let mine = ok!(fp(0, false));
        let near = ok!(fp(0x800, false));
        let nearer = ok!(fp(0x400, false));
        let far = ok!(fp(0x10000, false));
        assert_eq!(render_join(&mine, [(1, 3, &near)]), Some(1));
        assert_eq!(render_join(&mine, [(1, 3, &far)]), None);
        assert_eq!(
            render_join(&mine, [(0, 5, &near), (1, 9, &nearer)]),
            Some(1)
        );
        assert_eq!(
            render_join(&mine, [(0, 9, &near), (1, 5, &nearer)]),
            Some(0)
        );
        /* Whole attachments still need ordering on intersecting byte ranges. */
        let whole = ok!(fp(0, true));
        assert_eq!(
            render_join(&whole, [(0, 3, &ok!(fp(0xfff, true)))]),
            Some(0)
        );
        assert_eq!(render_join(&whole, [(0, 3, &ok!(fp(0x1000, true)))]), None);
        assert_eq!(render_join(&whole, [(0, 3, &near)]), Some(0));
        /* The joined pair takes the render below its depth, else the least loaded other. */
        let depth = queue::render_depth(true, 2);
        assert_eq!(
            render_pair(&[(3, 5, false), (1, 6, false)], depth, Some(0), false),
            0
        );
        assert_eq!(
            render_pair(&[(depth, 5, false), (1, 6, false)], depth, Some(0), false),
            1
        );
        assert_eq!(
            render_pair(&[(depth, 5, false), (depth, 6, false)], depth, Some(0), false),
            0
        );
    }

    /// A render pair runs sustained heavy renders after two of 20 us or more in a row, as stock
    /// counts them (`render_heavy_run_requires_sustained_heavy_renders`, g17/pairs.rs:234-256).
    #[test]
    fn test_render_heavy_run() {
        use fence::render_heavy_run;
        let heavy = 20_000 * fence::COMMAND_TIMESTAMP_HZ / 1_000_000_000;
        assert_eq!(render_heavy_run(0, 1000, 1000 + heavy - 1), 0);
        assert_eq!(render_heavy_run(0, 0, heavy * 4), 0);
        assert_eq!(render_heavy_run(0, 1000, 1000 + heavy), 1);
        assert_eq!(render_heavy_run(1, 2000, 2000 + heavy), 2);
        assert_eq!(render_heavy_run(2, 3000, 3000 + heavy - 1), 0);

        /* A render slot folds its retired renders' tiling start and fragment end. */
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(41, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let mut records = [[0u64; 4]; 2];
        let mut stamps = [0u64; 2];
        for (rec, s) in records.iter_mut().zip(stamps.iter_mut()) {
            *rec = [1000, 1100, 1200, 1000 + heavy];
            let mut prep = ok!(slot.prepare(false));
            let (_, stamp) =
                ok!(slot.push_full(&mut prep, None, fence::FwTimes::M5Render(rec.as_ptr())));
            *s = stamp;
        }
        assert!(!slot.sustained());
        assert_eq!(slot.retire_hardirq(stamps[0], 1), 1);
        assert!(!slot.sustained());
        assert_eq!(slot.retire_hardirq(stamps[1], 1), 1);
        assert!(slot.sustained());
    }

    /// Each render pair of an owner names a cluster of its own, as stock assigns them
    /// (`render_pairs_get_owner_local_clusters`, g17/pairs.rs:309-322): the M5 Pro's only pair
    /// keeps cluster 0.
    #[test]
    fn test_render_cluster_affinity() {
        for (board, expected) in [
            (&chip::M5_J714, [0, 1, 0, 1, 0]),
            (&chip::M5_J716C, [0, 1, 2, 3, 0]),
        ] {
            let got: [u32; 5] =
                core::array::from_fn(|i| queue::render_cluster_affinity(i, board.clusters));
            assert_eq!(got, expected);
        }
        assert_eq!(queue::render_cluster_affinity(1, 0), 0);
    }

    /// Two retired compute kicks of 100 us or more make a channel's work sustained, with stock's
    /// hysteresis (`heavy_run`, `sustained`, g17/pairs.rs:137-156).
    #[test]
    fn test_compute_heavy_run() {
        use fence::heavy_run;
        let heavy = 100_000 * fence::COMMAND_TIMESTAMP_HZ / 1_000_000_000;
        assert_eq!(heavy_run(0, 10, 10 + heavy - 1), 0);
        assert_eq!(heavy_run(0, 10, 10 + heavy), 1);
        assert_eq!(heavy_run(3, 10, 10 + heavy), 4);
        assert_eq!(heavy_run(4, 10, 10 + heavy), 4);
        /* A short kick takes one away, a backwards record resets the run. */
        assert_eq!(heavy_run(4, 10, 11), 3);
        assert_eq!(heavy_run(3, 20, 10), 0);

        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(40, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let mut stamps = [0u64; 2];
        for (i, s) in stamps.iter_mut().enumerate() {
            let mut prep = ok!(slot.prepare(true));
            let (_, stamp) =
                ok!(slot.push_full(&mut prep, None, fence::FwTimes::M5Compute([0; 2])));
            slot.set_kick(stamp, 0x200 + i as u64);
            slot.note_compute_record(0x200 + i as u64, 1000, 1000 + heavy);
            *s = stamp;
        }
        assert!(!slot.sustained());
        assert_eq!(slot.retire_hardirq(stamps[0], 1), 1);
        assert!(!slot.sustained());
        assert_eq!(slot.retire_hardirq(stamps[1], 1), 1);
        assert!(slot.sustained());
    }

    /// A compute command lags its event as stock polls for it (`front_finished`,
    /// g17/queue/compute.rs:1340-1360): on M5 once its stamp covers it, never by its completion
    /// record alone; on G17P once its record is in.
    #[test]
    fn test_compute_front_finished() {
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(40, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let push = |kick: u64, times: fence::FwTimes| {
            let mut prep = ok!(slot.prepare(true));
            let (_, s) = ok!(slot.push_full(&mut prep, None, times));
            slot.set_kick(s, kick);
            s
        };
        let m5 = fence::FwTimes::M5Compute([0; 2]);
        let (s1, s2) = (push(0x101, m5), push(0x102, m5));
        /* Nothing finished yet. */
        assert!(!slot.front_finished(0));
        /* An M5 command does not count by its record. */
        slot.note_compute_record(0x101, 5, 9);
        assert!(!slot.front_finished(0));
        /* Its stamp covers it after the retirement read the cell: it lags. */
        assert!(slot.front_finished(s1));
        assert_eq!(slot.retire_hardirq(s1, 1), 1);
        assert!(!slot.front_finished(s1));
        assert!(slot.front_finished(s2));
        assert_eq!(slot.retire_hardirq(s2, 1), 1);
        assert!(!slot.front_finished(s2));
        /* A G17P command counts once its record is in. */
        let s3 = push(0x103, fence::FwTimes::G17pCompute([0; 2]));
        assert!(!slot.front_finished(s2));
        slot.note_compute_record(0x103, 30, 40);
        assert!(slot.front_finished(s2));
        assert_eq!(slot.retire_hardirq(s3, 1), 1);
        assert!(!slot.front_finished(s3));
    }

    /// An event's completion keeps the stamps read again until a retirement sees it, as stock
    /// notes it (`render_needs_rescan`, g17/runtime/render.rs:1852-1880), on compute and render
    /// slots alike: an event that comes before its stamp write is retired by the rescan; no
    /// rescan is armed once the front command retired; a completion that never lands lapses
    /// after stock's grace (g17/runtime/render/observe.rs:10-29).
    #[test]
    fn test_stamp_rescan_noted_event() {
        let queued = [0u64; 4];
        for (times, compute) in [
            (fence::FwTimes::M5Compute([0; 2]), true),
            (fence::FwTimes::M5Render(queued.as_ptr()), false),
        ] {
            let slot = ok!(kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(40, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            ));
            let push = || {
                let mut prep = ok!(slot.prepare(compute));
                ok!(slot.push_full(&mut prep, None, times)).1
            };
            let t = 1_000_000;
            /* The event comes before its stamp write: nothing retires, the rescan is armed. */
            let s1 = push();
            slot.request_rescan(t);
            assert_eq!(slot.retire_hardirq(s1 - 1, 1), 0);
            assert!(slot.needs_rescan(s1 - 1, t));
            assert!(slot.needs_rescan(s1 - 1, t + 50_000));
            /* The stamp lands: the rescan retires the command and is not armed again. */
            assert!(slot.needs_rescan(s1, t + 100_000));
            assert_eq!(slot.retire_hardirq(s1, 1), 1);
            assert!(!slot.needs_rescan(s1, t + 100_000));
            /* The event pass retired the front command: no rescan. */
            let s2 = push();
            slot.request_rescan(t + 200_000);
            assert_eq!(slot.retire_hardirq(s2, 1), 1);
            assert!(!slot.needs_rescan(s2, t + 200_000));
            /* A stamp that never lands is read again for the grace only. */
            let s3 = push();
            slot.request_rescan(t + 300_000);
            assert!(slot.needs_rescan(s2, t + 750_000));
            assert!(!slot.needs_rescan(s2, t + 800_000));
            assert_eq!(slot.retire_hardirq(s3, 1), 1);
        }
    }

    #[test]
    fn test_fw_wait_timeline_leaves() {
        use kernel::dma_fence::{FenceChain, RawDmaFence};
        let new_slot = |qid| {
            Value::value(kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(qid, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            ))
        };
        let (compute, render) = (ok!(new_slot(33)), ok!(new_slot(6)));
        /* A timeline two queues take turns on, 24 points deep: more points in flight than a
         * KICK waits for in firmware. Each queue's latest point covers its earlier ones. */
        let timeline = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        let mut last = [None, None];
        for point in 1..=24u64 {
            let i = usize::from(point % 2 == 0);
            let (f, s) = ok!((*ok!([&compute, &render].get_mut(i))).push(i == 0));
            timeline.add_point(ok!(FenceChain::new()), &f, point);
            *ok!(last.get_mut(i)) = Some((f, s));
        }
        let head = ok!(timeline.fence_get());
        let point = ok!(ok!(head.chain_find_seqno(24)));
        let mut leaves = [const { None }; 8];
        assert_eq!(shim::fence_leaves(&point, &mut leaves), Some(2));
        let raw = |l: &Option<kernel::dma_fence::Fence>| l.as_ref().map(|l| l.raw());
        let want = last.each_ref().map(|l| l.as_ref().map(|(f, _)| f.raw()));
        assert!(want.contains(&raw(&leaves[0])) && want.contains(&raw(&leaves[1])));
        assert_ne!(raw(&leaves[0]), raw(&leaves[1]));
        /* Once one queue's points have all signalled, only the other's latest is left. */
        let (_, s) = ok!(last[0].as_ref());
        assert_eq!(compute.retire_hardirq(*s, 1), 12);
        let mut leaves = [const { None }; 1];
        assert_eq!(shim::fence_leaves(&point, &mut leaves), Some(1));
        assert_eq!(raw(&leaves[0]), want[1]);
        let (_, s) = ok!(last[1].as_ref());
        assert_eq!(render.retire_hardirq(*s, 1), 12);
        assert_eq!(shim::fence_leaves(&point, &mut leaves), Some(0));
    }

    /// A timeline another queue signals from its backlog: each KICK it keeps gives the point an
    /// output fence of a context of its own, not resolved until the KICK is published. More of
    /// them than a collection holds once overflowed it, and the consumer waited on the host for
    /// all of that queue's work to complete. The fences one backlog keeps come back as one, the
    /// last it kept: never a firmware wait (`FwWaits::adopt` refuses it), a wait for its
    /// publication (`publication_waits`), after which the consumer collects again and finds any
    /// still kept, as when a backlog publishes out of order. Unkept output fences, and those of
    /// another backlog, stay apart; another VM's are no publication wait.
    #[test]
    fn test_kept_kicks_of_one_backlog_are_one_leaf() {
        use kernel::dma_fence::{Fence, FenceChain, RawDmaFence};
        use queue::{publication_waits, settle_inputs, FwWaits};
        const VM: u32 = 3;
        const A: u64 = 0x1000;
        const B: u64 = 0x2000;
        let raw = |l: &Option<Fence>| l.as_ref().map(|l| l.raw());
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(6, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        /* Queue A keeps twelve KICKs in a row, each signalling the next point. */
        let timeline = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        let mut kept: KVec<Fence> = KVec::new();
        for point in 1..=12u64 {
            let o = ok!(shim::OutFence::new()).defer();
            shim::out_keep(&o, VM, A, point);
            timeline.add_point(ok!(FenceChain::new()), &o, point);
            ok!(kept.push(o, GFP_KERNEL));
        }
        let head = ok!(timeline.fence_get());
        let point = ok!(ok!(head.chain_find_seqno(12)));
        let mut leaves = [const { None }; 8];
        assert_eq!(shim::fence_leaves(&point, &mut leaves), Some(1));
        assert_eq!(raw(&leaves[0]), Some(ok!(kept.get(11)).raw()));
        let mut fw = FwWaits::new();
        assert!(!fw.adopt(&point, VM, false));
        assert!(!fw.untaken());
        let mut waits = KVec::new();
        assert!(ok!(publication_waits(&point, VM, false, &mut waits)));
        assert_eq!(waits.len(), 1);
        let last = ok!(waits.first()).clone();
        /* Out of order: the last is published first, its command exported. The rest come back
         * as the last still kept, beside that command, and are waited for in turn. */
        let src = |ts| fence::FwSource {
            qid: 6,
            ts,
            render: false,
            vm: VM,
            gen: 0,
            has_host_ts: false,
        };
        let mut children: KVec<(Fence, u64)> = KVec::new();
        let (c, s) = ok!(slot.push(true));
        fence::export_source(&c, src(0x100 + 12));
        shim::out_resolve(ok!(kept.get(11)), &[c.raw()], None);
        ok!(children.push((c, s), GFP_KERNEL));
        assert!(shim::fence_is_signaled(last.raw()));
        let mut leaves = [const { None }; 8];
        assert_eq!(shim::fence_leaves(&point, &mut leaves), Some(2));
        let want = [
            Some(ok!(children.first()).0.raw()),
            Some(ok!(kept.get(10)).raw()),
        ];
        assert!(want.contains(&raw(&leaves[0])) && want.contains(&raw(&leaves[1])));
        assert!(!fw.adopt(&point, VM, false));
        let mut waits = KVec::new();
        assert!(ok!(publication_waits(&point, VM, false, &mut waits)));
        assert_eq!(waits.len(), 1);
        /* In order now: each published, its command on the same channel. A collection still
         * holds every KICK kept, and its kick in firmware once they all are. */
        let mut inputs = KVec::new();
        ok!(inputs.push(point.clone(), GFP_KERNEL));
        for i in 0..11usize {
            let mut before = KVec::new();
            let mut failed = false;
            let mut fw2 = FwWaits::new();
            ok!(settle_inputs(
                &mut inputs,
                &mut before,
                &mut failed,
                true,
                false,
                &mut fw2,
                VM,
                0
            ));
            assert_eq!((before.len(), inputs.len()), (1, 1));
            assert!(!fw2.untaken() && !failed);
            let (c, s) = ok!(slot.push(true));
            fence::export_source(&c, src(0x100 + i as u64));
            shim::out_resolve(ok!(kept.get(i)), &[c.raw()], None);
            ok!(children.push((c, s), GFP_KERNEL));
            assert!(shim::fence_is_signaled(ok!(before.first()).raw()) == (i == 10));
        }
        /* Every KICK published: one leaf, the channel's latest command, taken in firmware. */
        let mut leaves = [const { None }; 8];
        assert_eq!(shim::fence_leaves(&point, &mut leaves), Some(1));
        assert_eq!(raw(&leaves[0]), Some(ok!(children.last()).0.raw()));
        let mut after = KVec::new();
        let mut failed = false;
        ok!(settle_inputs(
            &mut inputs,
            &mut after,
            &mut failed,
            true,
            false,
            &mut fw,
            VM,
            0
        ));
        assert!(after.is_empty() && !failed);
        assert!(fw.untaken());
        /* Two backlogs, six KICKs each, interleaved: one leaf each. Kept places that do not
         * follow the points still give the one kept last. */
        let timeline = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        let mut two: KVec<Fence> = KVec::new();
        for point in 1..=12u64 {
            let o = ok!(shim::OutFence::new()).defer();
            let (backlog, seq) = if point % 2 == 0 {
                (B, point)
            } else {
                (A, 13 - point)
            };
            shim::out_keep(&o, VM, backlog, seq);
            timeline.add_point(ok!(FenceChain::new()), &o, point);
            ok!(two.push(o, GFP_KERNEL));
        }
        let head = ok!(timeline.fence_get());
        let point = ok!(ok!(head.chain_find_seqno(12)));
        let mut leaves = [const { None }; 8];
        assert_eq!(shim::fence_leaves(&point, &mut leaves), Some(2));
        /* B's last is point 12; A's (place 12) is point 1. */
        let want = [Some(ok!(two.get(11)).raw()), Some(ok!(two.first()).raw())];
        assert!(want.contains(&raw(&leaves[0])) && want.contains(&raw(&leaves[1])));
        assert_ne!(raw(&leaves[0]), raw(&leaves[1]));
        let mut pubs = KVec::new();
        assert!(ok!(publication_waits(&point, VM, false, &mut pubs)));
        assert_eq!(pubs.len(), 2);
        /* Another VM's backlog: one leaf, but no publication to wait for here; nothing taken. */
        assert!(!ok!(publication_waits(&point, VM + 1, false, &mut pubs)));
        assert_eq!(pubs.len(), 2);
        /* Output fences no backlog keeps stay apart: nine overflow a collection. */
        let timeline = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        let mut loose: KVec<Fence> = KVec::new();
        for point in 1..=9u64 {
            let o = ok!(shim::OutFence::new()).defer();
            timeline.add_point(ok!(FenceChain::new()), &o, point);
            ok!(loose.push(o, GFP_KERNEL));
        }
        let head = ok!(timeline.fence_get());
        let point = ok!(ok!(head.chain_find_seqno(9)));
        let mut leaves = [const { None }; 8];
        assert_eq!(shim::fence_leaves(&point, &mut leaves), None);
        assert!(leaves.iter().all(Option::is_none));
        let mut waits = KVec::new();
        assert!(!ok!(publication_waits(&point, VM, false, &mut waits)));
        assert!(waits.is_empty());
        /* A KICK cancelled before its publication fails who waits for it. */
        for o in Iterator::chain(two.iter(), loose.iter()) {
            shim::out_resolve(o, &[], Some(ECANCELED));
        }
        assert!(shim::fence_is_signaled(point.raw()));
        let mut gate = None;
        let mut failed = false;
        assert!(queue::next_wait(&mut gate, &mut pubs, &mut failed).is_none());
        assert!(failed);
        drop(children);
        slot.abort_all(ECANCELED);
    }

    #[test]
    fn test_classic_vm_compute_pipes() {
        use kernel::dma_fence::RawDmaFence;
        let slot = |qid| {
            Value::value(kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(qid, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            ))
        };
        let (a, b) = (ok!(slot(8)), ok!(slot(9)));
        let (fa, _) = ok!(a.push(true));
        let (fb, _) = ok!(b.push(true));
        let ctx = |f: &kernel::dma_fence::Fence| shim::fence_context_seqno(f.raw()).0;
        let mut active = KVec::new();
        ok!(active.push((1u32, fa.clone()), GFP_KERNEL));
        ok!(active.push((2u32, fb.clone()), GFP_KERNEL));
        let none: [u32; 0] = [];
        /* A pipe with the VM's compute in flight takes more of it. */
        assert!(fw::vm_pipe_blocker(&active, &none, 1, ctx(&fa), 1).is_none());
        /* One pipe per VM (the T6030): another pipe of the VM waits for that one's newest. */
        let held = fw::vm_pipe_blocker(&active, &none, 1, ctx(&fb), 1);
        assert_eq!(held.flatten().map(|f| f.raw()), Some(fa.raw()));
        /* Two per VM (stock's maximum): it runs beside it. */
        assert!(fw::vm_pipe_blocker(&active, &none, 1, ctx(&fb), 2).is_none());
        /* Another VM's compute is not the VM's; a claim of the VM publishing is. */
        assert!(fw::vm_pipe_blocker(&active, &none, 3, ctx(&fb), 1).is_none());
        assert!(matches!(
            fw::vm_pipe_blocker(&active, &[3], 3, ctx(&fb), 1),
            Some(None)
        ));
        assert!(fw::vm_pipe_blocker(&active, &[3], 3, ctx(&fb), 2).is_none());
        /* Every Classic chip's value is stock's. */
        for spec in crate::chip::CHIPS.iter().filter(|s| s.is_classic()) {
            let want = if spec.chip_id == 0x6030 { 1 } else { 2 };
            assert_eq!(spec.vm_compute_pipes, want);
        }
    }

    #[test]
    fn test_out_fence() {
        use kernel::dma_fence::RawDmaFence;
        let signaled = |f: &kernel::dma_fence::Fence| {
            // SAFETY: `f` holds a reference.
            let flags = unsafe { (*f.raw()).flags };
            flags & (1 << kernel::bindings::dma_fence_flag_bits_DMA_FENCE_FLAG_SIGNALED_BIT) != 0
        };
        // SAFETY: `f` holds a reference.
        let error = |f: &kernel::dma_fence::Fence| unsafe { (*f.raw()).error };
        let comp = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(6, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let rend = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(7, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (c, sc) = ok!(comp.push(true));
        let (r, sr) = ok!(rend.push(false));
        let out = ok!(shim::OutFence::new()).arm(&[c.raw(), r.raw()], None);
        /* Waited for elsewhere, it stands for its children. */
        let mut leaves = [const { None }; 8];
        assert_eq!(shim::fence_leaves(&out, &mut leaves), Some(2));
        assert!(!signaled(&out));
        assert_eq!(comp.retire_hardirq(sc, 1), 1);
        assert!(!signaled(&out));
        assert_eq!(shim::fence_leaves(&out, &mut leaves[2..]), Some(1));
        /* The completion pass that ends its last child signals it, nothing else. */
        assert_eq!(rend.retire_hardirq(sr, 1), 1);
        assert!(signaled(&out));
        assert_eq!(error(&out), 0);
        assert_eq!(shim::fence_leaves(&out, &mut leaves[3..]), Some(0));
        /* A child's error is its error; armed with one, it keeps that one. */
        let (c, _) = ok!(comp.push(true));
        let out = ok!(shim::OutFence::new()).arm(&[c.raw()], None);
        comp.abort_all(ETIMEDOUT);
        assert!(shim::fence_is_signaled(out.raw()));
        assert_eq!(error(&out), ETIMEDOUT.to_errno());
        let (c, _) = ok!(comp.push(true));
        let out = ok!(shim::OutFence::new()).arm(&[c.raw()], Some(EIO));
        comp.abort_all(ETIMEDOUT);
        assert!(shim::fence_is_signaled(out.raw()));
        assert_eq!(error(&out), EIO.to_errno());
        /* With every child ended already, it is signalled when armed. */
        let out = ok!(shim::OutFence::new()).arm(&[c.raw()], None);
        assert!(signaled(&out));
        assert_eq!(error(&out), ETIMEDOUT.to_errno());
        let out = ok!(shim::OutFence::new()).arm(&[core::ptr::null_mut()], Some(EIO));
        assert!(signaled(&out));
        assert_eq!(error(&out), EIO.to_errno());
        /* A kept kick's fence: pending, and its own leaf, until it is resolved. */
        let (c, sc) = ok!(comp.push(true));
        let out = ok!(shim::OutFence::new()).defer();
        assert!(!shim::fence_is_signaled(out.raw()));
        assert_eq!(shim::fence_leaves(&out, &mut leaves[3..4]), Some(1));
        shim::out_resolve(&out, &[c.raw()], None);
        assert!(!signaled(&out));
        assert_eq!(shim::fence_leaves(&out, &mut leaves[4..]), Some(1));
        assert_eq!(comp.retire_hardirq(sc, 1), 1);
        assert!(signaled(&out));
        assert_eq!(error(&out), 0);
        /* Resolved with nothing pending and an error: ended at once with it. */
        let out = ok!(shim::OutFence::new()).defer();
        shim::out_resolve(&out, &[], Some(ECANCELED));
        assert!(signaled(&out));
        assert_eq!(error(&out), ECANCELED.to_errno());
        /* Three compute channels and two render pairs: five children, the most it takes. */
        let new_slot = |q| {
            Value::value(kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(q, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            ))
        };
        let slots = [
            ok!(new_slot(20)),
            ok!(new_slot(21)),
            ok!(new_slot(22)),
            ok!(new_slot(23)),
        ];
        let (r, sr) = ok!(rend.push(false));
        let pushed = [
            ok!(slots[0].push(true)),
            ok!(slots[1].push(true)),
            ok!(slots[2].push(true)),
            ok!(slots[3].push(false)),
        ];
        let out = ok!(shim::OutFence::new()).arm(
            &[
                pushed[0].0.raw(),
                pushed[1].0.raw(),
                pushed[2].0.raw(),
                r.raw(),
                pushed[3].0.raw(),
            ],
            None,
        );
        assert_eq!(shim::fence_leaves(&out, &mut leaves[..5]), Some(5));
        for (s, (_, st)) in slots.iter().zip(pushed.iter()) {
            assert_eq!(s.retire_hardirq(*st, 1), 1);
            assert!(!signaled(&out));
        }
        assert_eq!(rend.retire_hardirq(sr, 1), 1);
        assert!(signaled(&out));
        assert_eq!(error(&out), 0);
    }

    #[test]
    fn test_fw_wait_merge() {
        let s = |qid, ts| fence::FwSource {
            qid,
            ts,
            render: false,
            vm: 1,
            gen: 0,
            has_host_ts: false,
        };
        let mut have = [None; 3];
        assert_eq!(queue::fw_wait_merge(&mut have, s(4, 10)), Some((0, true)));
        /* A QID completes its kicks in order: its latest one covers the earlier ones. */
        assert_eq!(queue::fw_wait_merge(&mut have, s(4, 9)), Some((0, false)));
        assert_eq!(queue::fw_wait_merge(&mut have, s(4, 12)), Some((0, true)));
        assert_eq!(have[0], Some(s(4, 12)));
        assert_eq!(queue::fw_wait_merge(&mut have, s(5, 1)), Some((1, true)));
        assert_eq!(queue::fw_wait_merge(&mut have, s(6, 1)), Some((2, true)));
        /* No room for another QID: that in-fence stays a host wait. */
        assert_eq!(queue::fw_wait_merge(&mut have, s(7, 1)), None);
        assert_eq!(queue::fw_wait_merge(&mut have, s(5, 3)), Some((1, true)));
    }

    #[test]
    fn test_compute_kick_parent() {
        /* A fresh graph's first kick names no parent, even on a QID whose previous owner left
         * kicks (timestamp 41); later kicks name their predecessor. */
        let mut p = queue::KickParent::none();
        assert_eq!(p.take(41), 0);
        assert_eq!(p.take(42), 42);
        /* After a recovery (or a G17P owner change) the killed or scrubbed kick is not named. */
        p.clear();
        assert_eq!(p.take(57), 0);
        assert_eq!(p.take(58), 58);
    }

    #[test]
    fn test_sksm_render_pairs() {
        /* One render graph for every queue the device admits (one compute QID each). */
        assert_eq!(fw::SKSM_RENDER_GRAPH_SLOTS, fw::SKSM_COMP_GRAPH_SLOTS);
        let comp_end = fw::SKSM_COMP_QID_BASE + fw::SKSM_COMP_GRAPH_SLOTS as u32;
        let comp = fw::SKSM_COMP_QID_BASE..comp_end;
        let mut seen = [0u64; 2];
        for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
            let (ta, fs) = fw::sksm_render_pair_qids(pair);
            /* TA even, FS next; in the firmware's QID namespace; never a compute QID. */
            assert_eq!(ta % 2, 0);
            assert_eq!(fs, ta + 1);
            assert!(fs < chip::MAX_QIDS);
            assert!(!comp.contains(&ta) && !comp.contains(&fs));
            assert_eq!(fw::sksm_render_pair_of(ta), pair);
            for q in [ta, fs] {
                let bit = 1u64 << (q % 64);
                assert_eq!(*ok!(seen.get((q / 64) as usize)) & bit, 0);
                *ok!(seen.get_mut((q / 64) as usize)) |= bit;
            }
            /* The first 16 pairs keep the QIDs they had when they were the whole pool. */
            if pair < 16 {
                assert_eq!((ta, fs), (2 * pair, 2 * pair + 1));
            } else {
                assert!(ta >= 64);
            }
            /* PB descriptor (0x10 B) and render page pool descriptor (0x40 B on M5, 0x20 B on
             * G17P) slots fit their one-page tables and stay above the compute free lists
             * (`qid + 1` for QIDs below 64). */
            let pb_slot = 2 + pair as usize;
            let fl_slot = 129 + pair as usize;
            assert!((pb_slot + 1) * 0x10 <= chip::PAGE_SIZE);
            assert!((fl_slot + 1) * 0x40 <= chip::PAGE_SIZE);
            assert!(fl_slot > comp_end as usize);
        }
        let qids = seen[0].count_ones() + seen[1].count_ones();
        assert_eq!(qids, 2 * fw::SKSM_RENDER_GRAPH_SLOTS as u32);
    }

    #[test]
    fn test_sksm_render_checkout_prefers_warm() {
        /* `render_checkout_slot(in_use, warm, pooled)`: `warm` slots hold a warm graph, `pooled`
         * ones any graph, warm or shrunk to its retained set. An empty pool: the lowest free slot,
         * where the graph is then created. */
        assert_eq!(fw::render_checkout_slot(0, 0, 0), Some(0));
        assert_eq!(fw::render_checkout_slot(0b0111, 0, 0), Some(3));
        /* A warm graph is taken before a lower empty slot... */
        assert_eq!(fw::render_checkout_slot(0, 1 << 5, 1 << 5), Some(5));
        let two = (1 << 9) | (1 << 4);
        assert_eq!(fw::render_checkout_slot(0b0001, two, two), Some(4));
        /* ...but never one in a slot in use (a slot in use holds no pooled graph; a quarantined
         * graph keeps its slot in use). */
        assert_eq!(fw::render_checkout_slot(1 << 4, 1 << 4, 1 << 4), Some(0));
        /* A warm graph is taken before a lower shrunk one, and a shrunk one, whose bulk is then
         * re-created, before a lower empty slot. */
        assert_eq!(
            fw::render_checkout_slot(0, 1 << 6, (1 << 2) | (1 << 6)),
            Some(6)
        );
        assert_eq!(
            fw::render_checkout_slot(1 << 6, 1 << 6, (1 << 2) | (1 << 6)),
            Some(2)
        );
        assert_eq!(fw::render_checkout_slot(0b0001, 0, 1 << 3), Some(3));
        /* Every slot in use: ENOSPC; the last free slot is found, warm, shrunk or empty. */
        let all = u32::MAX >> (u32::BITS - fw::SKSM_RENDER_GRAPH_SLOTS as u32);
        assert_eq!(fw::render_checkout_slot(all, all, all), None);
        let last = fw::SKSM_RENDER_GRAPH_SLOTS as u32 - 1;
        let rest = all & !(1 << last);
        assert_eq!(fw::render_checkout_slot(rest, 0, 0), Some(last));
        assert_eq!(
            fw::render_checkout_slot(rest, 1 << last, 1 << last),
            Some(last)
        );
        assert_eq!(fw::render_checkout_slot(rest, 0, 1 << last), Some(last));
    }

    /// A checkout never waits for a FreeListRelease round trip: the quarantine is swept on the
    /// event work alone, which each event pass queues while a graph waits there that firmware's
    /// progress may let go (`fw::QuarantineWaiting`), as stock recycles a killed or quarantined
    /// queue on its event worker (`service_compute_pools`, g17/runtime/events.rs:848). The
    /// checkout takes a free slot as the pool is, and a claim always finds one: a quarantined
    /// graph keeps its slot and its claim until both go back.
    #[test]
    fn test_sksm_checkout_never_sweeps_quarantine() {
        use file::QuotaKind;
        /* Boot 5ac9ae5b, defer: a closed queue's render graph went to the quarantine, and the
         * next render's checkout ran its FreeListRelease first (up to 200 ms); that first render
         * took 2.2 ms. Here: slot 0's graph is quarantined undrained, keeping its slot and claim;
         * the event passes that follow queue the sweep. */
        let spec = ok!(chip::lookup_by_id(0x8140));
        let quota = ok!(file::FileQuota::new(spec));
        let waiting = fw::QuarantineWaiting::new();
        assert!(!waiting.sweep_due());
        let quarantined = ok!(quota.claim(QuotaKind::SksmRenderGraph));
        let mut in_use = 1u32;
        waiting.entered(false);
        assert!(waiting.sweep_due());
        /* The next client's claim and checkout: a free slot as the pool is, slot 0 untouched. */
        let next = ok!(quota.claim(QuotaKind::SksmRenderGraph));
        let slot = ok!(fw::render_checkout_slot(in_use, 0, 0));
        assert_eq!(slot, 1);
        in_use |= 1 << slot;
        /* The kill is acknowledged; the sweep lets the graph go: its slot, then its claim. */
        waiting.left(false);
        assert!(!waiting.sweep_due());
        in_use &= !1;
        drop(quarantined);
        drop(next);
        in_use &= !(1 << slot);
        assert_eq!(in_use, 0);
        /* A graph firmware did not take the FreeListRelease of stays until firmware stops:
         * event passes never queue a sweep for it alone. */
        waiting.entered(true);
        assert!(!waiting.sweep_due());
        waiting.entered(false);
        assert!(waiting.sweep_due());
        waiting.left(false);
        assert!(!waiting.sweep_due());
        waiting.left(true);
        assert!(!waiting.sweep_due());
        waiting.entered(false);
        waiting.clear();
        assert!(!waiting.sweep_due());

        /* With every other graph in the quarantine, each checkout takes the next free slot, and
         * one past the pool is refused (ENOSPC), never sweeping, as stock refuses a queue whose
         * render pairs do not fit. A process alone may claim past the pool. */
        let mut claims: KVec<file::QuotaClaim> = KVec::new();
        let mut in_use = 0u32;
        for _ in 0..fw::SKSM_RENDER_GRAPH_SLOTS {
            ok!(claims.push(ok!(quota.claim(QuotaKind::SksmRenderGraph)), GFP_KERNEL));
            let slot = ok!(fw::render_checkout_slot(in_use, 0, 0));
            in_use |= 1 << slot;
            if slot % 2 == 0 {
                waiting.entered(false);
            }
        }
        let all = u32::MAX >> (u32::BITS - fw::SKSM_RENDER_GRAPH_SLOTS as u32);
        assert_eq!(in_use, all);
        assert!(quota.claim(QuotaKind::SksmRenderGraph).is_ok());
        assert_eq!(fw::render_checkout_slot(in_use, 0, 0), None);
        assert!(waiting.sweep_due());
    }

    /// A pooled graph for the `IdlePool` tests: its retained set (a page whose address and
    /// content must survive the shrink; dropping it counts in `kept`), its bulk (dropping it
    /// counts in `bulk`), and whether firmware has finished with it.
    struct TestGraph<'a> {
        retained: KBox<TestRetained<'a>>,
        bulk: Option<TestBulk<'a>>,
        done: bool,
    }
    struct TestRetained<'a> {
        bytes: [u8; 64],
        drops: &'a core::sync::atomic::AtomicU32,
    }
    struct TestBulk<'a>(&'a core::sync::atomic::AtomicU32);
    impl Drop for TestRetained<'_> {
        fn drop(&mut self) {
            self.drops
                .fetch_add(1, core::sync::atomic::Ordering::Relaxed);
        }
    }
    impl Drop for TestBulk<'_> {
        fn drop(&mut self) {
            self.0.fetch_add(1, core::sync::atomic::Ordering::Relaxed);
        }
    }
    impl fw::PooledGraph for TestGraph<'_> {
        fn warm(&self) -> bool {
            self.bulk.is_some()
        }
        fn firmware_done(&self) -> bool {
            self.done
        }
        fn shrink(&mut self) {
            self.bulk = None;
        }
    }

    #[test]
    fn test_sksm_idle_shrink() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use fw::ShrinkStep::{Shrunk, Wait};
        use kernel::time::{Delta, Instant, Monotonic};

        let ms = Delta::from_millis;
        let (kept, bulks) = (AtomicU32::new(0), AtomicU32::new(0));
        let g = |done: bool| {
            Some(TestGraph {
                retained: Value::value(KBox::new(
                    TestRetained {
                        bytes: [0; 64],
                        drops: &kept,
                    },
                    GFP_KERNEL,
                ))?,
                bulk: Some(TestBulk(&bulks)),
                done,
            })
        };
        let t0 = Instant::<Monotonic>::now();

        /* Stock G16's idle time before its shrink. */
        assert_eq!(fw::SKSM_GRAPH_IDLE_SHRINK, ms(5000));

        /* An empty pool: nothing to free and nothing to wait for. */
        let mut pool = fw::IdlePool::<TestGraph<'_>, 8>::new();
        assert_eq!(pool.shrink_step(t0, 0), Wait(None));

        /* Graphs go back to slots 1, 2, 4 and 6. Before the idle time nothing is freed and the
         * shrink waits for the rest of it. */
        for i in [1, 2, 4, 6] {
            pool.put(i, ok!(g(true)), t0);
        }
        assert_eq!(pool.occupied(), 0b0101_0110);
        assert_eq!(pool.warm(), 0b0101_0110);
        assert_eq!(pool.shrink_step(t0 + ms(3000), 0), Wait(Some(ms(2000))));
        pool.put(7, ok!(g(true)), t0 + ms(4000));
        /* At 5 s the bulk of the graphs idle since t0 goes, one per step, all but the floor: the
         * lowest warm one, which the next checkout takes. Slot 7, back at 4 s, has 4 s left.
         * Every graph keeps its slot and its retained set. */
        let t5 = t0 + ms(5000);
        assert_eq!(pool.shrink_step(t5, 0), Shrunk(2));
        assert_eq!(pool.shrink_step(t5, 0), Shrunk(4));
        assert_eq!(pool.shrink_step(t5, 0), Shrunk(6));
        assert_eq!(pool.shrink_step(t5, 0), Wait(Some(ms(4000))));
        assert_eq!(pool.warm(), (1 << 1) | (1 << 7));
        assert_eq!(pool.occupied(), 0b1101_0110);
        assert_eq!(pool.shrink_step(t0 + ms(9000), 0), Shrunk(7));
        /* The floor stays warm however long it idles, and nothing is left to wait for. */
        assert_eq!(pool.shrink_step(t0 + ms(600_000), 0), Wait(None));
        assert_eq!(pool.warm(), 1 << 1);
        assert_eq!(pool.occupied(), 0b1101_0110);
        assert_eq!(
            fw::render_checkout_slot(0, pool.warm() as u32, pool.occupied() as u32),
            Some(1)
        );
        assert_eq!(bulks.load(Ordering::Relaxed), 4);
        assert_eq!(kept.load(Ordering::Relaxed), 0);

        /* A shrunk graph a checkout takes gets its bulk back and idles from when it goes back. */
        let mut out = ok!(pool.take(6));
        assert!(out.bulk.is_none());
        out.bulk = Some(TestBulk(&bulks));
        pool.put(6, out, t0 + ms(600_000));
        assert_eq!(pool.shrink_step(t0 + ms(600_001), 0), Wait(Some(ms(4999))));
        /* Teardown frees both warm graphs' bulk and every retained set. */
        pool.clear();
        assert_eq!(bulks.load(Ordering::Relaxed), 6);
        assert_eq!(kept.load(Ordering::Relaxed), 5);

        /* A checkout always wins over the shrink. */
        let mut pool = fw::IdlePool::<TestGraph<'_>, 8>::new();
        for i in [0, 1, 2] {
            pool.put(i, ok!(g(true)), t0);
        }
        /* A graph checked out is the queue's: no shrink step sees it again. */
        let out = pool.take(1);
        assert!(out.is_some());
        /* A slot held by a checkout (a render slot in use, a compute QID a queue holds) keeps its
         * graph warm however long it idles, and the floor is the lowest warm graph no checkout
         * holds. */
        let t10 = t0 + ms(10_000);
        assert_eq!(pool.shrink_step(t10, 1 << 0), Wait(None));
        assert_eq!(pool.warm(), (1 << 0) | (1 << 2));
        /* Once the holder lets go, slot 0 is the floor again and slot 2 shrinks. */
        assert_eq!(pool.shrink_step(t10, 0), Shrunk(2));
        assert_eq!(pool.shrink_step(t10, 0), Wait(None));
        /* The graph checked out goes back and idles from then on. */
        if let Some(out) = out {
            pool.put(1, out, t10);
        }
        assert_eq!(pool.shrink_step(t0 + ms(12_000), 0), Wait(Some(ms(3000))));
        assert_eq!(pool.shrink_step(t0 + ms(15_000), 0), Shrunk(1));
        assert_eq!(pool.warm(), 1 << 0);
        assert_eq!(pool.occupied(), 0b0111);

        /* A graph firmware has not finished with is never shrunk, nor waited for. */
        pool.put(3, ok!(g(false)), t0);
        assert_eq!(pool.shrink_step(t10, 0), Wait(None));
        assert_eq!(pool.warm(), (1 << 0) | (1 << 3));
        pool.clear();
        assert_eq!(bulks.load(Ordering::Relaxed), 6 + 4);
        assert_eq!(kept.load(Ordering::Relaxed), 5 + 4);
    }

    #[test]
    fn test_sksm_shrink_keeps_retained_set() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use fw::ShrinkStep::{Shrunk, Wait};
        use kernel::time::{Delta, Instant, Monotonic};
        use queue::{CompObj, RendObj};

        /* The shrink frees exactly the bulk of a graph's map table: a compute graph's USC pool,
         * and a render graph's per-render state, PB scratch and discard, TVB, target records,
         * TPC and USC pool. Kick rings, descriptors, compute queue state pages, the PB page list
         * and metrics stay with the QID or pair. */
        for m in queue::SKSM_COMPUTE_MAPS.iter() {
            assert_eq!(m.bulk, m.obj == CompObj::Pool);
        }
        for m in queue::SKSM_RENDER_MAPS.iter() {
            let kept = matches!(
                m.obj,
                RendObj::TaKickRing
                    | RendObj::FsKickRing
                    | RendObj::Descriptors
                    | RendObj::PbPageList
                    | RendObj::Metrics
            );
            assert_eq!(m.bulk, !kept);
        }
        /* The lower-table ranges the shrink unmaps, and a checkout maps again, are lower-table
         * ranges of the graph, and none of the retained set's: the PB page list's lower alias
         * stays, and the objects with their own lower alias are not in the lower table here. */
        for is_m5 in [false, true] {
            let check = |lower: &[(u64, u64)], bulk: &[(u64, u64)], kept: &[(u64, u64)]| {
                for (i, &(va, n)) in bulk.iter().enumerate() {
                    if n != 0 {
                        assert_eq!(*ok!(lower.get(i)), (va, n));
                    }
                }
                for &(kva, kn) in kept.iter().filter(|r| r.1 != 0) {
                    for &(va, n) in bulk.iter().filter(|r| r.1 != 0) {
                        assert!(kva + kn <= va || va + n <= kva);
                    }
                }
            };
            for qid in 32..64u32 {
                let lay = queue::SksmComputeLayout::new(is_m5, qid);
                let kept: KVec<(u64, u64)> = queue::SKSM_COMPUTE_MAPS
                    .iter()
                    .filter(|m| !m.bulk)
                    .map(|m| lay.range(m.obj))
                    .fold(KVec::new(), |mut v, r| {
                        ok!(v.push(r, GFP_KERNEL));
                        v
                    });
                assert_eq!(lay.bulk_lower_ranges(), lay.lower_ranges());
                check(&lay.lower_ranges(), &lay.bulk_lower_ranges(), &kept);
            }
            for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
                let lay = queue::SksmRenderLayout::new(cmd::PbLayout::new(is_m5, 24 << 30), pair);
                let kept: KVec<(u64, u64)> = queue::SKSM_RENDER_MAPS
                    .iter()
                    .filter(|m| !m.bulk)
                    .map(|m| lay.range(m.obj))
                    .fold(KVec::new(), |mut v, r| {
                        ok!(v.push(r, GFP_KERNEL));
                        v
                    });
                check(&lay.lower_ranges(), &lay.bulk_lower_ranges(), &kept);
                assert!(!lay
                    .bulk_lower_ranges()
                    .contains(&lay.range(RendObj::PbPageList)));
                assert!(lay.lower_ranges().contains(&lay.range(RendObj::PbPageList)));
            }
        }

        /* In the pool, a shrunk graph keeps its retained set, at the same address and with the
         * same content, and the next checkout gets that same set back with a new bulk. */
        let ms = Delta::from_millis;
        let (kept, bulks) = (AtomicU32::new(0), AtomicU32::new(0));
        let t0 = Instant::<Monotonic>::now();
        let mut pool = fw::IdlePool::<TestGraph<'_>, 4>::new();
        let mut addrs = [core::ptr::null::<TestRetained<'_>>(); 3];
        for (i, addr) in addrs.iter_mut().enumerate() {
            let mut bytes = [0u8; 64];
            for (k, b) in bytes.iter_mut().enumerate() {
                *b = (i * 64 + k) as u8;
            }
            let retained = ok!(KBox::new(
                TestRetained {
                    bytes,
                    drops: &kept,
                },
                GFP_KERNEL,
            ));
            *addr = &*retained;
            let graph = TestGraph {
                retained,
                bulk: Some(TestBulk(&bulks)),
                done: true,
            };
            pool.put(i, graph, t0);
        }
        let t5 = t0 + ms(5000);
        assert_eq!(pool.shrink_step(t5, 0), Shrunk(1));
        assert_eq!(pool.shrink_step(t5, 0), Shrunk(2));
        assert_eq!(pool.shrink_step(t5, 0), Wait(None));
        assert_eq!(bulks.load(Ordering::Relaxed), 2);
        assert_eq!(kept.load(Ordering::Relaxed), 0);
        for (i, &addr) in addrs.iter().enumerate() {
            let mut graph = ok!(pool.take(i));
            assert_eq!(graph.bulk.is_some(), i == 0);
            assert!(core::ptr::eq(&*graph.retained, addr));
            for (k, &b) in graph.retained.bytes.iter().enumerate() {
                assert_eq!(b, (i * 64 + k) as u8);
            }
            /* The checkout re-creates the bulk; the retained set is what it was. */
            if graph.bulk.is_none() {
                graph.bulk = Some(TestBulk(&bulks));
            }
            assert!(core::ptr::eq(&*graph.retained, addr));
            pool.put(i, graph, t5);
        }
        assert_eq!(pool.warm(), 0b0111);
        assert_eq!(kept.load(Ordering::Relaxed), 0);
        /* The shrink frees the bulk again, never the retained set, which goes only with the
         * device. */
        let t10 = t0 + ms(10_000);
        assert_eq!(pool.shrink_step(t10, 0), Shrunk(1));
        assert_eq!(pool.shrink_step(t10, 0), Shrunk(2));
        assert_eq!(kept.load(Ordering::Relaxed), 0);
        pool.clear();
        assert_eq!(bulks.load(Ordering::Relaxed), 5);
        assert_eq!(kept.load(Ordering::Relaxed), 3);
    }

    #[test]
    fn test_process_pool_shares() {
        use file::{may_take, share_reserve, QuotaKind};
        /* Stock `queue_share.rs`: half a pool always; more only while an eighth stays free for
         * the others or nobody else holds any; ASIDs always leave that eighth. */
        assert!(may_take(0, 31, 32, false));
        assert!(may_take(16, 16, 32, false));
        assert!(!may_take(16, 28, 32, false));
        assert!(may_take(16, 20, 32, false));
        assert!(may_take(27, 27, 32, true));
        assert!(!may_take(28, 28, 32, true));
        assert_eq!(share_reserve(20), 2);
        assert_eq!(share_reserve(4), 1);

        let spec = ok!(chip::lookup_by_id(0x8132));
        let quota = ok!(file::FileQuota::new(spec));
        let vms = quota.pool(QuotaKind::Vm);
        assert_eq!(vms as usize, spec.user_asid_count());
        assert_eq!(quota.pool(QuotaKind::Queue), chip::MAX_QUEUE_POOL);
        let mut held: KVec<file::QuotaClaim> = KVec::new();
        while let Ok(c) = quota.claim(QuotaKind::Vm) {
            ok!(held.push(c, GFP_KERNEL));
        }
        assert_eq!(held.len() as u32, vms - share_reserve(vms));
        assert_eq!(quota.held(QuotaKind::Vm), vms - share_reserve(vms));
        /* A claim handed on (as to a quarantine slot) keeps counting until it is dropped. */
        let quarantined = ok!(held.pop());
        assert_eq!(quota.claim(QuotaKind::Vm).err(), Some(ENOSPC));
        drop(quarantined);
        drop(ok!(quota.claim(QuotaKind::Vm)));
        drop(held);
        assert_eq!(quota.held(QuotaKind::Vm), 0);
        /* A process alone may hold a whole queue pool (the pool itself refuses more). */
        let mut queues: KVec<file::QuotaClaim> = KVec::new();
        for _ in 0..chip::MAX_QUEUE_POOL {
            ok!(queues.push(ok!(quota.claim(QuotaKind::Queue)), GFP_KERNEL));
        }
        /* A Classic render pair stays with its VM like an ASID: even alone, a process leaves
         * the reserve, so a compositor started later still gets one. */
        let pairs = quota.pool(QuotaKind::ClassicRenderPair);
        let mut held_pairs: KVec<file::QuotaClaim> = KVec::new();
        while let Ok(c) = quota.claim(QuotaKind::ClassicRenderPair) {
            ok!(held_pairs.push(c, GFP_KERNEL));
        }
        assert_eq!(held_pairs.len() as u32, pairs - share_reserve(pairs));
        assert!(QuotaKind::Vm.kept() && QuotaKind::ClassicRenderPair.kept());
        assert!(!QuotaKind::Queue.kept() && !QuotaKind::SksmRenderGraph.kept());
    }

    #[test]
    fn test_killed_sched_page_parked_per_context() {
        use crate::fw::{FwObj, KilledSchedPages, SKSM_COMP_QID_BASE};
        let page = |va: u64| {
            let mut p = FwObj::empty();
            p.gpu_va = va;
            p
        };
        let q = SKSM_COMP_QID_BASE;
        let mut k = KilledSchedPages::new();
        assert!(!k.holds_va(0x1000));
        /* A killed context's page stays until every QID its records named is bound elsewhere:
         * here a compute QID and a render pair's QID. */
        k.park((1u128 << q) | (1u128 << 2), page(0x1000));
        assert!(k.holds_va(0x1000));
        assert_eq!(k.killed_mask(), (1u128 << q) | (1u128 << 2));
        k.release(q);
        assert!(k.take_released().is_none());
        assert_eq!(k.killed_mask(), 1u128 << 2);
        k.release(2);
        assert_eq!(ok!(k.take_released()).gpu_va, 0x1000);
        assert!(k.take_released().is_none());
        assert!(!k.holds_va(0x1000));
        /* A QID out of range releases nothing. */
        k.park(1u128 << q, page(0x2000));
        k.release(u32::MAX);
        assert!(k.take_released().is_none());
        k.release(q);
        assert_eq!(ok!(k.take_released()).gpu_va, 0x2000);
    }

    #[test]
    fn test_killed_qid_last_resort() {
        let q = crate::fw::SKSM_COMP_QID_BASE;
        let qids = q..q + 4;
        let killed = (1u128 << q) | (1u128 << (q + 1));
        /* G17P: a clean free QID first, even past killed ones. */
        let empty = [0u64; 2];
        assert_eq!(
            crate::fw::pick_qid(&empty, qids.clone(), crate::fw::avoid_mask(killed, false)),
            Some(q + 2)
        );
        /* M5 installs the new page first: nothing is avoided. */
        assert_eq!(
            crate::fw::pick_qid(&empty, qids.clone(), crate::fw::avoid_mask(killed, true)),
            Some(q)
        );
        /* Only killed QIDs free: one of them, not ENOSPC. Compute QIDs sit in word 0. */
        assert!(q + 3 < 64);
        let busy = [(1u64 << (q + 2)) | (1u64 << (q + 3)), 0];
        assert_eq!(crate::fw::pick_qid(&busy, qids.clone(), killed), Some(q));
        /* Nothing free. */
        assert_eq!(crate::fw::pick_qid(&[u64::MAX; 2], qids, killed), None);
    }

    #[test]
    fn test_old_owner_stamps_never_retire_new_work() {
        /* A QID's next owner continues from the previous owner's last stamp (`stamp_base`) or,
         * on a fresh graph, starts at 0 over a zeroed stamp cell. Neither the previous owner's
         * last stamp nor a zeroed cell may retire the new owner's commands; only their own
         * stamps do. */
        for base in [0u64, 157, 0x00ff_fff0] {
            let slot = ok!(kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(32, base, core::ptr::null_mut()),
                GFP_KERNEL,
            ));
            let (_, s1) = ok!(slot.push(true));
            let (_, s2) = ok!(slot.push(true));
            assert_eq!(s1, base + 1);
            /* A fresh graph's cell reads 0; a pooled graph's holds its last owner's stamps. */
            let stale: [u64; 2] = if base == 0 {
                [0, 0x00ff_ffff]
            } else {
                [base, base - 1]
            };
            for st in stale {
                assert_eq!(slot.retire_hardirq(st & 0x00ff_ffff, 1), 0);
                assert_eq!(slot.in_flight(), 2);
            }
            assert_eq!(slot.retire_hardirq(s1 & 0x00ff_ffff, 1), 1);
            assert_eq!(slot.retire_hardirq(s2 & 0x00ff_ffff, 1), 1);
            assert_eq!(slot.in_flight(), 0);
        }
    }

    #[test]
    fn test_g17p_unexecuted_command_never_succeeds() {
        use fence::FwTimes;
        use kernel::dma_fence::RawDmaFence;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(32, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        /* G17P leaves a zero-length record for a command it retired without running it. */
        let render_skipped: [u64; 2] = [4000, 4000];
        let push = |t: FwTimes, compute: bool| {
            Value::value(slot.push_full(&mut Value::value(slot.prepare(compute))?, None, t))
        };
        let (f1, _) = ok!(push(FwTimes::G17pCompute([1000, 2000]), true));
        let (f2, _) = ok!(push(FwTimes::G17pCompute([3000, 3000]), true));
        let (f3, _) = ok!(push(FwTimes::G17pRender(render_skipped.as_ptr()), false));
        /* An M5 compute command whose completion record never came has no ticks: never judged. */
        let (f4, s4) = ok!(push(FwTimes::M5Compute([0; 2]), true));
        assert_eq!(slot.retire_hardirq(s4, 1), 4);
        // SAFETY: the fences are live; `error` is read after they signalled.
        unsafe {
            assert_eq!((*f1.raw()).error, 0);
            assert_eq!((*f2.raw()).error, ENODATA.to_errno());
            assert_eq!((*f3.raw()).error, ENODATA.to_errno());
            assert_eq!((*f4.raw()).error, 0);
        }
    }

    #[test]
    fn test_stamp_rollback_before_publish() {
        use kernel::dma_fence::RawDmaFence;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(9, 0x10, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (f1, s1) = ok!(slot.push(true));
        let (f2, s2) = ok!(slot.push(true));
        assert_eq!((s1, s2), (0x11, 0x12));
        /* Only the newest entry can be rolled back. */
        assert!(!slot.rollback(s1, ECANCELED));
        assert!(slot.rollback(s2, ECANCELED));
        assert!(shim::fence_is_signaled(f2.raw()));
        assert!(!shim::fence_is_signaled(f1.raw()));
        assert_eq!(slot.in_flight(), 1);
        /* The next submission reuses the stamp firmware never saw. */
        let (_f3, s3) = ok!(slot.push(true));
        assert_eq!(s3, 0x12);
        /* Firmware completing 0x12 now retires the real work, not the rolled-back entry. */
        assert_eq!(slot.retire_hardirq(0x12, 1), 2);
        assert!(!slot.rollback(s3, ECANCELED));
        assert_eq!(slot.in_flight(), 0);
    }

    #[test]
    fn test_fault_fails_only_the_named_entry() {
        use kernel::dma_fence::RawDmaFence;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(9, 0x10, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (f1, s1) = ok!(slot.push(true));
        let (f2, s2) = ok!(slot.push(true));
        let (f3, s3) = ok!(slot.push(true));
        /* Firmware reports the failed command by the stamp it would have stored. The command
         * before it may still run (a tiling error under the previous fragment pass): nothing
         * ends until that one's stamp arrives. */
        assert!(slot.fail_entry(s2, EIO));
        assert!(!shim::fence_is_signaled(f1.raw()));
        assert!(!shim::fence_is_signaled(f2.raw()));
        assert_eq!(slot.in_flight(), 3);
        /* Its predecessor's stamp retires it, then the failed command ends with the error. */
        assert_eq!(slot.retire_hardirq(s1, 1), 2);
        assert!(shim::fence_is_signaled(f1.raw()));
        assert!(shim::fence_is_signaled(f2.raw()));
        assert!(!shim::fence_is_signaled(f3.raw()));
        // SAFETY: the fences are live references.
        unsafe {
            assert_eq!((*f1.raw()).error, 0);
            assert_eq!((*f2.raw()).error, EIO.to_errno());
        }
        /* A later stamp still retires the work after it; an unknown stamp changes nothing. */
        assert!(!slot.fail_entry(s3 + 1, EIO));
        assert_eq!(slot.retire_hardirq(s3, 1), 1);
        assert_eq!(slot.in_flight(), 0);
        /* A failed entry keeps its error when everything is aborted. */
        let (f4, s4) = ok!(slot.push(true));
        assert!(slot.fail_entry(s4, EIO));
        assert!(shim::fence_is_signaled(f4.raw()));
        // SAFETY: the fence is a live reference.
        unsafe { assert_eq!((*f4.raw()).error, EIO.to_errno()) };
        let (f5, s5) = ok!(slot.push(true));
        let (f6, _) = ok!(slot.push(true));
        assert!(slot.fail_entry(s5 + 1, EIO));
        slot.abort_all(ECANCELED);
        // SAFETY: the fences are live references.
        unsafe {
            assert_eq!((*f5.raw()).error, ECANCELED.to_errno());
            assert_eq!((*f6.raw()).error, EIO.to_errno());
        }
    }

    /// A completed SKSM command charges its file the firmware ticks of its record, as stock
    /// `Client::add` (usage.rs): compute its pair, M5 render tiling and fragment, G17P render
    /// its whole pass to fragment. A stage firmware left unset charges nothing.
    #[test]
    fn test_fw_times_charge_engine_time() {
        use fence::{EngineTime, FwTimes, ENGINE_COMPUTE, ENGINE_RENDER, ENGINE_TILING};
        let freq = fence::COMMAND_TIMESTAMP_HZ;
        let ns =
            |ticks: u64| (ticks / freq) * 1_000_000_000 + (ticks % freq) * 1_000_000_000 / freq;
        let usage = ok!(kernel::sync::Arc::new(EngineTime::new(), GFP_KERNEL));
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(3, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        slot.set_usage(usage.clone());

        let comp: [u64; 2] = [1000, 1000 + freq];
        let m5: [u64; 4] = [5000, 5000 + freq / 2, 6000, 6000 + 3 * freq];
        let g17p: [u64; 2] = [9000, 9000 + freq / 4];
        let unset: [u64; 4] = [0, 77, 100, 200];
        let (_, _) =
            ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, FwTimes::M5Compute(comp),));
        let (_, _) = ok!(slot.push_full(
            &mut ok!(slot.prepare(false)),
            None,
            FwTimes::M5Render(m5.as_ptr()),
        ));
        let (_, _) = ok!(slot.push_full(
            &mut ok!(slot.prepare(false)),
            None,
            FwTimes::G17pRender(g17p.as_ptr()),
        ));
        let (_, _) = ok!(slot.push_full(
            &mut ok!(slot.prepare(false)),
            None,
            FwTimes::M5Render(unset.as_ptr()),
        ));
        /* Ends a quarter second after the M5 pass's fragment stage, which it overlaps. */
        let frag_end = 6000 + 3 * freq;
        let tail: [u64; 2] = [frag_end - freq / 2, frag_end + freq / 4];
        let (_, s5) = ok!(slot.push_full(
            &mut ok!(slot.prepare(false)),
            None,
            FwTimes::G17pRender(tail.as_ptr()),
        ));
        assert_eq!(slot.retire_hardirq(s5, 1), 5);

        /* One queue's overlapping stages count once (stock `Lane`): the G17P pass inside the
         * M5 fragment stage adds nothing, the last one only its part after it. */
        assert_eq!(usage.ns(ENGINE_COMPUTE), 1_000_000_000);
        assert_eq!(usage.ns(ENGINE_TILING), ns(freq / 2));
        assert_eq!(usage.ns(ENGINE_RENDER), 3_000_000_000 + ns(freq / 4));
    }

    /// An M5 render whose tiling end firmware did not write still charges its fragment stage, as
    /// stock charges each stage on its own (g17/completion.rs:1066-1074).
    #[test]
    fn test_render_stage_charged_alone() {
        use fence::{EngineTime, FwTimes, ENGINE_RENDER, ENGINE_TILING};
        let freq = fence::COMMAND_TIMESTAMP_HZ;
        let usage = ok!(kernel::sync::Arc::new(EngineTime::new(), GFP_KERNEL));
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(3, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        slot.set_usage(usage.clone());
        let ticks: [u64; 4] = [5000, 0, 6000, 6000 + freq];
        let (_, stamp) = ok!(slot.push_full(
            &mut ok!(slot.prepare(false)),
            None,
            FwTimes::M5Render(ticks.as_ptr()),
        ));
        assert_eq!(slot.retire_hardirq(stamp, 1), 1);
        assert_eq!(usage.ns(ENGINE_TILING), 0);
        assert_eq!(usage.ns(ENGINE_RENDER), 1_000_000_000);
    }

    /// A completed command's user timestamp cells (`FwTimes::user_ns`): each stage with its own
    /// start and end keeps its ticks, whatever the other stage has; a stage without them gets
    /// the retirement time, held in order with the other. An M5 render whose tiling end firmware
    /// did not write keeps its fragment span instead of a zero-length one, and its tiling start
    /// at or before the fragment start.
    #[test]
    fn test_user_timestamps_per_stage() {
        use fence::FwTimes;
        let freq = fence::COMMAND_TIMESTAMP_HZ;
        let ns = |t: u64| shim::counter_to_ns(t, freq);
        /* Each stage's start at or before its end; the tiling start at or before the fragment
         * start, the tiling end at or before the fragment end. */
        let ordered = |c: [u64; 4]| c[0] <= c[1] && c[2] <= c[3] && c[0] <= c[2] && c[1] <= c[3];
        let null = core::ptr::null();
        let (m5, classic, g17p) = (
            FwTimes::M5Render(null),
            FwTimes::ClassicRender(null.cast()),
            FwTimes::G17pRender(null),
        );
        /* A fragment pass of 2,400 ticks, 100 us at 24 MHz, retired 5 us after it ended. */
        let (ts, fs, fe) = (24_000_000 - 4_800, 24_000_000, 24_002_400);
        let retired = ns(fe) + 5_000;

        for render in [m5, classic] {
            /* Tiling end unwritten: the fragment cells keep their 100 us and the tiling start
             * its ticks, 200 us before, as Borealis spans a render from the tiling start to the
             * fragment end; the tiling end is the retirement time held at the fragment start. */
            let got = render.user_ns(Some(&[ts, 0, fs, fe]), retired);
            assert_eq!(got, [ns(ts), ns(fs), ns(fs), ns(fe)]);
            assert_eq!(got[3] - got[2], 100_000);
            assert_eq!(got[3] - got[0], 300_000);
            assert!(ordered(got));
            /* A retirement time between the tiling and fragment starts is the tiling end; one
             * before the tiling start (none read, 0) is held at that start. */
            let mid = ns(ts) + 1_000;
            let between = render.user_ns(Some(&[ts, 0, fs, fe]), mid);
            assert_eq!(between, [ns(ts), mid, ns(fs), ns(fe)]);
            assert!(ordered(between));
            let early = render.user_ns(Some(&[ts, 0, fs, fe]), 0);
            assert_eq!(early, [ns(ts), ns(ts), ns(fs), ns(fe)]);
            assert!(ordered(early));
            /* No tiling start, or one after the fragment start: the tiling stage is the
             * retirement time held at the fragment start, which stays before the fragment. */
            let fallback = [ns(fs), ns(fs), ns(fs), ns(fe)];
            for t in [[0, 0, fs, fe], [fs + 1, 0, fs, fe]] {
                let got = render.user_ns(Some(&t), retired);
                assert_eq!(got, fallback);
                assert!(ordered(got));
                let early = render.user_ns(Some(&t), 0);
                assert_eq!(early, [0, 0, ns(fs), ns(fe)]);
                assert!(ordered(early));
            }
            /* An inverted tiling pair whose start is the fragment start: the same cells. */
            let got = render.user_ns(Some(&[fs, ts, fs, fe]), retired);
            assert_eq!(got, fallback);
            assert!(ordered(got));

            /* Both stages written: every cell its own ticks, as before. */
            let te = fs - 1_200;
            let both = render.user_ns(Some(&[ts, te, fs, fe]), retired);
            assert_eq!(both, [ns(ts), ns(te), ns(fs), ns(fe)]);
            assert!(ordered(both));

            /* Fragment stage unwritten or inverted: the tiling cells keep their ticks; the
             * fragment stage is the retirement time, held at or after the tiling end. */
            for frag in [[0, 0], [fs, 0], [fe, fs]] {
                let got = render.user_ns(Some(&[ts, te, frag[0], frag[1]]), retired);
                assert_eq!(got, [ns(ts), ns(te), retired, retired]);
                assert!(ordered(got));
                let early = render.user_ns(Some(&[ts, te, frag[0], frag[1]]), 0);
                assert_eq!(early, [ns(ts), ns(te), ns(te), ns(te)]);
                assert!(ordered(early));
            }

            /* Neither stage, an inverted fragment pair beside an unwritten tiling stage, or no
             * record: the retirement time in every cell, as before. */
            for t in [[0, 0, 0, 0], [ts, 0, fe, fs], [0, 0, 0, fe]] {
                assert_eq!(render.user_ns(Some(&t), retired), [retired; 4]);
            }
            assert_eq!(render.user_ns(None, retired), [retired; 4]);
        }

        /* A G17P render is one pass, `[start, start, start, end]`: valid, every cell its ticks;
         * inverted or unstarted, the retirement time in every cell, as before. */
        assert_eq!(
            g17p.user_ns(Some(&[fs, fs, fs, fe]), retired),
            [ns(fs), ns(fs), ns(fs), ns(fe)]
        );
        assert_eq!(g17p.user_ns(Some(&[fe, fe, fe, fs]), retired), [retired; 4]);
        assert_eq!(g17p.user_ns(Some(&[0, 0, 0, fe]), retired), [retired; 4]);

        /* Compute has only its first stage, its two cells as before. */
        for comp in [
            FwTimes::M5Compute([0, 0]),
            FwTimes::G17pCompute([0, 0]),
            FwTimes::ClassicCompute(null.cast()),
        ] {
            let got = comp.user_ns(Some(&[fs, fe, 0, 0]), retired);
            assert_eq!([got[0], got[1]], [ns(fs), ns(fe)]);
            let got = comp.user_ns(Some(&[0, fe, 0, 0]), retired);
            assert_eq!([got[0], got[1]], [retired, retired]);
            let got = comp.user_ns(Some(&[fe, fs, 0, 0]), retired);
            assert_eq!([got[0], got[1]], [retired, retired]);
        }
        assert_eq!(FwTimes::None.user_ns(None, retired), [retired; 4]);
    }

    /// Firmware ticks (24 MHz) and the CPU counter (CNTFRQ, 1 GHz on M5) both reach userspace in
    /// ns, so a timestamp query and GET_TIME read the same clock.
    #[test]
    fn test_timestamps_in_ns() {
        let hz = fence::COMMAND_TIMESTAMP_HZ;
        assert_eq!(shim::counter_to_ns(hz, hz), 1_000_000_000);
        assert_eq!(shim::counter_to_ns(hz / 24, hz), 41_666_666);
        assert_eq!(
            shim::counter_to_ns(1_000_000_123, 1_000_000_000),
            1_000_000_123
        );
        /* The same instant, 150 s after the counter started, from either side. */
        assert_eq!(
            shim::counter_to_ns(150 * hz, hz),
            shim::counter_to_ns(150 * 1_000_000_000, 1_000_000_000)
        );
        /* A counter many years in does not overflow. */
        assert_eq!(
            shim::counter_to_ns(u64::MAX / 2, 1_000_000_000),
            u64::MAX / 2
        );
        assert_eq!(shim::counter_to_ns(5, 0), 0);
    }

    /// A Classic root's binding generation names its incarnation, never 0 once bound and wrapping
    /// from 255 to 1; another VM taking the ASID makes a new incarnation, except that on M4 one no
    /// command reached firmware with is kept (stock mmu.rs:278-285, 4350-4377).
    #[test]
    fn test_binding_generation() {
        use crate::uat::{binding_wire_generation as wire, next_binding_incarnation as next};
        assert_eq!(wire(0), 0);
        assert_eq!(wire(1), 1);
        assert_eq!(wire(2), 2);
        assert_eq!(wire(255), 255);
        assert_eq!(wire(256), 1);
        assert_eq!(wire(510), 255);
        assert_eq!(wire(511), 1);
        for m4 in [false, true] {
            assert_eq!(next(0, false, m4), 1);
            assert_eq!(next(1, true, m4), 2);
            assert_eq!(next(255, true, m4), 256);
        }
        assert_eq!(next(1, false, true), 1);
        assert_eq!(next(1, false, false), 2);
    }

    /// An ASID's reuse generation counts its VMs, and is never 0 on M5 (stock mmu.rs:4490-4499).
    #[test]
    fn test_asid_generation() {
        use crate::uat::next_asid_generation;
        assert_eq!(next_asid_generation(0, true), 1);
        assert_eq!(next_asid_generation(7, true), 8);
        assert_eq!(next_asid_generation(255, true), 1);
        assert_eq!(next_asid_generation(0, false), 1);
        assert_eq!(next_asid_generation(255, false), 0);
    }

    /// Every render takes two new object IDs, fragment first, after its graph's (stock
    /// g17/ids.rs:41-56).
    #[test]
    fn test_render_object_ids() {
        let graph = ok!(cmd::render_graph_object());
        let (ta, fs) = ok!(cmd::render_object_ids(graph));
        let (ta2, fs2) = ok!(cmd::render_object_ids(graph));
        assert_eq!([ta >> 32, fs >> 32, ta2 >> 32], [u64::from(graph); 3]);
        assert_eq!(ta & 0xffff_ffff, (fs & 0xffff_ffff) + 1);
        assert!((fs & 0xffff_ffff) > u64::from(graph));
        assert!(fs2 > ta);
        assert_eq!(ta2, fs2 + 1);
        assert!(cmd::render_object_ids(0).is_none());
    }

    /// A submission's renders share a WorkNode by stock's rule (g17/queue/mod.rs:32-48, and its
    /// test at 2111-2120): up to an eighth of the render depth, splitting after a host-timestamp
    /// writer and before a compute command that may access queries.
    #[test]
    fn test_wn_share_rule() {
        use crate::queue::{wn_batch_limit, wn_split_before};
        assert_eq!(wn_batch_limit(true), 8);
        assert_eq!(wn_batch_limit(false), 4);
        assert!(!wn_split_before(0, 8, true, true));
        assert!(!wn_split_before(7, 8, false, false));
        assert!(wn_split_before(8, 8, false, false));
        assert!(wn_split_before(1, 8, true, false));
        assert!(wn_split_before(1, 8, false, true));
    }

    /// A compute command that may access queries waits on the host only for the newest command
    /// of each channel or pair whose timestamps the host has not written, not for the newest
    /// command in flight there: that one's fence signals after its timestamps and every earlier
    /// command's are written. With none pending its queue's flag goes; without a barrier on that
    /// engine the command goes on.
    #[test]
    fn test_ts_barrier_waits_for_the_writer() {
        use fence::FwTimes;
        use kernel::dma_fence::{Fence, RawDmaFence};
        use queue::{ts_barrier, TsBarrier};
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(50, 0, core::ptr::null_mut()),
            GFP_KERNEL
        ));
        let push = |ts: bool| {
            let mut prep = Value::value(slot.prepare(false))?;
            let cells = if ts {
                Some(Value::value(fence::TsDropNode::new(KVec::new()))?)
            } else {
                None
            };
            Value::value(slot.push_full(&mut prep, cells, FwTimes::None))
        };
        let same = |a: &Option<Fence>, b: &Fence| a.as_ref().is_some_and(|a| a.raw() == b.raw());
        let waits_for = |prior: bool, w: &[Option<Fence>], f: &Fence| matches!(ts_barrier(prior, w), TsBarrier::Wait(x) if x.raw() == f.raw());
        assert!(slot.host_timestamps_writer().is_none());
        /* A, B writing timestamps, C: the barrier waits for B, not for C. */
        let (_a, a) = ok!(push(false));
        let (fb, b) = ok!(push(true));
        let (fc, _c) = ok!(push(false));
        let w = slot.host_timestamps_writer();
        assert!(same(&w, &fb));
        assert!(same(&slot.latest_pending(), &fc));
        assert!(waits_for(true, core::slice::from_ref(&w), &fb));
        assert!(matches!(ts_barrier(false, &[w]), TsBarrier::Pass));
        assert_eq!(slot.retire_hardirq(a, 0), 1);
        assert!(same(&slot.host_timestamps_writer(), &fb));
        /* B retired, its timestamps written: nothing to wait for, C still in flight. */
        assert_eq!(slot.retire_hardirq(b, 0), 1);
        assert!(slot.host_timestamps_writer().is_none());
        assert!(matches!(ts_barrier(true, &[None]), TsBarrier::Clear));
        assert!(same(&slot.latest_pending(), &fc));
        /* Two writers: the newest; once it retired, none. */
        let (_fd, d) = ok!(push(true));
        let (fe, e) = ok!(push(true));
        let (ff, _f) = ok!(push(false));
        assert!(same(&slot.host_timestamps_writer(), &fe));
        assert_eq!(slot.retire_hardirq(d, 0), 2);
        assert!(same(&slot.host_timestamps_writer(), &fe));
        assert_eq!(slot.retire_hardirq(e, 0), 1);
        assert!(slot.host_timestamps_writer().is_none());
        /* Over pairs or channels: the first writer still pending (B and C have retired). */
        let writers = [None, Some(fb.clone()), Some(ff.clone())];
        assert!(waits_for(true, &writers, &ff));
        assert!(matches!(
            ts_barrier(true, &[None, Some(fb.clone()), Some(fc.clone())]),
            TsBarrier::Clear
        ));
        /* A recovery ends them all without timestamps: nothing pending. */
        let (_fg, _g) = ok!(push(true));
        slot.abort_all(EIO);
        assert!(slot.host_timestamps_writer().is_none());
        /* A writer taken for a replay: the newest pending command stands in, as before. */
        let (_fh, _h) = ok!(push(true));
        let mut parked: KVec<fence::Parked> = KVec::new();
        ok!(parked.reserve(fence::STAMP_RING_SIZE, GFP_KERNEL));
        slot.take_set(&mut parked);
        assert_eq!(parked.len(), 1);
        assert!(slot.host_timestamps_writer().is_none());
        let (fi, _i) = ok!(push(false));
        assert!(same(&slot.host_timestamps_writer(), &fi));
        slot.abort_all(EIO);
        for p in parked.iter() {
            p.fence.set_error(EIO);
            p.fence.signal();
        }
    }

    /// fdinfo's state frequency, as stock reads it (`g17/telemetry.rs`, `g17/stats.rs`): a 0x1b
    /// report names the state in words 1 and 3, gated cores run at no state, and a stale state
    /// gives no current frequency.
    #[test]
    fn test_m5_state_frequency() {
        use crate::fw::{pstate_report, state_frequency, PSTATE_GATED, PSTATE_STALE, PSTATE_VALID};
        let mhz = &crate::chip::M5_STATE_MHZ[..];
        assert_eq!(pstate_report([0x1b, 13, 13], 13), Some(Some(13)));
        assert_eq!(pstate_report([0x1b, 13, 12], 13), Some(None));
        assert_eq!(pstate_report([0x1b, 0, 0], 13), Some(None));
        assert_eq!(pstate_report([0x1b, 14, 14], 13), Some(None));
        assert_eq!(pstate_report([0x19, 13, 13], 13), None);
        let max = 1_620_000_000;
        let valid = PSTATE_VALID << 8;
        assert_eq!(state_frequency(mhz, valid | 13), Some((Some(max), max)));
        assert_eq!(
            state_frequency(mhz, valid | 1),
            Some((Some(338_000_000), max))
        );
        assert_eq!(
            state_frequency(mhz, (PSTATE_STALE << 8) | 13),
            Some((None, max))
        );
        assert_eq!(state_frequency(mhz, 0), Some((None, max)));
        let gated = (PSTATE_STALE << 8) | 13 | PSTATE_GATED;
        assert_eq!(state_frequency(mhz, gated), Some((Some(0), max)));
        assert_eq!(state_frequency(&[0; 14], valid | 13), None);
    }

    /// An M5 compute command gets its ticks from the completion record that names its kick (the
    /// low 40 bits of its timestamp), not from another command's.
    #[test]
    fn test_m5_compute_record_ticks() {
        use fence::{EngineTime, FwTimes, ENGINE_COMPUTE};
        let freq = fence::COMMAND_TIMESTAMP_HZ;
        let usage = ok!(kernel::sync::Arc::new(EngineTime::new(), GFP_KERNEL));
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(33, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        slot.set_usage(usage.clone());
        let push = || {
            Value::value(slot.push_full(
                &mut Value::value(slot.prepare(true))?,
                None,
                FwTimes::M5Compute([0; 2]),
            ))
        };
        let (_, s1) = ok!(push());
        slot.set_kick(s1, 0x100_0000_0005);
        let (_, s2) = ok!(push());
        slot.set_kick(s2, 0x100_0000_0006);
        /* A stamp that covers a command without its record has the whole ring read
         * (`Firmware::fold_compute_records`, stock `resync_compute_completions`). */
        let hw = |s: u64| s & 0x00ff_ffff;
        assert!(slot.awaits_compute_record(hw(s2)));
        /* A record for a kick no pending command has changes nothing. */
        slot.note_compute_record(0x7, 10, 20);
        slot.note_compute_record(0x6, 1000 + freq, 1000 + 2 * freq);
        assert!(slot.awaits_compute_record(hw(s2)));
        assert!(!slot.awaits_compute_record(hw(s1) - 1));
        slot.note_compute_record(0x5, 1000, 1000 + freq / 2);
        assert!(!slot.awaits_compute_record(hw(s2)));
        assert_eq!(slot.retire_hardirq(s2, 1), 2);
        /* Back-to-back kicks of one queue: half a second, then a whole one. */
        assert_eq!(usage.ns(ENGINE_COMPUTE), 1_500_000_000);

        /* G17P compute takes its ticks from the same ring. */
        let g17p = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(34, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (_, s3) = ok!(g17p.push_full(
            &mut ok!(g17p.prepare(true)),
            None,
            FwTimes::G17pCompute([0; 2]),
        ));
        g17p.set_kick(s3, 0x200_0000_0009);
        assert!(g17p.awaits_compute_record(hw(s3)));
        g17p.note_compute_record(0x9, 2000, 2000 + freq);
        assert!(!g17p.awaits_compute_record(hw(s3)));

        /* A record that comes after its command retired still charges the busy time. */
        let late_usage = ok!(kernel::sync::Arc::new(EngineTime::new(), GFP_KERNEL));
        g17p.set_usage(late_usage.clone());
        let (_, s4) = ok!(g17p.push_full(
            &mut ok!(g17p.prepare(true)),
            None,
            FwTimes::G17pCompute([0; 2]),
        ));
        g17p.set_kick(s4, 0x200_0000_000a);
        assert_eq!(g17p.retire_hardirq(hw(s4), 1), 2);
        assert_eq!(late_usage.ns(ENGINE_COMPUTE), 1_000_000_000);
        g17p.note_compute_record(0xa, 2000 + 2 * freq, 2000 + 2 * freq + freq / 4);
        assert_eq!(late_usage.ns(ENGINE_COMPUTE), 1_250_000_000);
        /* Only once. */
        g17p.note_compute_record(0xa, 2000 + 2 * freq, 2000 + 2 * freq + freq / 4);
        assert_eq!(late_usage.ns(ENGINE_COMPUTE), 1_250_000_000);
    }

    /// Classic ticks as stock reads them: a compute's `[start, end]` 4-byte aligned in its work
    /// (g16/poll.rs:1057-1084), a render's TA pair and, 0x20 on, its FS pair (g16/poll.rs:2125).
    #[test]
    fn test_classic_fw_times_charge_engine_time() {
        use fence::{EngineTime, FwTimes, ENGINE_COMPUTE, ENGINE_RENDER, ENGINE_TILING};
        let freq = fence::COMMAND_TIMESTAMP_HZ;
        let usage = ok!(kernel::sync::Arc::new(EngineTime::new(), GFP_KERNEL));
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(3, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        slot.set_usage(usage.clone());

        /* Compute: start and end at a 4-byte aligned address, written in u32 halves. */
        let mut work = [0u32; 8];
        let (start, end) = (0x1_0000_1000u64, 0x1_0000_1000u64 + 2 * freq);
        work[1] = start as u32;
        work[2] = (start >> 32) as u32;
        work[3] = end as u32;
        work[4] = (end >> 32) as u32;
        let p = work.as_ptr().cast::<u8>().wrapping_add(4);
        let (_, _) = ok!(slot.push_full(
            &mut ok!(slot.prepare(true)),
            None,
            FwTimes::ClassicCompute(p),
        ));
        /* Render: TA at +0, FS at +0x20, the words between not ticks. */
        let pass: [u64; 6] = [100, 100 + freq, 7, 7, 200 + freq, 200 + 4 * freq];
        let (_, last) = ok!(slot.push_full(
            &mut ok!(slot.prepare(false)),
            None,
            FwTimes::ClassicRender(pass.as_ptr().cast()),
        ));
        assert_eq!(slot.retire_hardirq(last, 1), 2);
        assert_eq!(usage.ns(ENGINE_COMPUTE), 2_000_000_000);
        assert_eq!(usage.ns(ENGINE_TILING), 1_000_000_000);
        assert_eq!(usage.ns(ENGINE_RENDER), 3_000_000_000);
    }

    /// Mirrors stock g17/fw/channels.rs `a_compute_fault_names_its_queue_and_stamp`,
    /// `an_unrecognized_type_7_layout_stays_unknown` and
    /// `v25g83_does_not_accept_an_unqualified_fault_witness` (words after the tag), with M5
    /// reading the 25G83 channel error.
    #[test]
    fn test_sksm_event7_decode() {
        use abi::SksmEvent7;
        let fault = [1, 2, 0x39, 0x300, 0xffff_fc00, 1];
        assert_eq!(
            abi::decode_sksm_event7(&fault, false),
            SksmEvent7::ComputeFault {
                qid: 0x39,
                stamp: 0x300
            }
        );
        assert_eq!(
            abi::decode_sksm_event7(&fault, true),
            SksmEvent7::ChannelError {
                class: 1,
                engine: abi::ENGINE_COMPUTE,
                qid: 0x39,
                stamp: 0x300
            }
        );
        assert_eq!(
            abi::decode_sksm_event7(&[0, 1, 46, 0x301], true),
            SksmEvent7::ChannelError {
                class: 0,
                engine: 1, /* fragment */
                qid: 46,
                stamp: 0x301
            }
        );
        for m5 in [false, true] {
            assert_eq!(
                abi::decode_sksm_event7(&[1, 2, 128, 0x300], m5),
                SksmEvent7::Unknown
            );
            assert_eq!(abi::decode_sksm_event7(&[1, 2], m5), SksmEvent7::Unknown);
        }
        assert_eq!(
            abi::decode_sksm_event7(&[1, 2, 9, 0x301], false),
            SksmEvent7::Unknown
        );
        assert_eq!(
            abi::decode_sksm_event7(&[5, 0, 1, 0x301], true),
            SksmEvent7::Unknown
        );
        assert_eq!(
            abi::decode_sksm_event7(&[0, 3, 1, 0x301], true),
            SksmEvent7::Unknown
        );
    }

    fn render_target(
        w: u32,
        h: u32,
        layers: u16,
        utile: u8,
        few: bool,
    ) -> uapi::drm_aurora_pkt_render {
        uapi::drm_aurora_pkt_render {
            width_px: w,
            height_px: h,
            layers,
            samples: 1,
            utile_width_px: utile,
            utile_height_px: utile,
            render_flags: if few {
                uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES
            } else {
                0
            },
            ..Default::default()
        }
    }

    #[test]
    fn test_sksm_target_layout() {
        use target::{SksmTargetLayout, TpcGeometry, DEFAULT_RECORD_STRIDE, M5_SEGMENTS};
        /* Tile map 80 and TPC 128 x clusters bytes per utile and layer, U = macro tiles x utiles
         * per tile x layers (stock `Layout::new`), on the two-cluster M5 Pro. */
        for (w, h, layers, utile, u) in [
            (2976u32, 1872u32, 1u16, 16u8, 1536u64),
            (3840, 2160, 1, 16, 2560),
            (4096, 4096, 1, 16, 4096),
            (4096, 4096, 4, 32, 4096),
            (8192, 8192, 1, 32, 4096),
            (16384, 16384, 1, 32, 16384),
            (16384, 16384, 32, 32, 524288),
        ] {
            let l = SksmTargetLayout::new(&render_target(w, h, layers, utile, false), 2);
            assert_eq!(l.tilemap, 80 * u);
            assert_eq!(l.tpc, 128 * 2 * u);
            assert_eq!(l.layer_off, target::align_up(80 * u, 0x1000));
            assert_eq!(l.heap_off, l.layer_off + if layers > 1 { 0x100 } else { 0 });
            assert_eq!(l.record, l.heap_off + 0x200);
            assert_eq!(l.segment, l.tilemap);
        }
        /* The swapchain fits the default records (97 % of 128 KiB); 4K does not. */
        let swap = SksmTargetLayout::new(&render_target(2976, 1872, 1, 16, false), 2);
        assert_eq!(
            (swap.tilemap, swap.record, swap.tpc),
            (0x1_e000, 0x1_e200, 0x6_0000)
        );
        assert!(TpcGeometry::default_for(true).holds(&swap, true));
        assert!(TpcGeometry::default_for(false).holds(&swap, false));
        let uhd = SksmTargetLayout::new(&render_target(3840, 2160, 1, 16, false), 2);
        assert!(uhd.record > DEFAULT_RECORD_STRIDE);
        /* One cluster group (few primitives, or one cluster) names no segment slices. */
        let few = SksmTargetLayout::new(&render_target(3840, 2160, 1, 16, true), 2);
        assert_eq!((few.segment, few.tpc), (0, uhd.tpc));
        assert_eq!(
            SksmTargetLayout::new(&render_target(3840, 2160, 1, 16, false), 1).segment,
            0
        );
        /* Vulkan's largest framebuffer saturates instead of wrapping. */
        let max = SksmTargetLayout::new(&render_target(u32::MAX, u32::MAX, u16::MAX, 16, false), 8);
        assert_eq!(
            (max.tilemap, max.tpc, max.record),
            (u64::MAX, u64::MAX, u64::MAX)
        );
        assert!(!TpcGeometry::default_for(true).holds(&max, true));

        /* The default TPC objects keep their sizes and slice offsets. */
        let m5 = TpcGeometry::default_for(true);
        assert_eq!(m5.bytes(true), 0xa4_0000);
        assert_eq!(
            m5.gtp_va(0x10_0250_0000, true),
            [
                0x10_0250_0000,
                0x10_0270_0000,
                0x10_02f0_0000,
                0,
                0x10_02f0_4000,
                0x10_02f0_8000,
                0x10_02f0_c000,
                0x10_02f1_0000,
            ]
        );
        let g17p = TpcGeometry::default_for(false);
        assert_eq!(g17p.bytes(false), 0x20_0000);
        assert_eq!(
            g17p.gtp_va(0x10_0250_0000, false),
            [0x10_0250_0000, 0, 0, 0, 0, 0, 0, 0]
        );

        /* Stock M5 slice sizes (`TargetSlices::new`, 64 segments, an 8 MiB parameter buffer of
         * 32 KiB pages) fit the fixed slots after the segment tile maps for every cluster group
         * count, with their alignments. */
        let pages = (16u64 * 0x8_0000).div_ceil(0x8000);
        for kind in [2u64, 4, 8] {
            let sizes = [
                (2usize, 0x100 * M5_SEGMENTS, 0x100u64),
                (4, kind * 0x300 + 0x680, 0x40),
                (5, kind * 0x5c0, 0x40),
                (6, (pages.div_ceil(0x1800) + 1) * 8 * M5_SEGMENTS, 0x80),
                (7, 0x80, 0x40),
            ];
            let gtp = m5.gtp_va(0, true);
            let end = m5.bytes(true);
            for (i, size, align) in sizes {
                let next = (*ok!(gtp.get(i + 1..)))
                    .iter()
                    .copied()
                    .find(|&v| v != 0)
                    .unwrap_or(end);
                assert_eq!(*ok!(gtp.get(i)) % align, 0);
                assert!(*ok!(gtp.get(i)) + size <= next);
            }
        }
    }

    #[test]
    fn test_m5_record_clear_range() {
        let layout = target::SksmTargetLayout::new(&render_target(32, 32, 1, 32, false), 2);
        let clear = |m5, slot, stride, bytes| layout.clear_range(m5, slot, stride, bytes);
        assert_eq!(clear(true, 1, 0x8000, 0xc000), Some(0x8000..0xc000));
        assert_eq!(clear(false, 1, 0x8000, 0xc000), Some(0x8000..0x9200));
        assert_eq!(clear(true, 1, 0x8000, 0xbfff), None);
        assert_eq!(clear(true, 0, 0x2000, 0x8000), None);
        assert_eq!(clear(true, usize::MAX, 0x4000, usize::MAX), None);
    }

    #[test]
    fn test_sksm_target_growth() {
        use target::{
            plan_growth, stamp_passed, target_arena_end, target_arena_start, Growth,
            SksmTargetLayout, TpcGeometry, VaArena, DEFAULT_RECORD_STRIDE,
        };
        /* M5's 64 MiB slices leave its arena from 0x10_8200_0000, G17P's 32 MiB ones from
         * 0x10_4200_0000. */
        let m5_arena = target_arena_end(true, false) - target_arena_start(true, false);
        let neo_arena = target_arena_end(false, false) - target_arena_start(false, false);
        assert_eq!((m5_arena, neo_arena), (0x7e00_0000, 0x3e00_0000));
        let j700_272_arena = target_arena_end(true, true) - target_arena_start(true, true);
        assert_eq!(j700_272_arena, 0x1200_0000);
        let def_m5 = TpcGeometry::default_for(true);
        let def_neo = TpcGeometry::default_for(false);
        let layout = |w, h, layers, utile, clusters| {
            SksmTargetLayout::new(&render_target(w, h, layers, utile, false), clusters)
        };

        /* The swapchain needs nothing grown. */
        let swap = layout(2976, 1872, 1, 16, 2);
        assert_eq!(swap.record_stride(), DEFAULT_RECORD_STRIDE);
        assert_eq!(
            plan_growth(DEFAULT_RECORD_STRIDE, &def_m5, &swap, true, m5_arena),
            Ok(Growth::default())
        );
        assert_eq!(
            plan_growth(DEFAULT_RECORD_STRIDE, &def_neo, &swap, false, neo_arena),
            Ok(Growth::default())
        );

        /* 4K at 16x16 utiles: records grow on both; on M5 the segment tile maps grow, not the
         * TPC. */
        let uhd = layout(3840, 2160, 1, 16, 2);
        let grown = TpcGeometry {
            tpc: 0x20_0000,
            segment: 0x3_2000,
        };
        let g = ok!(plan_growth(
            DEFAULT_RECORD_STRIDE,
            &def_m5,
            &uhd,
            true,
            m5_arena
        ));
        assert_eq!(
            g,
            Growth {
                stride: Some(0x3_4000),
                geometry: Some(grown)
            }
        );
        /* A record per render slot: 64 on M5. */
        assert_eq!(g.bytes(true), 64 * 0x3_4000 + 0xec_0000);
        assert_eq!(
            plan_growth(DEFAULT_RECORD_STRIDE, &def_neo, &uhd, false, neo_arena),
            Ok(Growth {
                stride: Some(0x3_4000),
                geometry: None
            })
        );

        /* Grown objects keep what they held: a smaller target needs nothing, and a 4096^2 x 4
         * shadow cascade grows only what it needs more of. */
        assert_eq!(
            plan_growth(0x3_4000, &grown, &swap, true, m5_arena),
            Ok(Growth::default())
        );
        let cascade = layout(4096, 4096, 4, 32, 2);
        assert_eq!((cascade.record, cascade.tpc), (0x5_0300, 0x10_0000));
        assert_eq!(
            plan_growth(0x3_4000, &grown, &cascade, true, m5_arena),
            Ok(Growth {
                stride: Some(0x5_4000),
                geometry: Some(TpcGeometry {
                    tpc: 0x20_0000,
                    segment: 0x5_0000
                }),
            })
        );

        /* 16384^2 at 32x32 utiles (stock point_size_10000-class targets) grows both. */
        let big = layout(16384, 16384, 1, 32, 2);
        let g = ok!(plan_growth(
            DEFAULT_RECORD_STRIDE,
            &def_m5,
            &big,
            true,
            m5_arena
        ));
        assert_eq!(
            g.geometry,
            Some(TpcGeometry {
                tpc: 0x40_0000,
                segment: 0x14_0000
            })
        );
        assert!(g.bytes(true) < m5_arena);
        assert_eq!(
            plan_growth(
                DEFAULT_RECORD_STRIDE,
                &def_neo,
                &layout(16384, 16384, 1, 16, 1),
                false,
                neo_arena
            ),
            Ok(Growth {
                stride: Some(0x50_4000),
                geometry: Some(TpcGeometry {
                    tpc: 0x80_0000,
                    segment: 0
                }),
            })
        );

        /* G17P refuses past stock's record and TPC limits (stock's own test target). */
        let layered = layout(16384, 16384, 2, 16, 2);
        assert_eq!(
            plan_growth(DEFAULT_RECORD_STRIDE, &def_neo, &layered, false, neo_arena),
            Err(E2BIG)
        );
        assert!(plan_growth(DEFAULT_RECORD_STRIDE, &def_m5, &layered, true, m5_arena).is_ok());
        /* Vulkan's largest framebuffer fits no arena. */
        let max = layout(16384, 16384, 2048, 16, 2);
        assert_eq!(
            plan_growth(DEFAULT_RECORD_STRIDE, &def_m5, &max, true, m5_arena),
            Err(E2BIG)
        );
        /* vkd3d's attachmentless 16384^2 pass, which hk clamps to 32 layers: 320 MiB of records
         * and a 2688 MiB TPC object, more than the 2 GiB arena. Stock refuses it too, since a
         * render pair of 64 records needs more than its compact window
         * (m5_render_submission.rs:186-203). */
        let vkd3d = layout(16384, 16384, 32, 32, 2);
        assert_eq!(
            plan_growth(DEFAULT_RECORD_STRIDE, &def_m5, &vkd3d, true, m5_arena),
            Err(E2BIG)
        );
        /* Each M5 VM's own window holds the largest target that fits, where the device-wide
         * arena held one for the whole device: both windows place it at their start, and
         * neither has the whole arena left after it. */
        let big_bytes = ok!(plan_growth(
            DEFAULT_RECORD_STRIDE,
            &def_m5,
            &big,
            true,
            m5_arena
        ))
        .bytes(true);
        let mut windows = [
            VaArena::new(
                target_arena_start(true, false),
                target_arena_end(true, false),
            ),
            VaArena::new(
                target_arena_start(true, false),
                target_arena_end(true, false),
            ),
        ];
        for w in windows.iter_mut() {
            assert_eq!(
                w.alloc(big_bytes, chip::PAGE_SIZE as u64),
                Ok(target_arena_start(true, false))
            );
            assert_eq!(w.alloc(m5_arena, chip::PAGE_SIZE as u64), Err(ENOMEM));
        }

        /* Firmware stamps compare modulo 2^32. */
        let stamp_passed = |raw, target| stamp_passed(raw, target, false);
        assert!(stamp_passed(0x100, 0x100));
        assert!(stamp_passed(0x200, 0x100));
        assert!(!stamp_passed(0x100, 0x200));
        assert!(stamp_passed(0x100, 0xffff_ff00));
        assert!(!stamp_passed(0xffff_ff00, 0x100));

        /* First fit, ranges given back, no overlap. */
        let base = target_arena_start(true, false);
        let mut a = VaArena::new(base, base + 0x10_0000);
        assert_eq!(a.bytes(), 0x10_0000);
        let pg = chip::PAGE_SIZE as u64;
        let x = ok!(a.alloc(0x1_0000, pg));
        let y = ok!(a.alloc(0x2_0000, pg));
        let z = ok!(a.alloc(0x1_0000, pg));
        assert_eq!((x, y, z), (base, base + 0x1_0000, base + 0x3_0000));
        assert_eq!(a.alloc(0x10_0000, pg), Err(ENOMEM));
        assert_eq!(a.alloc(0x3000, pg), Err(EINVAL));
        a.free(y);
        assert_eq!(a.largest_free(), 0xc_0000);
        assert_eq!(a.alloc(0x8000, pg), Ok(base + 0x1_0000));
        assert_eq!(a.alloc(0x2_0000, pg), Ok(base + 0x4_0000));
        assert_eq!(a.alloc(0x1_8000, pg), Ok(base + 0x1_8000));
        for r in [x, z, base + 0x1_0000, base + 0x4_0000, base + 0x1_8000] {
            a.free(r);
        }
        assert_eq!(a.largest_free(), 0x10_0000);
        /* Aligned ranges (tiler heap extensions sit on the 32 KiB compact page) skip what an
         * unaligned start would take, and leave it to the next fit. */
        let p = ok!(a.alloc(pg, pg));
        let q = ok!(a.alloc(0x2_8000, 0x8000));
        assert_eq!((p, q), (base, base + 0x8000));
        assert_eq!(a.alloc(pg, pg), Ok(base + pg));
        assert_eq!(a.alloc(pg, 3 * pg), Err(EINVAL));
        assert_eq!(a.alloc(pg, pg / 2), Err(EINVAL));
        assert_eq!(a.alloc(pg, 0x20_0000), Err(ENOMEM));
        for r in [p, q, base + pg] {
            a.free(r);
        }
        assert_eq!(a.largest_free(), 0x10_0000);

        /* User binds stay out of the arena: up to 0x10_8000_0000 on G17P, the compact window's
         * end on M5. */
        let neo = ok!(chip::lookup_by_id(0x8140));
        let m5 = ok!(chip::lookup_by_id(0x6050));
        let (ks, ke) = (0x70_0000_0000, 0x71_0000_0000);
        assert!(vm::Vm::va_overlaps_reserved(
            neo,
            ks,
            ke,
            0x10_7fff_c000,
            0x10_8000_0000
        ));
        assert!(!vm::Vm::va_overlaps_reserved(
            neo,
            ks,
            ke,
            0x10_8000_0000,
            0x10_8000_4000
        ));
        assert!(vm::Vm::va_overlaps_reserved(
            m5,
            ks,
            ke,
            0x10_ffff_c000,
            0x11_0000_0000
        ));
        assert!(!vm::Vm::va_overlaps_reserved(
            m5,
            ks,
            ke,
            0x11_0000_0000,
            0x11_0000_4000
        ));
    }

    /// Copy a POD UAPI value into `buf` at `off`; returns the offset after it.
    fn put_pod<T: Copy>(buf: &mut [u8], off: usize, value: &T) -> usize {
        let n = core::mem::size_of::<T>();
        assert!(off + n <= buf.len());
        // SAFETY: `T` is a plain-old-data UAPI struct and `off + n <= buf.len()`.
        unsafe {
            core::ptr::copy_nonoverlapping(
                core::ptr::from_ref::<T>(value).cast::<u8>(),
                buf.as_mut_ptr().add(off),
                n,
            );
        }
        off + n
    }

    fn program(
        primary: u32,
        secondary: u32,
        linked: u32,
        minimum: u32,
        tg: u32,
        threads: u32,
    ) -> uapi::drm_aurora_compute_program {
        uapi::drm_aurora_compute_program {
            primary_bytes: primary,
            secondary_bytes: secondary,
            linked_bytes: linked,
            minimum_primary_bytes: minimum,
            threadgroup_bytes: tg,
            threads,
            flags: 0,
            pad: 0,
        }
    }

    /// A compute packet carrying one `DRM_AURORA_SUB_RESOURCES` block of `progs`. `edit`
    /// may corrupt the sub-block header before it is written.
    fn compute_resources_packet(
        buf: &mut [u8],
        progs: &[uapi::drm_aurora_compute_program],
        edit: impl FnOnce(&mut uapi::drm_aurora_sub_hdr),
    ) -> usize {
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let csz = core::mem::size_of::<uapi::drm_aurora_pkt_compute>();
        let ssz = core::mem::size_of::<uapi::drm_aurora_sub_hdr>();
        let sub_bytes = ssz + core::mem::size_of_val(progs);
        let total = hsz + csz + sub_bytes;
        (*ok!(buf.get_mut(..total))).fill(0);
        let hdr = uapi::drm_aurora_pkt_hdr {
            type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
            flags: 0,
            size_bytes: total as u32,
        };
        let body = uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x40_0000_4000,
            cdm_ctrl_stream_end: 0x40_0000_8000,
            ..Default::default()
        };
        let mut sub = uapi::drm_aurora_sub_hdr {
            type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RESOURCES as u16,
            count: progs.len() as u16,
            size_bytes: sub_bytes as u32,
        };
        edit(&mut sub);
        let mut off = put_pod(buf, 0, &hdr);
        off = put_pod(buf, off, &body);
        off = put_pod(buf, off, &sub);
        for p in progs {
            off = put_pod(buf, off, p);
        }
        off
    }

    /// The J714s topology the stock planner reference values below were taken with:
    /// two clusters of ten enabled cores.
    /// Render plans follow stock's arithmetic (`M5Policy::plan`, `render_demand.rs`,
    /// `pool_budget.rs`). The numbers are from a separate transcription of stock's code: an
    /// empty render on the M5 Pro already takes 0x54b and a cap of 122 per stage, and a pool
    /// of 44 MiB at least and 72 MiB ideally; the M5 Max needs 88 MiB at least and 144 MiB
    /// ideally. Each render pool is built to its plan's ideal in the render-pool arena, which
    /// holds any pool of the M5 Pro's inventory but not the M5 Max's whole one.
    #[test]
    fn test_m5_render_plan() {
        use resources::{RenderProgram, StagePlan, TileStorage};
        let mib = |n: u64| n << 20;
        let empty = ok!(ok!(j714s_policy()).plan_render(core::iter::empty(), 2));
        let stage = |resource_flags, ptc_max| StagePlan {
            resource_flags,
            ptc_max,
        };
        assert_eq!(empty.stages, [stage(0x54b, 122), stage(0x54b, 122)]);
        assert_eq!((empty.minimum_bytes, empty.ideal_bytes), (mib(44), mib(72)));
        let pool = |board, blocks| ok!(resources::PoolGeometry::g17s(board, blocks));
        assert!(queue::m5_render_pool_fits(&pool(&chip::M5_J714, 18)).is_ok());
        assert!(queue::m5_render_pool_fits(&pool(&chip::M5_J714, 1024)).is_ok());
        let max = ok!(resources::M5Policy::new(&chip::M5_J716C, &[0x3ff; 4], 10));
        let max_empty = ok!(max.plan_render(core::iter::empty(), 2));
        assert_eq!(
            (max_empty.minimum_bytes, max_empty.ideal_bytes),
            (mib(88), mib(144))
        );
        assert!(queue::m5_render_pool_fits(&pool(&chip::M5_J716C, 18)).is_ok());
        assert_eq!(
            queue::m5_render_pool_fits(&pool(&chip::M5_J716C, 1024)),
            Err(ENOMEM)
        );

        let vertex = |primary_bytes, secondary_bytes| {
            Ok(RenderProgram::Vertex(resources::FragmentStorage {
                primary_bytes,
                secondary_bytes,
                ..Default::default()
            }))
        };
        let fragment = |primary_bytes, tile, auxiliary_count| {
            Ok(RenderProgram::Fragment(
                resources::FragmentStorage {
                    primary_bytes,
                    auxiliary_count,
                    ..Default::default()
                },
                tile,
            ))
        };
        let tile = |threadgroup_bytes, imageblock_bytes, multisample_bytes| TileStorage {
            threadgroup_bytes,
            imageblock_bytes,
            multisample_bytes,
        };
        let plan = ok!(ok!(j714s_policy()).plan_render(
            [vertex(4096, 64), fragment(256, tile(0, 8, 0), 0)].into_iter(),
            2,
        ));
        assert_eq!(plan.stages, [stage(0x4_0d4b, 512), stage(0x100_054b, 173)]);
        assert_eq!((plan.minimum_bytes, plan.ideal_bytes), (mib(44), mib(324)));
        let heavy = ok!(ok!(j714s_policy()).plan_render(
            [vertex(16384, 0), fragment(2048, tile(4096, 128, 512), 3)].into_iter(),
            2,
        ));
        assert_eq!(
            heavy.stages,
            [stage(0x254b, 512), stage(0x1_0140_094b, 512)]
        );
        assert_eq!(
            (heavy.minimum_bytes, heavy.ideal_bytes),
            (mib(48), mib(1040))
        );

        /* A vertex entry carries no fragment storage; flags and stages beyond 1 are refused. */
        let entry = |stage, auxiliary_count, flags| uapi::drm_aurora_render_program {
            stage,
            primary_bytes: 64,
            secondary_bytes: 0,
            linked_bytes: 0,
            minimum_primary_bytes: 0,
            auxiliary_count,
            threadgroup_bytes: 0,
            imageblock_bytes: 0,
            multisample_bytes: 0,
            flags,
        };
        assert!(RenderProgram::from_uapi(&entry(0, 0, 0)).is_ok());
        assert!(RenderProgram::from_uapi(&entry(1, 2, 0)).is_ok());
        assert!(RenderProgram::from_uapi(&entry(0, 2, 0)).is_err());
        assert!(RenderProgram::from_uapi(&entry(2, 0, 0)).is_err());
        assert!(RenderProgram::from_uapi(&entry(1, 0, 1)).is_err());
    }

    /// Version-2 render programs, entry by entry (stock `Programs::parse_v2`,
    /// g17/render_resources.rs:157-168, and `demands`, 262-273): a mesh or object stage's class,
    /// the entries stock refuses, and a mesh stage planned on the tiling engine as a compute
    /// dispatch is, its threadgroup storage in the tiling stage's shared field, which a vertex
    /// program never sets, the fragment stage unchanged.
    #[test]
    fn test_m5_render_programs_v2() {
        use resources::{RenderProgram, MESH_CLASS_MESH, MESH_CLASS_NONE, MESH_CLASS_TASK};
        let mesh = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_MESH;
        let object = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_OBJECT;
        let task = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_TASK;
        let entry = |stage, threads, usage_flags, threadgroup_bytes, imageblock_bytes| {
            uapi::drm_aurora_render_program_v2 {
                legacy: uapi::drm_aurora_render_program {
                    stage,
                    primary_bytes: 256,
                    secondary_bytes: 0,
                    linked_bytes: 0,
                    minimum_primary_bytes: 0,
                    auxiliary_count: 0,
                    threadgroup_bytes,
                    imageblock_bytes,
                    multisample_bytes: 0,
                    flags: 0,
                },
                threads,
                usage_flags,
            }
        };
        let class = |e| RenderProgram::from_uapi_v2(&e).map(|(_, c)| c);
        assert_eq!(class(entry(0, 0, 0, 0, 0)), Ok(MESH_CLASS_NONE));
        assert_eq!(class(entry(1, 0, 0, 0, 64)), Ok(MESH_CLASS_NONE));
        assert_eq!(class(entry(0, 32, mesh, 0x4000, 0)), Ok(MESH_CLASS_MESH));
        assert_eq!(class(entry(0, 3, object, 0, 0)), Ok(MESH_CLASS_MESH));
        assert_eq!(
            class(entry(0, 64, object | task, 0, 0)),
            Ok(MESH_CLASS_TASK)
        );
        for bad in [
            entry(0, 32, mesh | object, 0, 0),
            entry(0, 32, task, 0, 0),
            entry(0, 32, mesh | task, 0, 0),
            /* Stock's bit 0, render ray-query scratch, is not taken. */
            entry(0, 32, mesh | 1, 0, 0),
            entry(0, 32, 1 << 4, 0, 0),
            entry(1, 32, mesh, 0, 0),
            entry(0, 0, mesh, 0, 0),
            entry(0, 32, 0, 0, 0),
            entry(0, 32, mesh, 0, 64),
            /* An ordinary vertex program has no threadgroup storage. */
            entry(0, 0, 0, 0x100, 0),
        ] {
            assert_eq!(class(bad), Err(EINVAL));
        }

        let policy = ok!(j714s_policy());
        let empty = ok!(policy.plan_render(core::iter::empty(), 2));
        let (staged, _) = ok!(RenderProgram::from_uapi_v2(&entry(
            0, 128, mesh, 0x1_0000, 0
        )));
        let plan = ok!(policy.plan_render([Ok(staged)].into_iter(), 2));
        assert_eq!((plan.stages[0].resource_flags >> 22) & 3, 1);
        assert_eq!((empty.stages[0].resource_flags >> 22) & 3, 0);
        assert_eq!(plan.stages[1], empty.stages[1]);
        assert!(plan.ideal_bytes >= empty.ideal_bytes);
        assert_eq!(plan.mesh_class, MESH_CLASS_NONE);
    }

    fn j714s_policy() -> Option<resources::M5Policy> {
        Value::value(resources::M5Policy::new(
            &chip::M5_J714,
            &[0x3ff, 0x3ff],
            10,
        ))
    }

    fn plan_of(
        policy: &resources::M5Policy,
        progs: &[[u32; 6]],
        priority: u8,
    ) -> Result<resources::ComputePlan> {
        let mut demand = policy.demand();
        for p in progs {
            demand.include_compute(resources::ComputeStorage {
                primary_bytes: p[0],
                secondary_bytes: p[1],
                linked_bytes: p[2],
                minimum_primary_bytes: p[3],
                threadgroup_bytes: p[4],
                threads: p[5],
            })?;
        }
        policy.plan(&demand, priority, 0, 0)
    }

    #[test]
    fn test_m5_compute_plan_matches_stock_policy() {
        /* Reference values: stock drm/asahi g17 `M5Policy::plan_compute` (render_demand.rs,
         * pool_budget.rs, pool.rs built unmodified for the host, J714 render_pool) on the same
         * inputs: (minimum, ideal, blocks, resource flags, pressure, resource policy). */
        let policy = ok!(j714s_policy());
        #[allow(clippy::type_complexity)]
        let cases: [(&[[u32; 6]], u8, u64, u64, usize, u64, u32, u64); 6] = [
            (
                &[[0, 0, 0, 0, 0, 64]],
                2,
                0x180_0000,
                0x380_0000,
                14,
                0x54b,
                245,
                0xf5_0040_0020,
            ),
            (
                &[[0, 0, 0, 0, 32768, 1024]],
                2,
                0x200_0000,
                0x380_0000,
                14,
                0x40054b,
                258,
                0x102_0040_0020,
            ),
            (
                &[[256, 0, 0, 0, 0, 64]],
                2,
                0x180_0000,
                0x480_0000,
                18,
                0x54b,
                341,
                0x155_0040_0020,
            ),
            (
                &[[2048, 0, 0, 0, 0, 1024]],
                2,
                0x4c0_0000,
                0xb00_0000,
                44,
                0x94b,
                512,
                0x200_0040_0020,
            ),
            (
                &[[0, 0, 0, 0, 0, 64], [512, 128, 64, 256, 16384, 256]],
                2,
                0x1c0_0000,
                0x400_0000,
                16,
                0x44054b,
                307,
                0x133_0040_0020,
            ),
            (
                &[[2048, 0, 0, 0, 0, 1024]],
                0,
                0x540_0000,
                0xb80_0000,
                46,
                0x94b,
                512,
                0x200_0040_0020,
            ),
        ];
        for (progs, prio, minimum, ideal, blocks, flags, pressure, rpolicy) in cases {
            let plan = ok!(plan_of(&policy, progs, prio));
            assert_eq!(plan.minimum_bytes, minimum);
            assert_eq!(plan.ideal_bytes, ideal);
            assert_eq!(plan.geometry.blocks, blocks);
            assert_eq!(plan.geometry.directory_entries, 0x10_0000);
            assert_eq!(plan.geometry.pages as usize, blocks * 0x400);
            assert_eq!(plan.geometry.directory_bytes, 0x80_0000);
            assert_eq!(plan.geometry.freelist_bytes, 0x4000);
            assert_eq!(plan.resource_control(), flags);
            assert_eq!(plan.pressure, pressure);
            assert_eq!(plan.resource_policy(), rpolicy);
        }
        /* The dispatch words without a plan are the plan of an empty 64-thread program. */
        let empty = ok!(plan_of(&policy, &[[0, 0, 0, 0, 0, 64]], 2));
        assert_eq!(
            empty.resource_control(),
            resources::DEFAULT_RESOURCE_CONTROL
        );
        assert_eq!(empty.resource_policy(), resources::DEFAULT_RESOURCE_POLICY);
        /* A 16-core part (two clusters of eight). */
        let p16 = ok!(resources::M5Policy::new(&chip::M5_J714, &[0xff, 0xff], 10));
        let plan = ok!(plan_of(&p16, &[[1024, 0, 0, 0, 0, 256]], 2));
        assert_eq!(
            (plan.minimum_bytes, plan.ideal_bytes, plan.geometry.blocks),
            (0x180_0000, 0x5c0_0000, 23)
        );
        assert_eq!((plan.resource_control(), plan.pressure), (0x54b, 512));
        /* Stock refuses each of these. */
        for bad in [
            [0x80_0000, 0, 0, 0, 0, 64],
            [0, 0, 0, 0, 114689, 32],
            [0, 0, 0, 0, 0, 0],
            [0, 0, 0, 0, 0, 4097],
            [0, 0x8000, 0, 0, 0, 64],
            [u32::MAX, 0, u32::MAX, 0, 0, 64],
        ] {
            assert_eq!(plan_of(&policy, &[bad], 2).err(), Some(EINVAL));
        }
        assert_eq!(
            plan_of(&policy, &[[0, 0, 0, 0, 0, 64]], 4).err(),
            Some(EINVAL)
        );
        /* No programs, no plan. */
        assert_eq!(policy.plan(&policy.demand(), 2, 0, 0).err(), Some(EINVAL));
        /* Topology the planner refuses. */
        assert!(resources::M5Policy::new(&chip::M5_J714, &[], 10).is_err());
        assert!(resources::M5Policy::new(&chip::M5_J714, &[0, 0], 10).is_err());
        assert!(resources::M5Policy::new(&chip::M5_J714, &[0x3ff, 0x3ff], 4).is_err());
        /* A plan's pool can take the board's whole inventory, as in stock (no 768 MiB or
         * 189-block cap): 1024 blocks of 4 MiB on the M5 Pro, and the pools' arena holds it. */
        let arena = vm::M5_CANONICAL_RESV_END - target::M5_POOL_ARENA_START;
        let j714 = &chip::M5_J714;
        assert!(resources::PoolGeometry::g17s(j714, 0).is_err());
        assert!(resources::PoolGeometry::g17s(j714, 0x401).is_err());
        let full = ok!(resources::PoolGeometry::g17s(j714, 0x400));
        assert_eq!(
            ok!(full.backing_bytes()),
            0x80_0000 + 0x4000 + 0x1_0000_0000
        );
        assert!(ok!(full.backing_bytes()) as u64 * 8 <= arena);
        /* M5 Max: 8 MiB blocks over an 8 GiB inventory (a 16 MiB directory). */
        let j716c = &chip::M5_J716C;
        assert!(resources::PoolGeometry::g17s(j716c, 0x401).is_err());
        let full = ok!(resources::PoolGeometry::g17s(j716c, 0x400));
        assert_eq!(
            ok!(full.backing_bytes()),
            0x100_0000 + 0x4000 + 0x2_0000_0000
        );
        assert!(ok!(full.backing_bytes()) as u64 * 4 <= arena);
        /* The default pool is stock's default geometry, and the graph's pool layout (tables
         * and blocks) is the stock geometry's backing for every planned block count. */
        let def = ok!(resources::PoolGeometry::g17s(
            j714,
            resources::DEFAULT_POOL_BLOCKS
        ));
        assert_eq!(ok!(def.backing_bytes()), 0x80_0000 + 0x4000 + 8 * 0x40_0000);
        /* M5 Max: 64 MiB of blocks and the 16 MiB directory, as stock. */
        let def_max = ok!(resources::PoolGeometry::g17s(
            j716c,
            resources::DEFAULT_POOL_BLOCKS
        ));
        assert_eq!(
            ok!(def_max.backing_bytes()),
            0x100_0000 + 0x4000 + 8 * 0x80_0000
        );
        /* M5 Ultra: 128 MiB of blocks and the ~32 MiB directory over its 16 GiB inventory, as
         * stock, in its queue's default-pool slot. */
        let ultra = &chip::M5_J775D;
        let def_ultra = ok!(resources::PoolGeometry::g17s(
            ultra,
            resources::DEFAULT_POOL_BLOCKS
        ));
        assert_eq!(
            ok!(def_ultra.backing_bytes()),
            0x3f_f000 * 8 + 0x4000 + 8 * 0x100_0000
        );
        assert!(ok!(def_ultra.backing_bytes()) as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
        /* The probed board's default pool is what a compute graph allocates. */
        let board = chip::m5_board();
        let comp = queue::SksmComputeLayout::new(true, 32);
        assert_eq!(
            comp.pinned_bytes(),
            ok!(ok!(resources::PoolGeometry::g17s(
                board,
                resources::DEFAULT_POOL_BLOCKS
            ))
            .backing_bytes())
        );
        for board in [j714, j716c] {
            for blocks in [1usize, 4, 8, 14, 40, 93] {
                let lay =
                    queue::SksmPoolLayout::m5_with_blocks(board, false, 0x84_0000_0000, blocks);
                let geo = ok!(resources::PoolGeometry::g17s(board, blocks));
                assert_eq!(lay.total, ok!(geo.backing_bytes()));
                assert_eq!(lay.table_bytes, geo.directory_bytes + geo.freelist_bytes);
                assert_eq!(lay.blocks, geo.blocks);
            }
        }
    }

    #[test]
    fn test_m5_compute_resources_decode() {
        let policy = ok!(j714s_policy());
        let res = ring::PlanResources {
            policy: &policy,
            priority: 2,
            render: true,
            render_v2: false,
        };
        let mixed = [
            program(0, 0, 0, 0, 0, 64),
            program(512, 128, 64, 256, 16384, 256),
        ];
        let mut buf: KVec<u8> = ok!(KVec::with_capacity(
            uapi::DRM_AURORA_MAX_PKT_BYTES as usize,
            GFP_KERNEL
        ));
        ok!(buf.resize(uapi::DRM_AURORA_MAX_PKT_BYTES as usize, 0, GFP_KERNEL));

        /* Valid block: folded into the stock plan of the same programs. */
        let n = compute_resources_packet(&mut buf, &mixed, |_| {});
        let cmd = ok!(ring::decode_packet(
            &*ok!(buf.get(..n)),
            &ring::RenderLimits::KUNIT,
            Some(&res)
        ));
        assert!(cmd.has_resources);
        let want = ok!(plan_of(
            &policy,
            &[[0, 0, 0, 0, 0, 64], [512, 128, 64, 256, 16384, 256]],
            2,
        ));
        assert_eq!(cmd.compute_plan, want);
        /* Device without the feature: EOPNOTSUPP, as before. */
        assert_eq!(
            ring::decode_packet(&*ok!(buf.get(..n)), &ring::RenderLimits::KUNIT, None).err(),
            Some(EOPNOTSUPP)
        );

        /* Header and payload validation. */
        #[allow(clippy::type_complexity)]
        let bad_edits: [&dyn Fn(&mut uapi::drm_aurora_sub_hdr); 3] =
            [&|h| h.count = 1, &|h| h.count = 0, &|h| h.count = 3];
        for edit in bad_edits {
            let n = compute_resources_packet(&mut buf, &mixed, edit);
            assert_eq!(
                ring::decode_packet(&*ok!(buf.get(..n)), &ring::RenderLimits::KUNIT, Some(&res))
                    .err(),
                Some(EINVAL)
            );
        }
        let mut flagged = mixed;
        flagged[1].flags = 1;
        let n = compute_resources_packet(&mut buf, &flagged, |_| {});
        assert_eq!(
            ring::decode_packet(&*ok!(buf.get(..n)), &ring::RenderLimits::KUNIT, Some(&res)).err(),
            Some(EINVAL)
        );
        let mut padded = mixed;
        padded[0].pad = 1;
        let n = compute_resources_packet(&mut buf, &padded, |_| {});
        assert_eq!(
            ring::decode_packet(&*ok!(buf.get(..n)), &ring::RenderLimits::KUNIT, Some(&res)).err(),
            Some(EINVAL)
        );
        let n = compute_resources_packet(&mut buf, &[program(0, 0, 0, 0, 0, 0)], |_| {});
        assert_eq!(
            ring::decode_packet(&*ok!(buf.get(..n)), &ring::RenderLimits::KUNIT, Some(&res)).err(),
            Some(EINVAL)
        );
        /* A demand the stock planner refuses. */
        let n = compute_resources_packet(&mut buf, &[program(0x80_0000, 0, 0, 0, 0, 64)], |_| {});
        assert_eq!(
            ring::decode_packet(&*ok!(buf.get(..n)), &ring::RenderLimits::KUNIT, Some(&res)).err(),
            Some(EINVAL)
        );
        /* Sub-block longer than its entries (8 trailing bytes inside the block). */
        let n = compute_resources_packet(&mut buf, &mixed, |h| h.size_bytes += 8);
        (*ok!(buf.get_mut(4..8))).copy_from_slice(&((n + 8) as u32).to_le_bytes());
        (*ok!(buf.get_mut(n..n + 8))).fill(0);
        assert_eq!(
            ring::decode_packet(
                &*ok!(buf.get(..n + 8)),
                &ring::RenderLimits::KUNIT,
                Some(&res)
            )
            .err(),
            Some(EINVAL)
        );
        /* Two RESOURCES blocks in one packet. */
        let n = compute_resources_packet(&mut buf, &mixed[..1], |_| {});
        let ssz = core::mem::size_of::<uapi::drm_aurora_sub_hdr>();
        let sub_len = ssz + core::mem::size_of::<uapi::drm_aurora_compute_program>();
        let (head, tail) = buf.split_at_mut(n);
        (*ok!(tail.get_mut(..sub_len))).copy_from_slice(&*ok!(head.get(n - sub_len..n)));
        (*ok!(buf.get_mut(4..8))).copy_from_slice(&((n + sub_len) as u32).to_le_bytes());
        assert_eq!(
            ring::decode_packet(
                &*ok!(buf.get(..n + sub_len)),
                &ring::RenderLimits::KUNIT,
                Some(&res)
            )
            .err(),
            Some(EINVAL)
        );

        /* RESOURCES on a render packet: render programs, planned as stock plans them, where the
         * device takes them (`DRM_AURORA_FEAT_RENDER_RESOURCES`). */
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rsz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let render = uapi::drm_aurora_pkt_render {
            width_px: 64,
            height_px: 64,
            layers: 1,
            samples: 1,
            sample_size_bytes: 8,
            utile_width_px: 32,
            utile_height_px: 32,
            vdm_ctrl_stream_base: 0x10_1000_0000,
            isp_scissor_base: 0x10_1000_1000,
            ..Default::default()
        };
        /* A render packet with one RESOURCES block of `entries` (`count` of them). */
        let render_packet = |buf: &mut [u8], entries: &[u8], count: u16| {
            let sub_bytes = ssz + entries.len();
            let rhdr = uapi::drm_aurora_pkt_hdr {
                type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16,
                flags: 0,
                size_bytes: (hsz + rsz + sub_bytes) as u32,
            };
            buf.fill(0);
            let mut off = put_pod(buf, 0, &rhdr);
            off = put_pod(buf, off, &render);
            off = put_pod(
                buf,
                off,
                &uapi::drm_aurora_sub_hdr {
                    type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RESOURCES as u16,
                    count,
                    size_bytes: sub_bytes as u32,
                },
            );
            (*ok!(buf.get_mut(off..off + entries.len()))).copy_from_slice(entries);
            off + entries.len()
        };
        let entry = |stage, auxiliary_count| uapi::drm_aurora_render_program {
            stage,
            primary_bytes: 512,
            secondary_bytes: 128,
            linked_bytes: 64,
            minimum_primary_bytes: 256,
            auxiliary_count,
            threadgroup_bytes: 0,
            imageblock_bytes: if stage == 1 { 128 } else { 0 },
            multisample_bytes: 0,
            flags: 0,
        };
        let entries = [entry(0, 0), entry(1, 2)];
        let mut bytes: KVec<u8> = KVec::new();
        for e in &entries {
            let mut b = [0u8; core::mem::size_of::<uapi::drm_aurora_render_program>()];
            put_pod(&mut b, 0, e);
            ok!(bytes.extend_from_slice(&b, GFP_KERNEL));
        }
        let n = render_packet(&mut buf[..], &bytes, 2);
        let cmd = ok!(ring::decode_packet(
            &*ok!(buf.get(..n)),
            &ring::RenderLimits::KUNIT,
            Some(&res)
        ));
        assert!(cmd.has_resources);
        let want =
            ok!(policy.plan_render(entries.iter().map(resources::RenderProgram::from_uapi), 2));
        assert_eq!(cmd.render_plan, want);
        /* A device without the render feature, or without either: EOPNOTSUPP. */
        let compute_only = ring::PlanResources {
            render: false,
            ..res
        };
        assert_eq!(
            ring::decode_packet(
                &*ok!(buf.get(..n)),
                &ring::RenderLimits::KUNIT,
                Some(&compute_only)
            )
            .err(),
            Some(EOPNOTSUPP)
        );
        assert_eq!(
            ring::decode_packet(&*ok!(buf.get(..n)), &ring::RenderLimits::KUNIT, None).err(),
            Some(EOPNOTSUPP)
        );
        /* A count that does not match the entries, none, a compute program's entry, and a
         * stage past the fragment one stay invalid. */
        for (len, count) in [(bytes.len(), 1), (bytes.len(), 3), (0, 0)] {
            let n = render_packet(&mut buf[..], &*ok!(bytes.get(..len)), count);
            assert_eq!(
                ring::decode_packet(&*ok!(buf.get(..n)), &ring::RenderLimits::KUNIT, Some(&res))
                    .err(),
                Some(EINVAL)
            );
        }
        let mut cbytes = [0u8; core::mem::size_of::<uapi::drm_aurora_compute_program>()];
        put_pod(&mut cbytes, 0, &program(0, 0, 0, 0, 0, 64));
        let n = render_packet(&mut buf[..], &cbytes, 1);
        assert_eq!(
            ring::decode_packet(&*ok!(buf.get(..n)), &ring::RenderLimits::KUNIT, Some(&res)).err(),
            Some(EINVAL)
        );
        let mut bad = [0u8; core::mem::size_of::<uapi::drm_aurora_render_program>()];
        put_pod(&mut bad, 0, &entry(2, 0));
        let n = render_packet(&mut buf[..], &bad, 1);
        assert_eq!(
            ring::decode_packet(&*ok!(buf.get(..n)), &ring::RenderLimits::KUNIT, Some(&res)).err(),
            Some(EINVAL)
        );

        /* Version 2 (DRM_AURORA_SUB_RENDER_PROGRAMS_V2): where the device takes it, ordinary
         * entries plan as the version-1 list does, a mesh or object stage adds to the tiling
         * stage, and the plan carries the list's mesh class. Without the feature, EOPNOTSUPP. */
        let mesh_flag = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_MESH;
        let object_flag = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_OBJECT;
        let task_flag = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_TASK;
        let v2 = |legacy: uapi::drm_aurora_render_program, threads, usage_flags| {
            uapi::drm_aurora_render_program_v2 {
                legacy,
                threads,
                usage_flags,
            }
        };
        let staged = uapi::drm_aurora_render_program {
            threadgroup_bytes: 0x4000,
            ..entry(0, 0)
        };
        let entries_v2 = [
            v2(entries[0], 0, 0),
            v2(entries[1], 0, 0),
            v2(staged, 64, mesh_flag),
            v2(staged, 32, object_flag | task_flag),
        ];
        const V2_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_render_program_v2>();
        let mut bytes_v2 = [0u8; 4 * V2_SIZE];
        for (i, e) in entries_v2.iter().enumerate() {
            put_pod(&mut bytes_v2, i * V2_SIZE, e);
        }
        let render_packet_v2 = |buf: &mut [u8], entries: &[u8], count: u16| {
            let n = render_packet(buf, entries, count);
            let sub = hsz + rsz;
            (*ok!(buf.get_mut(sub..sub + 2))).copy_from_slice(
                &(uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RENDER_PROGRAMS_V2 as u16).to_le_bytes(),
            );
            n
        };
        let res_v2 = ring::PlanResources {
            render_v2: true,
            ..res
        };
        let n = render_packet_v2(&mut buf[..], &bytes_v2, 4);
        let cmd = ok!(ring::decode_packet(
            &*ok!(buf.get(..n)),
            &ring::RenderLimits::KUNIT,
            Some(&res_v2)
        ));
        assert!(cmd.has_resources);
        assert_eq!(cmd.render_plan.mesh_class, resources::MESH_CLASS_TASK);
        let want = ok!(policy.plan_render(
            entries_v2
                .iter()
                .map(|e| resources::RenderProgram::from_uapi_v2(e).map(|(p, _)| p)),
            2,
        ));
        assert_eq!(
            cmd.render_plan,
            resources::RenderPlan {
                mesh_class: resources::MESH_CLASS_TASK,
                ..want
            }
        );
        let n = render_packet_v2(&mut buf[..], &bytes_v2[..2 * V2_SIZE], 2);
        let cmd = ok!(ring::decode_packet(
            &*ok!(buf.get(..n)),
            &ring::RenderLimits::KUNIT,
            Some(&res_v2)
        ));
        assert_eq!(
            cmd.render_plan,
            ok!(policy.plan_render(entries.iter().map(resources::RenderProgram::from_uapi), 2))
        );
        assert_eq!(
            ring::decode_packet(&*ok!(buf.get(..n)), &ring::RenderLimits::KUNIT, Some(&res)).err(),
            Some(EOPNOTSUPP)
        );
        let n = render_packet_v2(&mut buf[..], &bytes_v2[..3 * V2_SIZE], 3);
        let cmd = ok!(ring::decode_packet(
            &*ok!(buf.get(..n)),
            &ring::RenderLimits::KUNIT,
            Some(&res_v2)
        ));
        assert_eq!(cmd.render_plan.mesh_class, resources::MESH_CLASS_MESH);
        /* A version-1-sized list in a version-2 sub-block is refused. */
        let n = render_packet_v2(&mut buf[..], &bytes, 2);
        assert_eq!(
            ring::decode_packet(
                &*ok!(buf.get(..n)),
                &ring::RenderLimits::KUNIT,
                Some(&res_v2)
            )
            .err(),
            Some(EINVAL)
        );

        /* The largest list a packet can carry decodes through the ring's heap path. */
        /* (16384 - packet header - compute body - sub-block header) / 32. */
        assert_eq!(ring::MAX_COMPUTE_PROGRAMS, 509);
        let mut many: KVec<uapi::drm_aurora_compute_program> = KVec::new();
        for i in 0..ring::MAX_COMPUTE_PROGRAMS as u32 {
            ok!(many.push(program(i * 16, 0, 0, 0, 0, 64), GFP_KERNEL));
        }
        let n = compute_resources_packet(&mut buf, &many, |_| {});
        assert!(n <= uapi::DRM_AURORA_MAX_PKT_BYTES as usize && n > 512);
        let ring_bytes = 2 * uapi::DRM_AURORA_MAX_PKT_BYTES as usize;
        let mut ring_mem: KVec<u8> = ok!(KVec::with_capacity(ring_bytes, GFP_KERNEL));
        ok!(ring_mem.resize(ring_bytes, 0, GFP_KERNEL));
        (*ok!(ring_mem.get_mut(..n))).copy_from_slice(&*ok!(buf.get(..n)));
        let mut cons = 0u32;
        let mut pkt_buf: KVec<u8> = ok!(KVec::with_capacity(
            ring::MAX_PKT_BYTES as usize,
            GFP_KERNEL
        ));
        ok!(pkt_buf.resize(ring::MAX_PKT_BYTES as usize, 0, GFP_KERNEL));
        let (cmd, is_nop) = ok!(ok!(ring::read_next(
            ring::RingView::from_slice(&ring_mem),
            ring_bytes as u32 - 1,
            &mut cons,
            n as u32,
            &mut pkt_buf,
            &ring::RenderLimits::KUNIT,
            Some(&res),
        )));
        assert!(!is_nop && cmd.has_resources);
        let last = (ring::MAX_COMPUTE_PROGRAMS as u32 - 1) * 16;
        /* Primary storage is the only dimension that varies, so the largest entry decides. */
        assert_eq!(
            cmd.compute_plan,
            ok!(plan_of(&policy, &[[last, 0, 0, 0, 0, 64]], 2))
        );
        /* One more entry no longer fits a packet. */
        ok!(many.push(program(0, 0, 0, 0, 0, 64), GFP_KERNEL));
        let mut big: KVec<u8> = ok!(KVec::with_capacity(ring_bytes, GFP_KERNEL));
        ok!(big.resize(ring_bytes, 0, GFP_KERNEL));
        let n = compute_resources_packet(&mut big, &many, |_| {});
        assert!(n > uapi::DRM_AURORA_MAX_PKT_BYTES as usize);
        assert_eq!(
            ring::decode_packet(&*ok!(big.get(..n)), &ring::RenderLimits::KUNIT, Some(&res)).err(),
            Some(EINVAL)
        );
    }

    #[test]
    fn test_keep_plan_empty_kick() {
        use queue::{KeepPlan, KeepReason, LANE_COMPUTE, LANE_RENDER};
        let why = (KeepReason::Waits, 0);
        let mut empty = KeepPlan::new([true, true]);
        ok!(empty.ensure_part(why));
        assert_eq!(empty.parts.len(), 1);
        let part = ok!(empty.parts.first());
        assert_eq!(part.lane, LANE_RENDER);
        assert!(part.cmds.is_empty());
        assert!(part.after.is_none());

        /* A real command already owns the output, even on the other lane. */
        let mut work = KeepPlan::new([true, true]);
        ok!(work.keep(LANE_COMPUTE, &ring::DecodedCmd::zeroed(), None, why, None));
        ok!(work.ensure_part(why));
        assert_eq!(work.parts.len(), 1);
        let part = ok!(work.parts.first());
        assert_eq!((part.lane, part.cmds.len()), (LANE_COMPUTE, 1));
    }

    #[test]
    fn test_keep_plan_lanes() {
        use queue::{After, KeepPlan, KeepReason, LANE_COMPUTE, LANE_RENDER};
        let c = ring::DecodedCmd::zeroed();
        let why = (KeepReason::BehindEngine, 0);
        /* A held render lane keeps its commands in one part; the compute lane stays free. */
        let mut p = KeepPlan::new([true, false]);
        ok!(p.keep(LANE_RENDER, &c, None, why, None));
        ok!(p.keep(LANE_RENDER, &c, None, why, None));
        assert_eq!(p.parts.len(), 1);
        assert_eq!(p.parts.first().map(|x| x.cmds.len()), Some(2));
        assert_eq!(p.held, [true, false]);
        /* A compute with a barrier on the kept renders publishes after this KICK's render part,
         * whose later renders then go to a part of their own. */
        let after = p.after_other(LANE_COMPUTE, Some(7));
        assert!(matches!(after, Some(After::Part(0))));
        ok!(p.keep(LANE_COMPUTE, &c, None, (KeepReason::Barrier, 2), after));
        ok!(p.keep(LANE_RENDER, &c, None, why, None));
        assert_eq!(p.parts.len(), 3);
        assert_eq!(p.held, [true, true]);
        assert_eq!(p.parts.get(1).map(|x| x.lane), Some(LANE_COMPUTE));
        assert!(matches!(
            p.parts.get(1).and_then(|x| x.after),
            Some(After::Part(0))
        ));
        assert_eq!(
            p.parts.get(2).map(|x| (x.lane, x.cmds.len())),
            Some((LANE_RENDER, 1))
        );
        /* Without a part of that lane in the KICK, the backlog's newest, if any. */
        let mut q = KeepPlan::new([true, false]);
        assert!(matches!(
            q.after_other(LANE_COMPUTE, Some(7)),
            Some(After::Seq(7))
        ));
        assert!(q.after_other(LANE_COMPUTE, None).is_none());
    }

    #[test]
    fn test_ring_barrier_bits() {
        let compute = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        let render = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        let mut c = ring::DecodedCmd::zeroed();
        c.pkt_type = compute;
        assert_eq!(ring::barrier_bits(&c), 0);
        c.compute.prior_render = 1;
        assert_eq!(ring::barrier_bits(&c), 1);
        c.compute.prior_compute = 1;
        assert_eq!(ring::barrier_bits(&c), 3);
        /* A render: any stage's barrier in bits 0-1, its tiling stage's in 2-3, its fragment
         * stage's in 4-5. */
        let mut r = ring::DecodedCmd::zeroed();
        r.pkt_type = render;
        r.render.ta_prior_compute = 1;
        assert_eq!(ring::barrier_bits(&r), 0b00_1010);
        r.render.frag_prior_render = 1;
        assert_eq!(ring::barrier_bits(&r), 0b01_1011);
    }

    #[test]
    fn test_m5_initdata_abi_profiles() {
        let spec = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
        let topo = chip::Topology::discover(spec, core::ptr::null_mut(), 0, false);
        let opp = chip::OppTable::load(core::ptr::null_mut(), false, 720);

        let mk_buf = |v: &mut KVVec<u8>, va: u64| -> initdata::FwBuf {
            initdata::FwBuf {
                cpu: v.as_mut_ptr(),
                pages_ptr: core::ptr::null(),
                nr_pages: 0,
                gpu_va: va,
                size: v.len(),
            }
        };

        let run = |prof: &'static abi::AbiProfile| {
            let mut root: KVVec<u8> = ok!(KVVec::with_capacity(0xc000, GFP_KERNEL));
            ok!(root.resize(0xc000, 0, GFP_KERNEL));
            let mut region_a: KVVec<u8> = ok!(KVVec::with_capacity(0x4000, GFP_KERNEL));
            ok!(region_a.resize(0x4000, 0, GFP_KERNEL));
            let mut bundle: KVVec<u8> = ok!(KVVec::with_capacity(0x34000, GFP_KERNEL));
            ok!(bundle.resize(0x34000, 0, GFP_KERNEL));
            let mut priv_c: KVVec<u8> = ok!(KVVec::with_capacity(0x180000, GFP_KERNEL));
            ok!(priv_c.resize(0x180000, 0, GFP_KERNEL));
            let mut policy: KVVec<u8> = ok!(KVVec::with_capacity(0x4000, GFP_KERNEL));
            ok!(policy.resize(0x4000, 0, GFP_KERNEL));

            let bva = 0xffff_fc20_0013_4000u64;
            let pva = 0xffff_fc20_0020_0000u64;
            let region_a_va = 0xffff_fc20_0011_0000u64;
            let kick_shared_va = 0xffff_fc20_0050_0000u64;
            let qos_va = 0xffff_fc20_0051_0000u64;

            let mut data = initdata::InitData {
                profile: prof,
                root: mk_buf(&mut root, 0xffff_fc20_0010_8000),
                region_a: mk_buf(&mut region_a, region_a_va),
                fwctl: initdata::FwBuf {
                    gpu_va: 0xffff_fc20_0011_8000,
                    ..initdata::FwBuf::empty()
                },
                log_buf: initdata::FwBuf::empty(),
                bundle: mk_buf(&mut bundle, bva),
                priv_cluster: mk_buf(&mut priv_c, pva),
                hwdata_b: initdata::FwBuf::empty(),
                policy: mk_buf(&mut policy, 0xffff_fc20_0012_0000),
                qos: initdata::FwBuf {
                    gpu_va: qos_va,
                    ..initdata::FwBuf::empty()
                },
                zero_page: initdata::FwBuf {
                    gpu_va: 0xffff_fc20_0052_0000,
                    ..initdata::FwBuf::empty()
                },
                pb_desc: initdata::FwBuf::empty(),
                page_pool_desc: initdata::FwBuf::empty(),
                comp_ring0: initdata::FwBuf {
                    gpu_va: 0xffff_fc20_0060_0000,
                    ..initdata::FwBuf::empty()
                },
                comp_ring1: initdata::FwBuf::empty(),
                lower_uma: initdata::FwBuf {
                    gpu_va: kick_shared_va,
                    ..initdata::FwBuf::empty()
                },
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
            initdata::populate_sksm_bundle(spec, &topo, None, &opp, &mut data);
            (root, bundle, priv_c, bva, pva, region_a_va, kick_shared_va)
        };

        /* 27.0 (26A428) baseline */
        let (root0, b0, p0, bva, pva, ra_va, ks_va) = run(&abi::PROFILE_HAL300_27_0);
        assert_eq!(rd64(&root0, 0x00), abi::ROOT_VER_HAL300_27_0);
        assert_eq!(rd64(&root0, 0x18), bva + 0x2a380);
        assert_eq!(rd64(&root0, 0xa8), pva + 0x00f200);
        assert_eq!(rd64(&root0, 0x8018), bva + 0x2e840);
        assert_eq!(rd64(&root0, 0x80a8), pva + 0x0c34c0);
        assert_eq!(rd64(&root0, 0x80c0), pva + 0x1777c0);
        assert_eq!(rd64(&b0, 0x27dc), ks_va);
        assert_eq!(rd64(&b0, 0x5380 + 0x8254), pva + 0x177880);
        assert_eq!(rd64(&b0, 0x5380 + 0x11a1c), ra_va + 0x2000);
        assert_eq!(rd32(&p0, 0x00ea80 + 0x774), 1);
        assert_eq!(rd64(&p0, 0x00ea80 + 0x778), pva + 0x340 + 0xe71c);
        assert_eq!(rd64(&p0, 0x340 + 0xe720), pva + 0x00ea80 + 0x774);
        assert_eq!(
            initdata::m5_submission_history_offs(abi::FwAbiId::V27_0),
            (0x73c, 0x74c, 0x750)
        );

        /* 27.2 (26B123): shifted bundle (+0x80), priv_cluster (+0x40), policy, and status_config */
        let (root2, b2, p2, bva, pva, ra_va, ks_va) = run(&abi::PROFILE_HAL300_27_2);
        assert_eq!(rd64(&root2, 0x00), abi::ROOT_VER_HAL300_27_2);
        assert_eq!(rd64(&root2, 0x18), bva + 0x2a400);
        assert_eq!(rd64(&root2, 0xa8), pva + 0x00f240);
        assert_eq!(rd64(&root2, 0x8018), bva + 0x2e8c0);
        assert_eq!(rd64(&root2, 0x80a8), pva + 0x0c3500);
        assert_eq!(rd64(&root2, 0x80c0), pva + 0x177800);
        assert_eq!(rd64(&b2, 0x27dc), ks_va);
        assert_eq!(rd64(&b2, 0x5380 + 0x8254), 0);
        assert_eq!(rd64(&b2, 0x5380 + 0x8284), pva + 0x1778c0);
        assert_eq!(rd64(&b2, 0x5380 + 0x11a1c), 0);
        assert_eq!(rd64(&b2, 0x5380 + 0x11a4c), ra_va + 0x2000);
        assert_eq!(rd32(&b2, 0x5380 + 0x492c), 5000);
        assert_eq!(rd32(&b2, 0x5380 + 0x4a14), 1600);
        assert_eq!(rd32(&b2, 0x5380 + 0x11a64 + 0x30), 3);
        assert_eq!(rd32(&b2, 0x5380 + 0x121b0 + 0x30), 0x4524_9000);
        assert_eq!(rd64(&b2, 0x2a400 + 0x254 + 3 * 8), bva + 0x17ac0);
        assert_eq!(rd64(&b2, 0x2a400 + 0x254 + 4 * 8), bva + 0x17b40);
        /* Channel 9 work ring (0x18380 + 0x80) and primary/secondary devctl rings */
        assert_eq!(rd64(&b2, 0x2a400 + 0x20 + 9 * 32 + 24), bva + 0x18400);
        assert_eq!(rd64(&b2, 0x2a400 + 0x20 + 12 * 32 + 24), bva + 0x2a8c0);
        assert_eq!(rd64(&b2, 0x2e8c0 + 0x20 + 12 * 32), pva + 0x1777c0);
        assert_eq!(rd64(&b2, 0x2e8c0 + 0x20 + 12 * 32 + 24), bva + 0x2ed80);
        assert_eq!(rd32(&p2, 0x00ea80 + 0x60c), 5000);
        assert_eq!(rd32(&p2, 0x00ea80 + 0x784), 1);
        assert_eq!(rd64(&p2, 0x00ea80 + 0x788), pva + 0x340 + 0xe71c);
        assert_eq!(rd64(&p2, 0x340 + 0xe720), pva + 0x00ea80 + 0x784);
        assert_eq!(
            initdata::m5_submission_history_offs(abi::FwAbiId::V27_2),
            (0x74c, 0x75c, 0x760)
        );

        /* 27.3 (26C5035r): 27.2 layout plus +4 HW-data insert at 0x2720 */
        let (root3, b3, _p3, _bva, pva3, ra_va3, ks_va) = run(&abi::PROFILE_HAL300_27_3);
        assert_eq!(rd64(&root3, 0x00), abi::ROOT_VER_HAL300_27_2);
        assert_eq!(rd64(&b3, 0x5380 + 0x8284), pva3 + 0x1778c0);
        assert_eq!(rd64(&b3, 0x5380 + 0x11a4c), ra_va3 + 0x2000);
        assert_eq!(rd32(&b3, 0x2720), 5000);
        assert_eq!(rd64(&b3, 0x27e0), ks_va);
        assert_eq!(rd32(&b3, 0x2846), 1);
        assert_eq!(rd32(&b3, 0x284a), 1);
    }

    #[test]
    fn test_other_pair_render_prior() {
        let mut c = ring::DecodedCmd::zeroed();
        c.rseq = 7;
        assert_eq!(queue::cross_pair_prior(&c, true), Some(0));
        c.render.frag_prior_render = 4;
        assert_eq!(queue::cross_pair_prior(&c, true), Some(3));
        assert_eq!(queue::cross_pair_prior(&c, false), None);
        c.render.ta_prior_render = 2;
        assert_eq!(queue::cross_pair_prior(&c, true), Some(5));
        c.render.frag_prior_render = 1;
        assert_eq!(queue::cross_pair_prior(&c, true), None);
        c.render.frag_prior_render = 0;
        c.render.ta_prior_render = 7;
        assert_eq!(queue::cross_pair_prior(&c, true), None);
    }

    /// M5 same-pair ordering: selective `(class 1, 0x0a741=0)` for fragment-dependent renders,
    /// `(class 3, 0x0a741=3)` preserved for independent renders, and exact `ta_prior_render > 1`
    /// resolution through `RenderLog::through`.
    #[test]
    fn test_m5_same_pair_order() {
        use queue::{m5_same_pair_order, M5SamePairOrder, RenderMark, Through};
        let older = RenderMark {
            seq: 8,
            kick: 100,
            stamp: 8,
            pair: 0,
            initbm: false,
        };
        /* First render on a pair: no same-pair wait, default class 3 + 0x0a741=3. */
        assert_eq!(
            m5_same_pair_order(0, 0, false, 0, 1, false, Through::Nothing, Through::Newest),
            M5SamePairOrder {
                ta_wait_ts: None,
                skip_same_pair_hazard_ta: false,
                fs_parent_class: 3,
                fs_aux_control: 3,
            }
        );
        /* Independent render: TA free, 3D keeps class 3 + 0x0a741=3 pipelining. */
        assert_eq!(
            m5_same_pair_order(10, 105, true, 0, 0, false, Through::Nothing, Through::Nothing),
            M5SamePairOrder {
                ta_wait_ts: None,
                skip_same_pair_hazard_ta: true,
                fs_parent_class: 3,
                fs_aux_control: 3,
            }
        );
        /* Fragment-only barrier (ta=0, frag=1): TA free, 3D class 1 + 0x0a741=0. */
        assert_eq!(
            m5_same_pair_order(10, 105, true, 0, 1, false, Through::Nothing, Through::Newest),
            M5SamePairOrder {
                ta_wait_ts: None,
                skip_same_pair_hazard_ta: true,
                fs_parent_class: 1,
                fs_aux_control: 0,
            }
        );
        /* Exact older TA render (ta=3 -> kick 100 < prev_ts 105, frag=1):
         * TA waits on older kick 100 (overlaps prev_ts 105), 3D uses class 1 + 0x0a741=0. */
        assert_eq!(
            m5_same_pair_order(10, 105, true, 3, 1, false, Through::At(older), Through::Newest),
            M5SamePairOrder {
                ta_wait_ts: Some(100),
                skip_same_pair_hazard_ta: true,
                fs_parent_class: 1,
                fs_aux_control: 0,
            }
        );
        /* Evicted TA render (Through::Newest): conservatively waits on prev_ts. */
        assert_eq!(
            m5_same_pair_order(10, 105, true, 80, 1, false, Through::Newest, Through::Newest),
            M5SamePairOrder {
                ta_wait_ts: Some(105),
                skip_same_pair_hazard_ta: true,
                fs_parent_class: 1,
                fs_aux_control: 0,
            }
        );
        /* Unbarriered same-pair attachment hazard: TA free, 3D class 1 + 0x0a741=0. */
        assert_eq!(
            m5_same_pair_order(10, 105, true, 0, 0, true, Through::Nothing, Through::Nothing),
            M5SamePairOrder {
                ta_wait_ts: None,
                skip_same_pair_hazard_ta: true,
                fs_parent_class: 1,
                fs_aux_control: 0,
            }
        );
        /* Exact disjoint frag suffix (ta=3, frag=3 -> kick 100 < prev_ts 105):
         * when prev is retired, 3D keeps class 3; when prev is in flight, conservatively class 1. */
        assert_eq!(
            m5_same_pair_order(10, 105, false, 3, 3, false, Through::At(older), Through::At(older)),
            M5SamePairOrder {
                ta_wait_ts: Some(100),
                skip_same_pair_hazard_ta: true,
                fs_parent_class: 3,
                fs_aux_control: 3,
            }
        );
        assert_eq!(
            m5_same_pair_order(10, 105, true, 3, 3, false, Through::At(older), Through::At(older)),
            M5SamePairOrder {
                ta_wait_ts: Some(100),
                skip_same_pair_hazard_ta: true,
                fs_parent_class: 1,
                fs_aux_control: 0,
            }
        );
        /* Exact log lookup glue: counts at or past queue start keep full wait (`Newest`);
         * valid in-range counts resolve the newest render on the same pair up to `rseq - prior`. */
        let mut log = queue::RenderLog::new().unwrap();
        log.note(older);
        assert_eq!(
            queue::same_pair_log_through(&log, 11, 3, 0),
            Through::At(older)
        );
        assert_eq!(queue::same_pair_log_through(&log, 11, 3, 1), Through::Nothing);
        assert_eq!(queue::same_pair_log_through(&log, 11, 11, 0), Through::Newest);
        assert_eq!(queue::same_pair_log_through(&log, 11, 20, 0), Through::Newest);
        assert_eq!(queue::same_pair_log_through(&log, 11, 1, 0), Through::Newest);
    }

    #[test]
    fn test_m5_27_2_g17d_policy_words() {
        /* The G17D core type takes its own 27.2 policy words, every other M5 board the common
         * ones (stock `M5PolicyMap::controller_words_for`). */
        let common: &[(usize, u32)] = &[(0x492c, 5000), (0x4a14, 1600)];
        let g17d: &[(usize, u32)] = &[
            (0x4920, 2500),
            (0x4928, 800),
            (0x492c, 1100),
            (0x49e4, 0),
            (0x4a14, 1600),
        ];
        assert_eq!(initdata::m5_27_2_policy_words(&chip::M5_J775D), g17d);
        assert_eq!(initdata::m5_27_2_policy_words(&chip::M5_J714), common);
        assert_eq!(initdata::m5_27_2_policy_words(&chip::M5_J716C), common);
    }

    /// A fake mailbox for `queue::DoorbellBatch`: the doorbells it sent, in order, each with the
    /// holds taken when it rang; the doorbells it refused; and the holds still taken.
    struct FakeMailbox {
        holds: core::cell::Cell<u32>,
        hold_ok: core::cell::Cell<bool>,
        fail: core::cell::Cell<bool>,
        rang: core::cell::Cell<[Option<(queue::DoorbellKey, u32)>; 8]>,
        rang_len: core::cell::Cell<usize>,
        refused: core::cell::Cell<Option<(queue::DoorbellKey, Error)>>,
        refused_len: core::cell::Cell<usize>,
        /// Whether a `FakeQueueLock` is held, and whether it was at each doorbell sent.
        locked: core::cell::Cell<bool>,
        rang_locked: core::cell::Cell<[bool; 8]>,
        /// The holds taken at each `FakeQueueLock::lock`, and at its last unlock.
        holds_at_lock: core::cell::Cell<[u32; 8]>,
        locks: core::cell::Cell<usize>,
        holds_at_unlock: core::cell::Cell<Option<u32>>,
    }

    impl FakeMailbox {
        fn new() -> Self {
            Self {
                holds: core::cell::Cell::new(0),
                hold_ok: core::cell::Cell::new(true),
                fail: core::cell::Cell::new(false),
                rang: core::cell::Cell::new([None; 8]),
                rang_len: core::cell::Cell::new(0),
                refused: core::cell::Cell::new(None),
                refused_len: core::cell::Cell::new(0),
                locked: core::cell::Cell::new(false),
                rang_locked: core::cell::Cell::new([false; 8]),
                holds_at_lock: core::cell::Cell::new([0; 8]),
                locks: core::cell::Cell::new(0),
                holds_at_unlock: core::cell::Cell::new(None),
            }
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

    /// What a pending fake doorbell holds: one of `FakeMailbox::holds`, given back on drop.
    struct FakeHold<'a>(&'a core::cell::Cell<u32>);

    impl Drop for FakeHold<'_> {
        fn drop(&mut self) {
            self.0.set(self.0.get() - 1);
        }
    }

    impl<'a> queue::DoorbellPort for &'a FakeMailbox {
        type Hold = FakeHold<'a>;

        fn hold(&self) -> Option<FakeHold<'a>> {
            let m: &'a FakeMailbox = self;
            if !m.hold_ok.get() {
                return None;
            }
            m.holds.set(m.holds.get() + 1);
            Some(FakeHold(&m.holds))
        }

        fn ring(&self, key: queue::DoorbellKey) -> Result {
            if self.fail.get() {
                return Err(EIO);
            }
            let mut rang = self.rang.get();
            let n = self.rang_len.get();
            if let Some(r) = rang.get_mut(n) {
                *r = Some((key, self.holds.get()));
            }
            self.rang.set(rang);
            let mut locked = self.rang_locked.get();
            if let Some(l) = locked.get_mut(n) {
                *l = self.locked.get();
            }
            self.rang_locked.set(locked);
            self.rang_len.set(n + 1);
            Ok(())
        }

        fn refused(&self, key: queue::DoorbellKey, error: Error) {
            self.refused.set(Some((key, error)));
            self.refused_len.set(self.refused_len.get() + 1);
        }
    }

    /// A queue's lock (`QueueInner`) for `FakeMailbox`: notes the holds taken at each lock and
    /// at its unlock, and whether each doorbell rang under it.
    struct FakeQueueLock<'a>(&'a FakeMailbox);

    impl<'a> FakeQueueLock<'a> {
        fn lock(m: &'a FakeMailbox) -> Self {
            let n = m.locks.get();
            let mut at = m.holds_at_lock.get();
            if let Some(a) = at.get_mut(n) {
                *a = m.holds.get();
            }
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
        queue::DoorbellKey {
            compute,
            dm: 2,
            prio,
        }
    }

    /// A doorbell is held back only for an M5 command whose target was already busy, with
    /// another command of its batch decoded after it, of either engine: never the first kick of
    /// an idle channel or pair, never the batch's last command, never off M5.
    #[test]
    fn test_may_defer_doorbell() {
        use queue::may_defer_doorbell;
        let mut compute = ring::DecodedCmd::zeroed();
        compute.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        let mut render = ring::DecodedCmd::zeroed();
        render.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        for ends_run in [false, true] {
            assert!(may_defer_doorbell(true, true, Some(&compute), ends_run));
            assert!(may_defer_doorbell(true, true, Some(&render), ends_run));
            /* Idle target with a command after it: the first kick rings at once. */
            assert!(!may_defer_doorbell(true, false, Some(&compute), ends_run));
            assert!(!may_defer_doorbell(true, false, Some(&render), ends_run));
            /* Not M5 (G17P, Classic): nothing is ever held back. */
            assert!(!may_defer_doorbell(false, true, Some(&compute), ends_run));
            assert!(!may_defer_doorbell(false, true, Some(&render), ends_run));
            assert!(!may_defer_doorbell(false, true, None, ends_run));
            assert!(!may_defer_doorbell(false, false, None, ends_run));
        }
        compute.has_timestamps = true;
        assert!(!may_defer_doorbell(true, true, Some(&compute), true));
        /* Last command of a batch with more of the kick to read: rings before the next. */
        assert!(!may_defer_doorbell(true, true, None, false));
        assert!(!may_defer_doorbell(true, false, None, false));
        /* Last command of the kick: held for the queue's lock to drop, busy target or idle. */
        assert!(may_defer_doorbell(true, true, None, true));
        assert!(may_defer_doorbell(true, false, None, true));
    }

    /// Keys match exactly when their mailbox messages are equal: the engine never enters the
    /// message (`Firmware::ring_sksm_mailbox_doorbell` sends `0x83 << 48 | dm | prio << 2`), and
    /// a different `dm` or priority is a different message.
    #[test]
    fn test_doorbell_key_same_message() {
        let wire =
            |k: queue::DoorbellKey| (0x83u64 << 48) | u64::from(k.dm) | (u64::from(k.prio) << 2);
        for prio in 0..3u8 {
            let c = doorbell(true, prio);
            let r = doorbell(false, prio);
            assert!(c.same_message(&r));
            assert!(r.same_message(&c));
            assert_eq!(wire(c), wire(r));
            for other in 0..3u8 {
                let o = doorbell(false, other);
                assert_eq!(c.same_message(&o), prio == other);
                assert_eq!(c.same_message(&o), wire(c) == wire(o));
            }
            /* G17P's render message (dm 0) is never the M5 one (dm 2). */
            let g17p = queue::DoorbellKey {
                compute: false,
                dm: 0,
                prio,
            };
            assert!(!c.same_message(&g17p));
            assert_ne!(wire(c), wire(g17p));
        }
    }

    /// A busy burst across engines and targets (compute channel 0, render pair 1, render pair 0,
    /// compute channel 1, all one queue's priority) sends one doorbell, rung by the first
    /// command onto an idle target, with one hold taken while it rang and none after.
    #[test]
    fn test_doorbell_cross_engine_coalesces() {
        let mb = FakeMailbox::new();
        let comp = doorbell(true, 1);
        let rend = doorbell(false, 1);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            /* Compute channel 0, busy, a render next. */
            db.publish(comp, true);
            /* Render pair 1, busy, a render next. */
            db.publish(rend, true);
            /* Render pair 0, busy, a compute next. */
            db.publish(rend, true);
            assert!(db.is_pending());
            assert_eq!(mb.rang_len.get(), 0);
            assert_eq!(mb.holds.get(), 1);
            /* Compute channel 1, idle: rings now, for all four. */
            db.publish(comp, false);
            assert!(!db.is_pending());
            assert_eq!(mb.rang_len.get(), 1);
            assert_eq!(mb.rang(0), Some((comp, 1)));
            assert_eq!(mb.holds.get(), 0);
        }
        assert_eq!(mb.rang_len.get(), 1);
        assert_eq!(mb.refused_len.get(), 0);
    }

    /// An idle target's command rings at once even with a doorbell held back for another engine:
    /// the held one is the same message and goes with it; nothing stays held for the idle one.
    #[test]
    fn test_doorbell_idle_after_other_engine_rings_at_once() {
        let mb = FakeMailbox::new();
        let rend = doorbell(false, 0);
        let comp = doorbell(true, 0);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(rend, true);
            assert_eq!(mb.rang_len.get(), 0);
            db.publish(comp, false);
            assert!(!db.is_pending());
            assert_eq!(mb.rang_len.get(), 1);
            /* The held hold was still taken while the doorbell rang. */
            assert_eq!(mb.rang(0), Some((comp, 1)));
            assert_eq!(mb.holds.get(), 0);
        }
        assert_eq!(mb.rang_len.get(), 1);
    }

    #[test]
    fn test_doorbell_fence_reclaim() {
        let mb = FakeMailbox::new();
        let mut db = queue::DoorbellBatch::new(&mb);
        db.publish(doorbell(true, 1), true);
        let flags = ok!(db.prepare_fence(Ok));
        assert!(flags == GFP_NOWAIT);
        assert_eq!(mb.holds.get(), 1);
        assert_eq!(mb.rang_len.get(), 0);

        let mut attempts = 0;
        let flags = ok!(db.prepare_fence(|flags| {
            attempts += 1;
            if attempts == 1 {
                Err(ENOMEM)
            } else {
                Ok(flags)
            }
        }));
        assert_eq!(attempts, 2);
        assert!(flags == GFP_KERNEL);
        assert_eq!(mb.holds.get(), 0);
        assert_eq!(mb.rang_len.get(), 1);
        assert!(!db.is_pending());
    }

    /// A busy same-engine burst sends one doorbell, at the batch's last command, with the hold
    /// taken while it rang and none left after; an explicit flush at the batch end does too.
    #[test]
    fn test_doorbell_busy_burst_coalesces() {
        let mb = FakeMailbox::new();
        let key = doorbell(true, 1);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(key, true);
            assert!(db.is_pending());
            assert_eq!(mb.holds.get(), 1);
            db.publish(key, true);
            db.publish(key, true);
            /* Still one hold: each deferral takes the new hold before the old one goes. */
            assert_eq!(mb.holds.get(), 1);
            assert_eq!(mb.rang_len.get(), 0);
            /* The last command of the batch defers nothing: it rings for all of them. */
            db.publish(key, false);
            assert!(!db.is_pending());
            assert_eq!(mb.rang_len.get(), 1);
            assert_eq!(mb.rang(0), Some((key, 1)));
            assert_eq!(mb.holds.get(), 0);
        }
        assert_eq!(mb.rang_len.get(), 1);
        assert_eq!(mb.refused_len.get(), 0);

        let mb = FakeMailbox::new();
        let key = doorbell(false, 2);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(key, true);
            db.publish(key, true);
            /* The batch ended (`drained`) with a doorbell held back: one ring, then none. */
            db.flush();
            assert_eq!(mb.rang_len.get(), 1);
            assert_eq!(mb.rang(0), Some((key, 1)));
            assert_eq!(mb.holds.get(), 0);
            db.flush();
        }
        assert_eq!(mb.rang_len.get(), 1);
    }

    /// A command onto an idle target (`may_defer_doorbell` false) rings at once and holds
    /// nothing; so does one whose hold cannot be taken without waiting (a recovery waiting for
    /// the kick gate to drain).
    #[test]
    fn test_doorbell_idle_rings_at_once() {
        let mb = FakeMailbox::new();
        let key = doorbell(true, 0);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(key, false);
            assert!(!db.is_pending());
            assert_eq!(mb.rang_len.get(), 1);
            assert_eq!(mb.rang(0), Some((key, 0)));
            assert_eq!(mb.holds.get(), 0);

            mb.hold_ok.set(false);
            db.publish(key, true);
            assert!(!db.is_pending());
            assert_eq!(mb.rang_len.get(), 2);
            assert_eq!(mb.holds.get(), 0);
        }
        assert_eq!(mb.rang_len.get(), 2);
    }

    /// A doorbell held back with another message (another priority) rings before the newer one,
    /// whether the newer one rings or is held back in turn, across engines too.
    #[test]
    fn test_doorbell_mismatch_rings_older_first() {
        /* Another priority, rung at once: the older rings first, in its own hold. */
        let mb = FakeMailbox::new();
        let p0 = doorbell(false, 0);
        let p2 = doorbell(false, 2);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(p0, true);
            db.publish(p2, false);
        }
        assert_eq!(mb.rang_len.get(), 2);
        assert_eq!(mb.rang(0), Some((p0, 1)));
        assert_eq!(mb.rang(1), Some((p2, 0)));
        assert_eq!(mb.holds.get(), 0);

        /* Another priority and engine, held back in turn: the older rings, the newer waits. */
        let mb = FakeMailbox::new();
        let c1 = doorbell(true, 1);
        let r2 = doorbell(false, 2);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(c1, true);
            db.publish(r2, true);
            assert!(db.is_pending());
            assert_eq!(mb.rang_len.get(), 1);
            /* Both holds taken while the older rang: the newer's was taken first. */
            assert_eq!(mb.rang(0), Some((c1, 2)));
            assert_eq!(mb.holds.get(), 1);
            db.flush();
        }
        assert_eq!(mb.rang_len.get(), 2);
        assert_eq!(mb.rang(1), Some((r2, 1)));
        assert_eq!(mb.holds.get(), 0);

        /* A priority change back and forth rings every change, in order. */
        let mb = FakeMailbox::new();
        let a = doorbell(true, 0);
        let b = doorbell(false, 1);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(a, true);
            db.publish(b, true);
            db.publish(a, true);
            db.publish(b, false);
        }
        assert_eq!(mb.rang_len.get(), 4);
        assert_eq!(mb.rang(0).map(|r| r.0), Some(a));
        assert_eq!(mb.rang(1).map(|r| r.0), Some(b));
        assert_eq!(mb.rang(2).map(|r| r.0), Some(a));
        assert_eq!(mb.rang(3), Some((b, 0)));
        assert_eq!(mb.holds.get(), 0);
    }

    /// Every way out of a batch rings a held-back doorbell exactly once: dropping the batch on
    /// an early exit or error, and an explicit flush before it (a blocked command, a wait). A
    /// refused doorbell is reported once, with its key, and leaves nothing held.
    #[test]
    fn test_doorbell_exit_flushes_and_reports_refusal() {
        /* Early exit: dropped with a doorbell pending. */
        let mb = FakeMailbox::new();
        let key = doorbell(true, 1);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(key, true);
            assert_eq!(mb.rang_len.get(), 0);
            assert_eq!(mb.holds.get(), 1);
        }
        assert_eq!(mb.rang_len.get(), 1);
        assert_eq!(mb.rang(0), Some((key, 1)));
        assert_eq!(mb.holds.get(), 0);

        /* Blocked: flushed before the exit, nothing more on drop. */
        let mb = FakeMailbox::new();
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(key, true);
            db.flush();
            assert_eq!(mb.rang_len.get(), 1);
            assert!(!db.is_pending());
        }
        assert_eq!(mb.rang_len.get(), 1);

        /* A refused flush: reported once, its hold given back, not rung again on drop. */
        let mb = FakeMailbox::new();
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(key, true);
            mb.fail.set(true);
            db.flush();
            assert!(!db.is_pending());
            assert_eq!(mb.holds.get(), 0);
            assert_eq!(mb.refused_len.get(), 1);
            assert_eq!(mb.refused.get(), Some((key, EIO)));
        }
        assert_eq!(mb.refused_len.get(), 1);
        assert_eq!(mb.rang_len.get(), 0);

        /* A refused drop flush is reported too. */
        let mb = FakeMailbox::new();
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(key, true);
            mb.fail.set(true);
        }
        assert_eq!(mb.refused_len.get(), 1);
        assert_eq!(mb.holds.get(), 0);

        /* The older of a mismatch refused: reported with its key; the newer is not rung. */
        let mb = FakeMailbox::new();
        let newer = doorbell(false, 2);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(key, true);
            mb.fail.set(true);
            db.publish(newer, false);
            assert!(!db.is_pending());
        }
        assert_eq!(mb.refused_len.get(), 1);
        assert_eq!(mb.refused.get(), Some((key, EIO)));
        assert_eq!(mb.holds.get(), 0);

        /* The state machine itself surfaces the error. */
        let mut state = queue::DeferredDoorbell::<()>::new();
        assert_eq!(state.publish(key, Some(()), |_| Ok(())), Ok(()));
        assert_eq!(state.flush(|_| Err(EIO)), Err(EIO));
        assert!(!state.is_pending());
        assert_eq!(state.flush(|_| Err(EIO)), Ok(()));
    }

    #[test]
    fn test_backlog_partial_publish() {
        use queue::{requeue_next, Next};

        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(6, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (gate, _) = ok!(slot.push(true));
        assert!(matches!(requeue_next(Some(&gate), true), Next::Done));
        assert!(matches!(requeue_next(Some(&gate), false), Next::Wait(_)));
        assert!(matches!(requeue_next(None, true), Next::Retry));
        assert!(matches!(requeue_next(None, false), Next::Retry));

        for published in [false, true] {
            let mb = FakeMailbox::new();
            let mut db = queue::DoorbellBatch::new(&mb);
            let g = FakeQueueLock::lock(&mb);
            if published {
                db.publish(doorbell(false, 1), true);
            }
            let mut armed = false;
            queue::finish_backlog_pass(g, &mut db, published, || {
                assert!(!mb.locked.get());
                assert_eq!(mb.rang_len.get(), 1);
                assert_eq!(mb.holds.get(), 0);
                armed = true;
            });
            assert_eq!(armed, published);
            assert!(!db.is_pending());
            assert!(!mb.locked.get());
        }
        slot.abort_all(ECANCELED);
    }

    /// A kick's last command, onto an idle target, holds its doorbell for the queue's lock: it
    /// rings once, after the unlock, its kick gate held at the unlock and while it rang, and
    /// given back after.
    #[test]
    fn test_doorbell_last_rings_after_unlock() {
        let mb = FakeMailbox::new();
        let key = doorbell(false, 1);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            let g = FakeQueueLock::lock(&mb);
            db.publish(key, queue::may_defer_doorbell(true, false, None, true));
            assert!(db.is_pending());
            assert_eq!(mb.rang_len.get(), 0);
            assert_eq!(mb.holds.get(), 1);
            queue::unlock_then_ring(g, &mut db);
            assert!(!db.is_pending());
            assert!(!mb.locked.get());
            assert_eq!(mb.holds_at_unlock.get(), Some(1));
            assert_eq!(mb.rang_len.get(), 1);
            assert_eq!(mb.rang(0), Some((key, 1)));
            assert!(!mb.rang_locked(0));
            assert_eq!(mb.holds.get(), 0);
        }
        assert_eq!(mb.rang_len.get(), 1);
        assert_eq!(mb.refused_len.get(), 0);
    }

    /// A busy burst across engines ending a kick sends its one doorbell after the unlock; a
    /// command onto an idle target in the middle of it still rings at once, under the lock.
    #[test]
    fn test_doorbell_burst_then_last_after_unlock() {
        use queue::may_defer_doorbell as defer;
        let mut compute = ring::DecodedCmd::zeroed();
        compute.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        let mut render = ring::DecodedCmd::zeroed();
        render.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        let mb = FakeMailbox::new();
        let comp = doorbell(true, 2);
        let rend = doorbell(false, 2);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            let g = FakeQueueLock::lock(&mb);
            /* Busy compute, a render next; busy render, a compute next. */
            db.publish(comp, defer(true, true, Some(&render), true));
            db.publish(rend, defer(true, true, Some(&compute), true));
            assert_eq!(mb.rang_len.get(), 0);
            /* Idle compute channel, a render next: rings now, under the lock, for all three. */
            db.publish(comp, defer(true, false, Some(&render), true));
            assert_eq!(mb.rang_len.get(), 1);
            assert!(mb.rang_locked(0));
            assert_eq!(mb.holds.get(), 0);
            /* Busy render, a render next; the kick's last render, idle pair. */
            db.publish(rend, defer(true, true, Some(&render), true));
            db.publish(rend, defer(true, false, None, true));
            assert_eq!(mb.rang_len.get(), 1);
            assert_eq!(mb.holds.get(), 1);
            queue::unlock_then_ring(g, &mut db);
            assert_eq!(mb.rang_len.get(), 2);
            assert_eq!(mb.rang(1), Some((rend, 1)));
            assert!(!mb.rang_locked(1));
            assert_eq!(mb.holds.get(), 0);
        }
        assert_eq!(mb.rang_len.get(), 2);
    }

    /// With a recovery waiting for the kick gate to drain, no hold can be taken: the kick's
    /// last doorbell rings at once, under the lock and inside its command's own gate, and the
    /// unlock rings nothing more. A recovery that starts once it is held waits for it: its hold
    /// stays taken across the unlock until it rang.
    #[test]
    fn test_doorbell_last_with_recovery() {
        let mb = FakeMailbox::new();
        let key = doorbell(true, 0);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            let g = FakeQueueLock::lock(&mb);
            mb.hold_ok.set(false);
            db.publish(key, queue::may_defer_doorbell(true, true, None, true));
            assert!(!db.is_pending());
            assert_eq!(mb.rang_len.get(), 1);
            assert!(mb.rang_locked(0));
            assert_eq!(mb.rang(0), Some((key, 0)));
            queue::unlock_then_ring(g, &mut db);
            assert_eq!(mb.rang_len.get(), 1);
        }
        assert_eq!(mb.rang_len.get(), 1);
        assert_eq!(mb.holds.get(), 0);

        let mb = FakeMailbox::new();
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            let g = FakeQueueLock::lock(&mb);
            db.publish(key, true);
            /* A recovery starts now: no new hold, but the held one still counts. */
            mb.hold_ok.set(false);
            assert_eq!(mb.holds.get(), 1);
            queue::unlock_then_ring(g, &mut db);
            assert_eq!(mb.holds_at_unlock.get(), Some(1));
            assert_eq!(mb.rang(0), Some((key, 1)));
            assert!(!mb.rang_locked(0));
            /* Drained once it rang. */
            assert_eq!(mb.holds.get(), 0);
        }
        assert_eq!(mb.rang_len.get(), 1);
    }

    /// A doorbell refused after the unlock (the mailbox gone at teardown) is reported once,
    /// with its key, its hold given back; nothing is rung again on drop.
    #[test]
    fn test_doorbell_last_refused_after_unlock() {
        let mb = FakeMailbox::new();
        let key = doorbell(false, 0);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            let g = FakeQueueLock::lock(&mb);
            db.publish(key, true);
            mb.fail.set(true);
            queue::unlock_then_ring(g, &mut db);
            assert!(!mb.locked.get());
            assert!(!db.is_pending());
            assert_eq!(mb.refused_len.get(), 1);
            assert_eq!(mb.refused.get(), Some((key, EIO)));
            assert_eq!(mb.holds.get(), 0);
        }
        assert_eq!(mb.refused_len.get(), 1);
        assert_eq!(mb.rang_len.get(), 0);
    }

    /// A kick that ends in an error or blocked (`res` an error) rings its held doorbell under
    /// the lock before anything else, as before; the unlock rings nothing more. A kick that
    /// returns before publishing (`Next::Wait`, `Retry`, `Later`, `Idle`) rings nothing.
    #[test]
    fn test_doorbell_error_exit_rings_under_lock() {
        let mb = FakeMailbox::new();
        let key = doorbell(true, 1);
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            let g = FakeQueueLock::lock(&mb);
            db.publish(key, true);
            /* `res.is_err()`: flushed at once. */
            db.flush();
            assert_eq!(mb.rang_len.get(), 1);
            assert!(mb.rang_locked(0));
            assert_eq!(mb.holds.get(), 0);
            queue::unlock_then_ring(g, &mut db);
        }
        assert_eq!(mb.rang_len.get(), 1);

        let mb = FakeMailbox::new();
        {
            let _db = queue::DoorbellBatch::new(&mb);
            let _g = FakeQueueLock::lock(&mb);
        }
        assert_eq!(mb.rang_len.get(), 0);
        assert_eq!(mb.holds.get(), 0);
    }

    /// The backlog worker's kicks, one after another, each ring their last doorbell before the
    /// next takes the queue's lock: no doorbell's kick gate is ever held while the lock is
    /// taken, which a submitter waiting in the gate for a recovery could be holding.
    #[test]
    fn test_doorbell_never_held_across_relock() {
        let mb = FakeMailbox::new();
        let keys = [doorbell(true, 1), doorbell(false, 1), doorbell(false, 1)];
        for (i, key) in keys.iter().enumerate() {
            let mut db = queue::DoorbellBatch::new(&mb);
            let g = FakeQueueLock::lock(&mb);
            db.publish(*key, queue::may_defer_doorbell(true, i != 0, None, true));
            assert_eq!(mb.holds.get(), 1);
            queue::unlock_then_ring(g, &mut db);
            assert_eq!(mb.rang_len.get(), i + 1);
            assert!(!mb.rang_locked(i));
        }
        assert_eq!(mb.locks.get(), 3);
        for i in 0..3 {
            assert_eq!(mb.holds_at_lock(i), 0);
        }
        assert_eq!(mb.holds.get(), 0);
    }

    /// A ray-query entry with `layout` and Mesa's G17P tables (`hk_queue.c`: 0x4000 bytes at
    /// `pool`, entries 1..113, default program 0x10010020000 with control 0x16000000000).
    fn mesa_ray_query(layout: u64, pool: u64) -> uapi::drm_aurora_ray_query {
        uapi::drm_aurora_ray_query {
            scs_layout: layout,
            auxiliary: 0,
            pad: 0,
            intersection_pool: pool,
            intersection_pool_bytes: 0x4000,
            intersection_first: 1,
            intersection_count: 112,
            intersection_default_program: 0x100_1002_0000,
            intersection_default_control: 0x160_0000_0000,
        }
    }

    /// Gen1 scratch of Mesa's three G17P ray-query layouts (`hk_gen1_ray_query_scs_layout`)
    /// sized as stock sizes it (g17/fw/compute.rs `ScratchRequest::new`): 791 pages per core is
    /// stock's own compute-pool test value (g17/fw/compute_pool.rs:73-78), 989 its sizing note
    /// for Mesa's layout (g16/hw.rs:1386-1391); its words are the native formulas.
    #[test]
    fn test_rt_gen1_scratch_matches_stock() {
        let cases: [(u64, u16, u64, u64, u64); 4] = [
            (0x0028_0000_6000_0070, 791, 0x40317, 0x160_0000, 0x70),
            (0x0058_0000_6001_0070, 827, 0x4033b, 0x160_0000, 0x70),
            (0x0130_0000_6001_0070, 989, 0x403dd, 0x160_0000, 0x70),
            /* Stock's descriptor fixture: one clique, depth 8, one user byte. */
            ((1 << 32) | (1 << 24) | 8, 90, 0x1005a, 0x101_0000, 8),
        ];
        for (layout, pages, size, window, stack) in cases {
            let s = ok!(rt::Gen1Scratch::new(layout));
            assert!(s.enabled());
            assert_eq!(s.pages(), pages);
            assert_eq!(s.size_word(), size);
            assert_eq!(s.window_word(), window);
            assert_eq!(s.stack_word(), stack);
            assert_eq!(s.tail_word(rt::G17P_TAIL), 8);
        }
        /* Depth and cliques without a payload ask for nothing: the disabled words. */
        let none = ok!(rt::Gen1Scratch::new(0x6000_0070));
        assert!(!none.enabled());
        assert_eq!(
            (
                none.size_word(),
                none.window_word(),
                none.stack_word(),
                none.tail_word(8)
            ),
            (0, 0xff_0000, 8, 0)
        );
        /* More pages than the 16-bit request holds. */
        assert!(rt::Gen1Scratch::new(0xffff_ffff_ffff_ffff).is_err());
    }

    /// G17P compute pools for a dispatch's scratch, stock's `compute_pool` tests
    /// (g17/fw/compute_pool.rs:52-88).
    #[test]
    fn test_rt_g17p_compute_blocks_match_stock() {
        assert_eq!(rt::g17p_compute_blocks(5, 0), Ok(21));
        assert_eq!(rt::g17p_compute_blocks(16, 0), Ok(48));
        assert_eq!(rt::g17p_compute_blocks(20, 791), Ok(60 + 63));
        assert_eq!(rt::g17p_compute_blocks(5, 791), Ok(21 + 16));
        assert_eq!(rt::g17p_compute_blocks(400, 0), Err(E2BIG));
        assert_eq!(rt::g17p_compute_blocks(0, 0), Err(EINVAL));
        /* Mesa's default layout on the A18 Pro's five and six cores. */
        assert_eq!(rt::g17p_compute_blocks(5, 989), Ok(41));
        assert_eq!(rt::g17p_compute_blocks(6, 989), Ok(45));
    }

    /// Intersection tables and the compute and render-stage rules (stock `IntersectionTables`,
    /// g17/fw/compute.rs:270-355; `RayQueryStage::parse`, g17/fw/render_rt.rs:35-46): Mesa's
    /// tables give AGXMetalG17P's six words; malformed ones, a compute auxiliary word on G17P, a
    /// stage with scratch but no tables, and a set pad are refused.
    #[test]
    fn test_rt_tables_and_ray_rules() {
        let layout = 0x0130_0000_6001_0070;
        let q = mesa_ray_query(layout, 0x10_0040_0000);
        let c = ok!(rt::ComputeRay::new(&q, rt::Tier::G17p));
        assert!(c.traces() && c.scratch());
        assert_eq!(
            c.tables.gen1_words(),
            [
                0x10_0040_0080,
                0xc000_3800,
                0x6f_0000_0000,
                0x3feff,
                0x100_1002_0000,
                0x160_0000_0000
            ]
        );
        assert_eq!(
            rt::ComputeRay::new(&q, rt::Tier::None).err(),
            Some(EOPNOTSUPP)
        );
        let none = rt::ComputeRay::default();
        assert!(!none.traces() && none.tables.gen1_words() == [0; 6]);
        let bad = |edit: &dyn Fn(&mut uapi::drm_aurora_ray_query)| {
            let mut b = q;
            edit(&mut b);
            rt::ComputeRay::new(&b, rt::Tier::G17p).err()
        };
        assert_eq!(bad(&|b| b.intersection_pool += 0x1000), Some(EINVAL));
        assert_eq!(bad(&|b| b.intersection_count = 0), Some(EINVAL));
        assert_eq!(bad(&|b| b.intersection_count = 128), Some(EINVAL));
        assert_eq!(bad(&|b| b.intersection_default_control = 0), Some(EINVAL));
        assert_eq!(bad(&|b| b.pad = 1), Some(EINVAL));
        assert_eq!(bad(&|b| b.auxiliary = 8), Some(EINVAL));
        assert_eq!(bad(&|b| b.auxiliary = 4), Some(EINVAL));
        /* No tables, no other table word. */
        assert_eq!(
            bad(&|b| {
                b.intersection_pool = 0;
                b.intersection_pool_bytes = 0;
            }),
            Some(EINVAL)
        );
        /* A render stage: tables and scratch together, its auxiliary word 8..=32. */
        assert!(ok!(rt::StageRay::new(&q)).enabled());
        let mut aux = q;
        aux.auxiliary = 32;
        assert!(rt::StageRay::new(&aux).is_ok());
        let mut lone = q;
        lone.scs_layout = 0;
        assert_eq!(rt::StageRay::new(&lone).err(), Some(EINVAL));
        let zero: uapi::drm_aurora_ray_query = Default::default();
        assert!(!ok!(rt::StageRay::new(&zero)).enabled());
    }

    /// A G17P dispatch with ray-traversal scratch: the SCS enable `0x017d9 = 1` first, every
    /// checkpoint one later, the table and scratch words where the disabled ones were (stock
    /// `ComputeDescriptor::write_zeroed`, g17/fw/compute.rs:413-470, 647-668), and its kick
    /// header bit 61 with the first array binding one longer (g17/fw/kick.rs:475, 501-503;
    /// `register_bindings`, g17/fw/compute.rs:736-751).
    #[test]
    fn test_g17p_compute_ray_words_and_kick() {
        let mut d = [0u8; 0x1000];
        let mut args = cmd::SksmComputeArgs {
            preempt_gva: 0x70_0410_0000,
            operand_gva: 0x70_0412_0000,
            usage_gva: 0x70_0411_0000,
            free_list_slot: 1,
            qid: 1,
            num_clusters: 1,
            ..compute_args()
        };
        cmd::encode_sksm_compute_g17p(&mut d, &args);
        let plain = descriptor_regs(&d, 0x40, usize::from(rd16(&d, 0x748)));
        assert_eq!(compute_checkpoints(&d), [39, 40, 40, 41]);
        assert_eq!(plain.len(), 41);
        assert!(plain.iter().all(|&(r, _)| r != 0x017d9));
        args.ray = ok!(rt::ComputeRay::new(
            &mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000),
            rt::Tier::G17p
        ));
        cmd::encode_sksm_compute_g17p(&mut d, &args);
        let rq = descriptor_regs(&d, 0x40, usize::from(rd16(&d, 0x748)));
        assert_eq!(compute_checkpoints(&d), [40, 41, 41, 42]);
        assert_eq!(rq.len(), 42);
        assert_eq!(rq.first().copied(), Some((0x017d9, 1)));
        let value = |r: u32| rq.iter().find(|&&(x, _)| x == r).map(|&(_, v)| v);
        assert_eq!(value(0x1a089), Some(0x10_0040_0080));
        assert_eq!(value(0x1a091), Some(0xc000_3800));
        assert_eq!(value(0x1a059), Some(0x6f_0000_0000));
        assert_eq!(value(0x1a061), Some(0x3feff));
        assert_eq!(value(0x1a0b9), Some(0x100_1002_0000));
        assert_eq!(value(0x1a0c1), Some(0x160_0000_0000));
        assert_eq!(value(0x101d1), Some(0x403dd));
        assert_eq!(value(0x0d479), Some(8));
        assert_eq!(value(0x1a0e9), Some(0x70));
        let mut aux_args = args;
        aux_args.ray.auxiliary = 0x1234_5678;
        cmd::encode_sksm_compute_g17p(&mut d, &aux_args);
        let aux_rq = descriptor_regs(&d, 0x40, usize::from(rd16(&d, 0x748)));
        let aux_val = |r: u32| aux_rq.iter().find(|&&(x, _)| x == r).map(|&(_, v)| v);
        assert_eq!(aux_val(0x0d479), Some(0x1234_5678));
        assert_eq!(value(0x1a141), Some(0));
        assert_eq!(value(0x107a1), Some(0x160_0000));
        /* Everything else in order, as without scratch. */
        assert!(rq
            .iter()
            .skip(1)
            .zip(plain.iter())
            .all(|(&(a, _), &(b, _))| a == b));
        let mut ke = [0u8; 0x200];
        for scs in [false, true] {
            cmd::encode_sksm_kick_entry(
                &mut ke,
                33,
                2,
                1,
                0,
                true,
                &[],
                0xffff_fc20_0010_0000,
                0x70_0404_0000,
                0xffff_fc20_0020_0000,
                32,
                6,
                false,
                false,
                false,
                false,
                false,
                scs,
            );
            let hdr = rd64(&ke, 0);
            let r0 = rd64(&ke, 0x150);
            assert_eq!(hdr >> 61 & 1, u64::from(scs));
            assert_eq!(r0 >> 43, 39 + u64::from(scs));
        }
    }

    /// Gen2 (M5) scratch as stock sizes and encodes it (g17/fw/m5/compute.rs `ScratchRequest`,
    /// 192-243). The values are those of stock's code built for the host on the same layouts:
    /// Mesa's M5 layout, stock's descriptor fixture, two levels (a third level's state), Mesa's
    /// G17P layouts read as Gen2 (cliques alone enable it, unlike Gen1), and a deep stack.
    #[test]
    fn test_rt_gen2_scratch_matches_stock() {
        let cases: [(u64, u16, u64, u64, u64, u64); 6] = [
            (
                0x0080_0000_2801_00e8,
                0x2d8,
                0x302d8,
                0x128_0000,
                0xe8,
                0x12d_4000,
            ),
            (
                (1 << 32) | (1 << 24) | 8,
                0x6a,
                0x1006a,
                0x101_0000,
                8,
                0x6_8800,
            ),
            (0x0102_0008, 0x6a, 0x1006a, 0x101_0000, 8, 0x306_8800),
            (
                0x0130_0000_6001_0070,
                0x3f3,
                0x403f3,
                0x160_0000,
                0x70,
                0x13e_c000,
            ),
            (0x6000_0070, 0x309, 0x40309, 0x160_0000, 0x70, 0x30_8000),
            (
                0x0001_0101_0400,
                0xaa,
                0x100aa,
                0x101_0000,
                0x400,
                0x10a_8000,
            ),
        ];
        for (layout, pages, size, window, stack, driver) in cases {
            let s = ok!(rt::Gen2Scratch::new(layout));
            assert!(s.enabled());
            assert_eq!(
                (
                    s.pages(),
                    s.size_word(),
                    s.window_word(),
                    s.stack_word(),
                    s.driver_word()
                ),
                (pages, size, window, stack, driver)
            );
        }
        /* No cliques, no scratch: the disabled words. */
        let none = ok!(rt::Gen2Scratch::new(0x0001_0000_00ff_ffff));
        assert!(!none.enabled());
        assert_eq!(
            (
                none.pages(),
                none.size_word(),
                none.window_word(),
                none.stack_word(),
                none.driver_word()
            ),
            (0, 0, 0xff_0000, 8, 0)
        );
        /* The driver section's end past 24 bits; more pages than 16 bits hold. */
        assert_eq!(rt::Gen2Scratch::new(0x0100_ffff).err(), Some(EINVAL));
        assert_eq!(rt::Gen2Scratch::new(0xffff_ff00_0000).err(), Some(EINVAL));
    }

    /// An M5 dispatch's ray state (stock g17/command.rs:1003-1060): tables and Gen2 scratch
    /// independent, the auxiliary allocation only with scratch and otherwise unchecked, the
    /// reserved word zero; the table words stock's (`IntersectionTables::words`); every M5 takes
    /// compute ray queries and no render stage (`render_ray_query: false`).
    #[test]
    fn test_rt_m5_compute_ray_rules() {
        let mut q = mesa_ray_query(0x0080_0000_2801_00e8, 0x10_0040_0000);
        q.auxiliary = 16;
        let c = ok!(rt::ComputeRay::new(&q, rt::Tier::M5));
        assert!(c.traces() && c.scratch() && !c.gen1.enabled());
        assert_eq!((c.gen2.pages(), c.auxiliary), (0x2d8, 16));
        assert_eq!(
            c.tables.m5_words(),
            [
                0x8_0010_0040_0080,
                0xc000_3800,
                0x10_0040_0000,
                1,
                0x100_1002_0000,
                0x160_0000_0000
            ]
        );
        let edit = |f: &dyn Fn(&mut uapi::drm_aurora_ray_query)| {
            let mut b = q;
            f(&mut b);
            rt::ComputeRay::new(&b, rt::Tier::M5)
        };
        assert!(edit(&|b| b.auxiliary = 0x1000).is_ok());
        assert_eq!(edit(&|b| b.pad = 1).err(), Some(EINVAL));
        assert_eq!(edit(&|b| b.scs_layout = 0x0100_ffff).err(), Some(EINVAL));
        assert_eq!(edit(&|b| b.scs_layout = 0).err(), Some(EINVAL));
        let tables = ok!(edit(&|b| {
            b.scs_layout = 0;
            b.auxiliary = 0;
        }));
        assert!(tables.traces() && !tables.scratch());
        let lone = ok!(edit(&|b| {
            b.intersection_pool = 0;
            b.intersection_pool_bytes = 0;
            b.intersection_first = 0;
            b.intersection_count = 0;
            b.intersection_default_program = 0;
            b.intersection_default_control = 0;
        }));
        assert!(lone.scratch() && !lone.tables.enabled());
        assert_eq!(lone.tables.m5_words(), [0; 6]);
        assert_eq!(edit(&|b| b.intersection_count = 0).err(), Some(EINVAL));
        let mut m5 = 0;
        for spec in crate::chip::CHIPS.iter().filter(|s| s.is_m5_family()) {
            assert_eq!(ring::rt_tier(spec), rt::Tier::M5);
            assert!(!ring::render_ray(spec));
            m5 += 1;
        }
        assert_eq!(m5, 4);
    }

    /// An M5 dispatch with ray-query scratch, with and without matrix: `0x17e1 = 1` first (before
    /// matrix's `0x17f1`), `0x17d9 = 1` before matrix's `0x17e9` ahead of `0x10099`, every
    /// checkpoint two later, the table and scratch words where the disabled ones were, and its
    /// kick entry's bit 61 and first array binding (stock g17/fw/m5/compute.rs
    /// `RegisterArgs::write`, `bindings`, 300-470). The same words as stock's encoder on these
    /// inputs (word compare).
    #[test]
    fn test_m5_compute_ray_words_and_kick() {
        let mut d = [0u8; 0x1000];
        let mut q = mesa_ray_query(0x0080_0000_2801_00e8, 0x10_0040_0000);
        q.auxiliary = 16;
        let ray = ok!(rt::ComputeRay::new(&q, rt::Tier::M5));
        for matrix_ops in [false, true] {
            let m = u16::from(matrix_ops);
            let mut args = cmd::SksmComputeArgs {
                matrix_ops,
                ..compute_args()
            };
            cmd::encode_sksm_compute_m5(&mut d, &args);
            let plain = descriptor_regs(&d, 0x40, usize::from(rd16(&d, 0x748)));
            assert_eq!(
                compute_checkpoints(&d),
                [37 + 2 * m, 39 + 2 * m, 39 + 2 * m, 40 + 2 * m]
            );
            let pv = |r: u32| plain.iter().find(|&&(x, _)| x == r).map(|&(_, v)| v);
            assert_eq!(pv(0x1a089), Some(0));
            assert_eq!(pv(0x101d1), Some(0));
            assert_eq!(pv(0x0d479), Some(0));
            assert_eq!(pv(0x1a0e9), Some(8));
            assert_eq!(pv(0x1a141), Some(0));
            assert_eq!(pv(0x107a1), Some(0xff_0000 | (u64::from(m) << 25)));
            assert!(plain.iter().all(|&(r, _)| r != 0x17e1 && r != 0x17d9));
            args.ray = ray;
            cmd::encode_sksm_compute_m5(&mut d, &args);
            let rq = descriptor_regs(&d, 0x40, usize::from(rd16(&d, 0x748)));
            assert_eq!(
                compute_checkpoints(&d),
                [39 + 2 * m, 41 + 2 * m, 41 + 2 * m, 42 + 2 * m]
            );
            assert_eq!(rq.len(), plain.len() + 2);
            assert_eq!(rq.first().copied(), Some((0x17e1, 1)));
            if matrix_ops {
                assert_eq!(rq.get(1).copied(), Some((0x17f1, 1)));
            }
            let at = |r: u32| rq.iter().position(|&(x, _)| x == r);
            let last = ok!(at(0x10099));
            assert_eq!(at(0x17d9), Some(last - 1 - usize::from(matrix_ops)));
            if matrix_ops {
                assert_eq!(at(0x17e9), Some(last - 1));
            }
            let value = |r: u32| rq.iter().find(|&&(x, _)| x == r).map(|&(_, v)| v);
            assert_eq!(value(0x17d9), Some(1));
            assert_eq!(value(0x1a089), Some(0x8_0010_0040_0080));
            assert_eq!(value(0x1a091), Some(0xc000_3800));
            assert_eq!(value(0x1a059), Some(0x10_0040_0000));
            assert_eq!(value(0x1a061), Some(1));
            assert_eq!(value(0x1a0b9), Some(0x100_1002_0000));
            assert_eq!(value(0x1a0c1), Some(0x160_0000_0000));
            assert_eq!(value(0x101d1), Some(0x302d8));
            assert_eq!(value(0x0d479), Some(16));
            assert_eq!(value(0x1a0e9), Some(0xe8));
            assert_eq!(value(0x1a141), Some(0x12d_4000));
            assert_eq!(value(0x107a1), Some(0x128_0000 | (u64::from(m) << 25)));
            /* Everything else in order, as without scratch. */
            let mut rest = rq.iter().filter(|&&(r, _)| r != 0x17e1 && r != 0x17d9);
            assert!(plain
                .iter()
                .all(|&(a, _)| rest.next().map(|&(b, _)| b) == Some(a)));
            let mut ke = [0u8; 0x200];
            for scs in [false, true] {
                cmd::encode_sksm_kick_entry(
                    &mut ke,
                    32,
                    2,
                    1,
                    0,
                    true,
                    &[],
                    0xffff_fc20_0010_0000,
                    0x70_0404_0000,
                    0xffff_fc20_0020_0000,
                    32,
                    6,
                    true,
                    false,
                    false,
                    false,
                    matrix_ops,
                    scs,
                );
                let hdr = rd64(&ke, 0);
                let r0 = rd64(&ke, 0x150);
                assert_eq!(hdr >> 61 & 1, u64::from(scs));
                assert_eq!(hdr >> 63, u64::from(matrix_ops));
                assert_eq!(
                    r0 >> 43,
                    37 + 2 * u64::from(scs) + 2 * u64::from(matrix_ops)
                );
            }
        }
    }

    /// An M5 dispatch's pool holds its ray-query scratch: per enabled core the scratch pages,
    /// their inventory and the auxiliary allocation (at least eight pages), and spill state's
    /// twelve execution pages (stock `M5Policy::plan_compute_scs`, g17/render_resources.rs:
    /// 370-401; `RenderBudget::{compute_scs_requirements, sizes}`, g17/fw/m5/pool_budget.rs:
    /// 75-125). Reference values: that code of stock's built for the host on the same inputs,
    /// (minimum, ideal, blocks, resource flags, pressure); without scratch, the plain plan's.
    #[test]
    fn test_m5_compute_scs_plan_matches_stock() {
        let policy = ok!(j714s_policy());
        let p16 = ok!(resources::M5Policy::new(&chip::M5_J714, &[0xff, 0xff], 10));
        let mesa = ok!(rt::Gen2Scratch::new(0x0080_0000_2801_00e8)).pages();
        let fixture = ok!(rt::Gen2Scratch::new((1 << 32) | (1 << 24) | 8)).pages();
        #[allow(clippy::type_complexity)]
        let cases: [(bool, [u32; 6], u8, u16, u32, u64, u64, usize, u64, u32); 16] = [
            (
                false,
                [0, 0, 0, 0, 0, 64],
                2,
                0,
                0,
                0x180_0000,
                0x380_0000,
                14,
                0x54b,
                0xf5,
            ),
            (
                false,
                [0, 0, 0, 0, 0, 64],
                2,
                mesa,
                0,
                0x540_0000,
                0x740_0000,
                29,
                0x54b,
                0xf5,
            ),
            (
                false,
                [0, 0, 0, 0, 0, 64],
                2,
                mesa,
                16,
                0x540_0000,
                0x740_0000,
                29,
                0x54b,
                0xf5,
            ),
            (
                false,
                [0, 0, 0, 0, 0, 64],
                2,
                fixture,
                300,
                0x3c0_0000,
                0x580_0000,
                22,
                0x54b,
                0xf5,
            ),
            (
                false,
                [0, 0, 0, 0, 0, 64],
                0,
                mesa,
                16,
                0x5c0_0000,
                0x7c0_0000,
                31,
                0x54b,
                0xa3,
            ),
            (
                false,
                [0, 0, 0, 0, 0, 64],
                0,
                fixture,
                300,
                0x440_0000,
                0x600_0000,
                24,
                0x54b,
                0xa3,
            ),
            (
                false,
                [2048, 0, 0, 0, 0, 1024],
                2,
                mesa,
                0,
                0x840_0000,
                0xec0_0000,
                59,
                0x94b,
                0x200,
            ),
            (
                false,
                [2048, 0, 0, 0, 0, 1024],
                2,
                mesa,
                16,
                0x880_0000,
                0xec0_0000,
                59,
                0x94b,
                0x200,
            ),
            (
                false,
                [2048, 0, 0, 0, 0, 1024],
                0,
                mesa,
                16,
                0x900_0000,
                0xf40_0000,
                61,
                0x94b,
                0x200,
            ),
            (
                false,
                [2048, 0, 0, 0, 0, 1024],
                2,
                fixture,
                300,
                0x6c0_0000,
                0xd00_0000,
                52,
                0x94b,
                0x200,
            ),
            (
                false,
                [0, 0, 0, 0, 32768, 1024],
                2,
                mesa,
                16,
                0x5c0_0000,
                0x740_0000,
                29,
                0x40054b,
                0x102,
            ),
            (
                true,
                [0, 0, 0, 0, 0, 64],
                2,
                mesa,
                16,
                0x440_0000,
                0x5c0_0000,
                23,
                0x54b,
                0xf5,
            ),
            (
                true,
                [2048, 0, 0, 0, 0, 1024],
                0,
                mesa,
                16,
                0x740_0000,
                0xc40_0000,
                49,
                0x94b,
                0x200,
            ),
            (
                true,
                [0, 0, 0, 0, 32768, 1024],
                2,
                mesa,
                0,
                0x4c0_0000,
                0x5c0_0000,
                23,
                0x40054b,
                0x102,
            ),
            (
                true,
                [0, 0, 0, 0, 32768, 1024],
                2,
                mesa,
                16,
                0x4c0_0000,
                0x600_0000,
                24,
                0x40054b,
                0x102,
            ),
            (
                true,
                [0, 0, 0, 0, 32768, 1024],
                0,
                mesa,
                16,
                0x540_0000,
                0x640_0000,
                25,
                0x40054b,
                0xac,
            ),
        ];
        for (small, p, prio, pages, aux, minimum, ideal, blocks, flags, pressure) in cases {
            let pol = if small { &p16 } else { &policy };
            let mut demand = pol.demand();
            ok!(demand.include_compute(resources::ComputeStorage {
                primary_bytes: p[0],
                secondary_bytes: p[1],
                linked_bytes: p[2],
                minimum_primary_bytes: p[3],
                threadgroup_bytes: p[4],
                threads: p[5],
            }));
            let plan = ok!(pol.plan(&demand, prio, pages, aux));
            assert_eq!(
                (
                    plan.minimum_bytes,
                    plan.ideal_bytes,
                    plan.geometry.blocks,
                    plan.resource_control(),
                    plan.pressure
                ),
                (minimum, ideal, blocks, flags, pressure)
            );
        }
    }

    /// A G17P compute graph still running a command with ray-traversal scratch is never killed
    /// unless its context's compute failed (stock `exit_candidate`,
    /// g17/queue/compute/exit.rs:100-121).
    #[test]
    fn test_graph_release_spares_traversal() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{graph_release, GraphRelease};
        assert_eq!(
            graph_release(true, false, false, false, false, false, true),
            GraphRelease::Quarantine { kill: false }
        );
        assert_eq!(
            graph_release(true, false, false, false, false, true, true),
            GraphRelease::Quarantine { kill: true }
        );
        assert_eq!(
            graph_release(true, false, true, false, false, false, true),
            GraphRelease::Release
        );
        /* A traversal the watchdog failed still runs: its fence ends, so it holds no other
         * client out, but its queue is not killed until firmware retires it or a GPU restart
         * discards it (the J700 hang row: a kill crashed the firmware 7 ms later). */
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(32, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (f, s) = ok!(slot.push(true));
        slot.set_ray(s, true, true);
        assert!(slot.traversal_running());
        slot.time_out_all(ETIMEDOUT);
        assert_eq!(slot.in_flight(), 0);
        assert!(shim::fence_is_signaled(f.raw()));
        assert!(slot.traversal_running());
        assert_eq!(slot.retire_hardirq(s, 1), 0);
        assert!(!slot.traversal_running());
        let (_g, s2) = ok!(slot.push(true));
        slot.set_ray(s2, true, true);
        slot.time_out_all(ETIMEDOUT);
        assert!(slot.traversal_running());
        slot.end_held_traversal();
        assert!(!slot.traversal_running());
        /* A command without scratch is not one. */
        let (_h, s3) = ok!(slot.push(true));
        slot.set_ray(s3, true, false);
        slot.time_out_all(ETIMEDOUT);
        assert!(!slot.traversal_running());
    }

    /// A long job, one that traces rays or builds acceleration structures, gets four polls on
    /// top of its allowance before the sharing and blocker rules (stock `renew_execution`,
    /// g17/timeout.rs:17-22, 151-157; `false_timeout`, g17/job.rs:617-660).
    #[test]
    fn test_sksm_long_job_execution_renewals() {
        use fw::{sksm_head_watch, sksm_renewal, HeadWatch, Renewal};
        let mut h = HeadWatch::default();
        for at in [2000, 4000, 6000, 8000] {
            assert_eq!(
                sksm_renewal(&mut h, at, 2000, true, false, None),
                Some(Renewal::Execution)
            );
        }
        assert_eq!(h.execution, 4);
        assert_eq!(sksm_renewal(&mut h, 10_000, 2000, true, false, None), None);
        /* Then the sharing rule, as for any job. */
        assert_eq!(
            sksm_renewal(&mut h, 10_000, 2000, true, true, None),
            Some(Renewal::Shared)
        );
        let mut short = HeadWatch::default();
        assert_eq!(
            sksm_renewal(&mut short, 2000, 2000, false, false, None),
            None
        );
        /* A restart's replay keeps the execution renewals it had, as stock keeps a job's
         * timeout data (g17/job.rs:605-616). */
        let kept = sksm_head_watch(5, Some(h.account()), 2_000_000_000);
        assert_eq!(kept.execution, 4);
    }

    /// G17P render pools for a queue's ray-query reservation, stock's `render_rt` tests
    /// (g17/fw/render_rt.rs:119-157), and Mesa's default layout in both stages on the A18 Pro.
    #[test]
    fn test_rt_g17p_render_blocks_match_stock() {
        for (cores, clusters) in [(5, 1), (6, 1), (8, 1), (10, 1), (16, 2), (20, 2)] {
            assert_eq!(rt::g17p_render_blocks(cores, clusters, [0, 0], 1), Ok(44));
        }
        assert_eq!(rt::g17p_render_blocks(32, 4, [0, 0], 1), Ok(96));
        assert_eq!(rt::g17p_render_blocks(40, 4, [0, 0], 1), Ok(120));
        assert_eq!(rt::g17p_render_blocks(8, 4, [0, 0], 1), Ok(44));
        assert_eq!(rt::g17p_render_blocks(64, 8, [0, 0], 2), Ok(192));
        assert_eq!(rt::g17p_render_blocks(80, 8, [0, 0], 2), Ok(240));
        assert_eq!(rt::g17p_render_blocks(20, 2, [64, 64], 1), Ok(44 + 12));
        assert_eq!(rt::g17p_render_blocks(32, 4, [64, 64], 1), Ok(96 + 19));
        assert_eq!(rt::g17p_render_blocks(40, 4, [64, 64], 1), Ok(120 + 23));
        assert_eq!(rt::g17p_render_blocks(0, 4, [0, 0], 1), Err(EINVAL));
        assert_eq!(rt::g17p_render_blocks(32, 0, [0, 0], 1), Err(EINVAL));
        assert_eq!(rt::g17p_render_blocks(400, 4, [0, 0], 1), Err(E2BIG));
        assert_eq!(rt::g17p_render_blocks(5, 1, [989, 989], 1), Ok(84));
        assert_eq!(rt::g17p_render_blocks(6, 1, [989, 989], 1), Ok(91));
    }

    /// QUEUE_CREATE's render reservation: zero reserves nothing anywhere; a layout is taken on
    /// the A18 Pro (stock `reserve_render_scs`, g17/queue/mod.rs:736-743) and refused where
    /// renders run no ray queries.
    #[test]
    fn test_render_scs_reservation() {
        let layout = 0x0130_0000_6001_0070;
        let a18 = ok!(chip::CHIPS.iter().find(|c| c.chip_id == 0x8140));
        let m5 = ok!(chip::CHIPS.iter().find(|c| c.chip_id == 0x6050));
        assert_eq!(
            queue::render_scs_pages(a18, 5, 1, [layout, 0]),
            Ok([989, 0])
        );
        assert_eq!(queue::render_scs_pages(m5, 20, 2, [0, 0]), Ok([0, 0]));
        assert_eq!(
            queue::render_scs_pages(m5, 20, 2, [layout, layout]).err(),
            Some(EOPNOTSUPP)
        );
        assert_eq!(
            queue::render_scs_pages(a18, 5, 1, [0xffff_ffff_ffff_ffff, 0]).err(),
            Some(EINVAL)
        );
    }

    /// The G17P pool window: the two gaps the graphs' fixed slots leave in Mesa's kernel hole,
    /// shared first fit by grown compute and render pools; `None` while no gap has room, which
    /// the backlog worker waits on (a growth's ENOSPC, `pool_va_room`); a pool no gap could
    /// ever hold refused at once (E2BIG), at its submission or QUEUE_CREATE.
    #[test]
    fn test_g17p_pool_window() {
        use target::{VaArena, G17P_POOL_MAX_BYTES, G17P_POOL_WINDOW};
        let [lo, hi] = G17P_POOL_WINDOW;
        assert_eq!((lo.start, lo.end), (0x70_4400_0000, 0x70_6000_0000));
        assert_eq!((hi.start, hi.end), (0x70_e000_0000, 0x71_0000_0000));
        /* Clear of the compute slots [0x70_0400_0000, 0x70_4400_0000) and the render slots
         * [0x70_6000_0000, 0x70_e000_0000), inside the hole [0x70_0000_0000, 0x71_0000_0000). */
        assert!(lo.start >= 0x70_4400_0000 && lo.end <= 0x70_6000_0000);
        assert!(hi.start >= 0x70_e000_0000 && hi.end <= 0x71_0000_0000);
        let bytes = |blocks| queue::SksmPoolLayout::g17p_with_blocks(true, 0, blocks).total as u64;
        /* Neo's largest render pool, Mesa's layout in both stages on 6 cores: 91 blocks. */
        let pool = bytes(91);
        assert_eq!(pool, 0x21_0000 + 91 * 0x10_0000);
        let mut a = VaArena::new(lo.start, lo.end);
        for i in 0..4 {
            assert_eq!(
                a.try_alloc(pool, chip::PAGE_SIZE as u64),
                Ok(Some(lo.start + i * pool))
            );
        }
        assert_eq!(a.try_alloc(pool, chip::PAGE_SIZE as u64), Ok(None));
        assert!(a.contains(lo.start + pool) && !a.contains(lo.end));
        a.free(lo.start + pool);
        assert_eq!(
            a.try_alloc(pool, chip::PAGE_SIZE as u64),
            Ok(Some(lo.start + pool))
        );
        assert_eq!(a.alloc(pool, chip::PAGE_SIZE as u64), Err(ENOMEM));
        /* The largest pool the larger gap holds, and none beyond. */
        assert!(bytes(509) <= G17P_POOL_MAX_BYTES && bytes(510) > G17P_POOL_MAX_BYTES);
        assert_eq!(queue::g17p_pool_fits(509), Ok(()));
        assert_eq!(queue::g17p_pool_fits(510), Err(E2BIG));
        assert_eq!(queue::g17p_pool_fits(rt::G17P_MAX_BLOCKS), Err(E2BIG));
        let mut b = VaArena::new(hi.start, hi.end);
        assert_eq!(
            b.try_alloc(bytes(509), chip::PAGE_SIZE as u64),
            Ok(Some(hi.start))
        );
        /* A growth refused for room is waited for; anything else fails the command. */
        assert_eq!(queue::pool_va_room(Ok(())), Ok(Some(())));
        assert_eq!(queue::pool_va_room(Err(ENOSPC)), Ok(None));
        assert_eq!(queue::pool_va_room(Err(ENOMEM)), Err(ENOMEM));
        assert_eq!(queue::POOL_VA_LIMIT_NS, 30_000_000_000);
        let a18 = ok!(chip::CHIPS.iter().find(|c| c.chip_id == 0x8140));
        let layout = 0x0130_0000_6001_0070;
        assert_eq!(
            queue::render_scs_pages(a18, 6, 1, [layout, layout]),
            Ok([989, 989])
        );
    }

    /// Classic SCS-capable UMA pools as stock sizes them (g16/rt.rs:139-250, rt_scs.rs:276-344):
    /// whole 2 MiB rows over the base 8192 seeds, at most 126 rows so pool and 4 MiB freelist
    /// fill one 256 MiB window; stock's sizing note (g16/hw.rs:1389-1393): Mesa's layout in both
    /// stages on the T6030's 20 core slots needs 95 rows, 190 MiB.
    #[test]
    fn test_rt_classic_seeds_match_stock() {
        use rt::classic::*;
        assert_eq!(MAX_SCS_SEEDS, 126 * 512);
        assert_eq!(window_bytes(MAX_SCS_SEEDS), POOL_WINDOW);
        assert_eq!(
            (
                freelist_records(BASE_SEEDS),
                freelist_records(BASE_SEEDS + 512)
            ),
            (16384, 0x80000)
        );
        assert_eq!(
            (freelist_bytes(BASE_SEEDS), freelist_bytes(BASE_SEEDS + 512)),
            (0x2_0000, 0x40_0000)
        );
        assert_eq!((row_words(BASE_SEEDS), row_words(95 * 512)), (128, 760));
        assert_eq!(required_seeds(20, &[989, 989]), Ok(95 * 512));
        assert_eq!(95 * 512 * SEED_BYTES, 190 << 20);
        /* An 18-core M3 Pro and a 10-core M4: one dispatch needs, two make the pool. */
        assert_eq!(required_seeds(18, &[989]), Ok(52 * 512));
        assert_eq!(pool_seeds(18, [989, 0]), Ok(87 * 512));
        assert_eq!(pool_seeds(10, [989, 0]), Ok(56 * 512));
        assert_eq!(
            Seeds::compute(18, 989),
            Ok(Seeds {
                needed: 52 * 512,
                pool: 87 * 512
            })
        );
        assert_eq!(Seeds::compute(18, 0), Ok(Seeds::default()));
        /* Without scratch the base pool; beyond the largest pool E2BIG; no cores EINVAL. */
        assert_eq!(required_seeds(20, &[]), Ok(BASE_SEEDS));
        assert_eq!(required_seeds(20, &[0]), Ok(BASE_SEEDS));
        assert_eq!(required_seeds(20, &[0xffff]), Err(E2BIG));
        assert_eq!(Seeds::compute(20, 0xffff), Err(E2BIG));
        assert_eq!(required_seeds(0, &[1]), Err(EINVAL));
        /* Two stages at the larger one do not fit, the request alone does. */
        assert_eq!(pool_seeds(20, [1400, 0]), Ok(72 * 512));
        /* A job's commands share the pool that holds the largest of them. */
        let a = Seeds {
            needed: 52 * 512,
            pool: 87 * 512,
        };
        let b = Seeds {
            needed: 90 * 512,
            pool: 0,
        };
        assert_eq!(
            Seeds::default().fold(a).fold(b),
            Seeds {
                needed: 90 * 512,
                pool: 90 * 512
            }
        );
    }

    /// Two VMs use the same pool addresses. Each starts with a clean manager
    /// and a submission counter in its own page, even after page reuse.
    #[test]
    fn test_classic_base_manager_per_vm() {
        let mut page = [0xffu8; 0x108];
        let read = |p: &[u8], off: usize| {
            u64::from_le_bytes(ok!(ok!(p.get(off..off + 8)).try_into()))
        };
        for va in [0xffff_fc20_0040_0000, 0xffff_fc20_0040_4000] {
            vm::init_classic_base_manager(&mut page, va);
            assert_eq!(read(&page, 0), va);
            assert_eq!(read(&page, 0x14), 0x70_0600_0000);
            assert_eq!(read(&page, 0x30), 0x70_0602_0000);
            assert_eq!(read(&page, 0x4c), va + 0x100);
            assert_eq!(read(&page, 0x54), 0);
            assert_eq!(read(&page, 0x100), 0);
            page.fill(0xaa);
        }
    }

    /// A Classic VM's SCS units as stock places them (g16/hw.rs:1336-1398, g16/slots.rs:135-238,
    /// g16/fw/buffer.rs:210-258): unit k's pool and then its freelist in its 256 MiB window from
    /// 0x70_6000_0000, its records at the base unit's offsets from 0x70_b800_0000 + k * 64 MiB,
    /// seeded with every seed and row, and its manager in UMA slot 1 + k.
    #[test]
    fn test_classic_scs_units() {
        let seeds = 95 * 512;
        let r = vm::classic_scs_ranges(0, seeds);
        assert_eq!(r[0], (0x70_6000_0000, 190 << 20));
        assert_eq!(r[1], (0x70_6000_0000 + (190 << 20), 0x40_0000));
        assert_eq!(r[2], (0x70_b802_0000, 0x4000));
        assert_eq!(r[3], (0x70_b803_0000, 0x4000));
        assert_eq!(r[4], (0x70_b808_0000, 0x4_0000));
        assert_eq!(r[5], (0x70_b804_0000, 0x4000));
        let r1 = vm::classic_scs_ranges(1, rt::classic::MAX_SCS_SEEDS);
        assert_eq!((r1[0].0, r1[2].0), (0x70_7000_0000, 0x70_bc02_0000));
        assert_eq!(r1[1].0 + r1[1].1, 0x70_8000_0000);
        let pool = r[0].0;
        let q = |list, i| vm::classic_uma_qword(list, i, pool, seeds);
        assert_eq!((q(false, 0), q(false, 1)), (pool, pool + 0x1000));
        assert_eq!(
            q(false, seeds as usize - 1),
            pool + (u64::from(seeds) - 1) * 0x1000
        );
        assert_eq!(q(false, seeds as usize), 0);
        assert_eq!((q(true, 0), q(true, 1)), ((1 << 61) | pool, 0));
        assert_eq!(q(true, 8 * 94), (1 << 61) | (pool + 94 * 0x20_0000));
        assert_eq!(q(true, 8 * 95), 0);
        /* The base pool's words are those a 32 MiB pool always had. */
        for i in [0, 8191, 8192, 8, 15 * 8, 16 * 8] {
            assert_eq!(
                vm::classic_uma_seed_qword(i % 8 == 0 && i < 16 * 8, i, pool),
                vm::classic_uma_qword(i % 8 == 0 && i < 16 * 8, i, pool, 8192)
            );
        }
        let mut d = [0u8; 0xa0];
        vm::encode_classic_compute_uma_manager(
            &mut d,
            0xffff_fc20_0040_0000,
            2,
            r[1].0,
            r[2].0,
            0xffff_fc20_0040_0100,
            seeds,
            rt::classic::freelist_records(seeds),
        );
        let u32_at = |o: usize| {
            u32::from_le_bytes([
                *ok!(d.get(o)),
                *ok!(d.get(o + 1)),
                *ok!(d.get(o + 2)),
                *ok!(d.get(o + 3)),
            ])
        };
        let u64_at = |o: usize| u64::from(u32_at(o)) | (u64::from(u32_at(o + 4)) << 32);
        assert_eq!(u64_at(0x00), 0xffff_fc20_0040_0000);
        assert_eq!((u32_at(0x08), u32_at(0x10)), (2, 2));
        assert_eq!((u64_at(0x14), u32_at(0x1c)), (r[1].0, 0x80000));
        assert_eq!((u32_at(0x24), u32_at(0x2c)), (seeds, seeds));
        assert_eq!((u64_at(0x30), u32_at(0x40), u32_at(0x48)), (r[2].0, 4, 760));
        assert_eq!(u64_at(0x4c), 0xffff_fc20_0040_0100);
        assert_eq!((u32_at(0x5c), u32_at(0x84), u32_at(0x94)), (1, 1, 2));
    }

    /// A Classic compute with ray state, as stock's G16 encodes it (g16/encode/compute.rs:83-128,
    /// 420-546): `0x017e1 = 1` first and `0x017d9 = 1` last with scratch, the table and scratch
    /// words with the Classic tail 0x2c, and StartCompute +0x40 (`START_SCS`) set; without ray
    /// state the words Classic has always written.
    #[test]
    fn test_classic_compute_ray_words() {
        let mut buf: KVec<u8> = ok!(KVec::with_capacity(0x1000, GFP_KERNEL));
        ok!(buf.resize(0x1000, 0, GFP_KERNEL));
        let base = cmd::ComputeEncodeParams {
            desc_low_va: 0x70_0000_0000,
            desc_fw_va: 0xffff_fc20_0010_0000,
            cdm_base_va: 0x10_0000_4000,
            cdm_end_va: 0x10_0000_8000,
            usc_exec_base: 0x10_0000_0000,
            preempt_va: 0xffff_fc20_0020_0000,
            stamp_va: 0xffff_fc20_0030_0000,
            context_id: 5,
            stamp_val: 0x100,
            event_slot: 15,
            uma_slot: 1,
            ..Default::default()
        };
        let regs = |b: &[u8]| -> KVec<(u32, u64)> {
            let n = usize::from(u16::from_le_bytes([*ok!(b.get(0x728)), *ok!(b.get(0x729))]));
            let mut v = KVec::new();
            for i in 0..n {
                let o = 0x20 + i * 12;
                let r = u32::from_le_bytes([
                    *ok!(b.get(o)),
                    *ok!(b.get(o + 1)),
                    *ok!(b.get(o + 2)),
                    *ok!(b.get(o + 3)),
                ]);
                let mut w = [0u8; 8];
                w.copy_from_slice(ok!(b.get(o + 4..o + 12)));
                ok!(v.push((r, u64::from_le_bytes(w)), GFP_KERNEL));
            }
            v
        };
        let word = |v: &KVec<(u32, u64)>, r: u32| v.iter().find(|e| e.0 == r).map(|e| e.1);
        let start_scs = |b: &[u8]| *ok!(b.get(0x900 + 0x40));
        cmd::encode_classic_compute(&mut buf, None, &base);
        let plain = regs(buf.as_slice());
        assert_eq!(plain.len(), 25);
        assert_eq!(ok!(plain.first()).0, 0x1a510);
        assert_eq!(word(&plain, 0x017d9), None);
        assert_eq!(word(&plain, 0x1a089), Some(0));
        assert_eq!(word(&plain, 0x101d1), Some(0));
        assert_eq!(word(&plain, 0x0d479), Some(0));
        assert_eq!(word(&plain, 0x1a0e9), Some(8));
        assert_eq!(word(&plain, 0x107a1), Some(0xff_0000));
        assert_eq!(start_scs(buf.as_slice()), 0);

        let q = mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000);
        let ray = ok!(rt::ComputeRay::new(&q, rt::Tier::Classic));
        let p = cmd::ComputeEncodeParams { ray, ..base };
        cmd::encode_classic_compute(&mut buf, None, &p);
        let v = regs(buf.as_slice());
        assert_eq!(v.len(), 27);
        assert_eq!(*ok!(v.first()), (0x017e1, 1));
        assert_eq!(*ok!(v.last()), (0x017d9, 1));
        /* The USC base stays just before the last record. */
        assert_eq!(ok!(v.get(25)).0, 0x10071);
        let tables = ray.tables.gen1_words();
        for (r, w) in [0x1a089, 0x1a091, 0x1a059, 0x1a061, 0x1a0b9, 0x1a0c1]
            .into_iter()
            .zip(tables)
        {
            assert_eq!(word(&v, r), Some(w));
        }
        assert_eq!(*ok!(tables.first()), 0x10_0040_0080);
        assert_eq!(word(&v, 0x101d1), Some(0x403dd));
        assert_eq!(word(&v, 0x0d479), Some(0x2c));
        assert_eq!(word(&v, 0x1a0e9), Some(0x70));
        assert_eq!(word(&v, 0x107a1), Some(0x160_0000));
        assert_eq!(start_scs(buf.as_slice()), 1);
        /* Tables alone: their words, no brackets, no `START_SCS`. */
        let mut t = q;
        t.scs_layout = 0;
        let p = cmd::ComputeEncodeParams {
            ray: ok!(rt::ComputeRay::new(&t, rt::Tier::Classic)),
            ..base
        };
        cmd::encode_classic_compute(&mut buf, None, &p);
        let v = regs(buf.as_slice());
        assert_eq!((v.len(), ok!(v.first()).0), (25, 0x1a510));
        assert_eq!(word(&v, 0x1a089), Some(0x10_0040_0080));
        assert_eq!(word(&v, 0x0d479), Some(0));
        assert_eq!(start_scs(buf.as_slice()), 0);
        /* Every Classic GPU here is generation 15 or later: Classic ray queries. */
        for spec in crate::chip::CHIPS.iter().filter(|s| s.is_classic()) {
            assert_eq!(ring::rt_tier(spec), rt::Tier::Classic);
        }
        let mut aux = q;
        aux.auxiliary = 8;
        assert_eq!(
            rt::ComputeRay::new(&aux, rt::Tier::Classic).err(),
            Some(EINVAL)
        );
    }

    /// Classic render stages with ray queries, as stock's G16 encodes them (g16/encode/render.rs:
    /// 89-142, 268-483, 569-865): the stage's tables and scratch words with the Classic tail, the
    /// FS window with bit 9; with scratch `0x017e1 = 1` before the TA list and after 0x1739 in
    /// the FS list, `0x017d9 = 1` last, and `START_SCS` at StartTA +0x60 and StartFS +0x78;
    /// without ray queries the words Classic has always written.
    #[test]
    fn test_classic_render_ray_words() {
        let mut w: KVec<u8> = ok!(KVec::with_capacity(0xca0, GFP_KERNEL));
        ok!(w.resize(0xca0, 0, GFP_KERNEL));
        let mut q: KVec<u8> = ok!(KVec::with_capacity(0x380, GFP_KERNEL));
        ok!(q.resize(0x380, 0, GFP_KERNEL));
        let r = cmd::ClassicRenderRefs::default();
        let p = cmd::ClassicPassRefs::default();
        let geo = cmd::ClassicGeometry::default();
        let pkt = ring::DecodedCmd::zeroed().render;
        let rq = mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000);
        let ray = ok!(rt::StageRay::new(&rq));
        let none = rt::StageRay::default();
        let regs = |b: &[u8], at: usize, n_at: usize| -> KVec<(u32, u64)> {
            let n = usize::from(u16::from_le_bytes([
                *ok!(b.get(n_at)),
                *ok!(b.get(n_at + 1)),
            ]));
            let mut v = KVec::new();
            for i in 0..n {
                let o = at + i * 12;
                let r = u32::from_le_bytes([
                    *ok!(b.get(o)),
                    *ok!(b.get(o + 1)),
                    *ok!(b.get(o + 2)),
                    *ok!(b.get(o + 3)),
                ]);
                let mut x = [0u8; 8];
                x.copy_from_slice(ok!(b.get(o + 4..o + 12)));
                ok!(v.push((r, u64::from_le_bytes(x)), GFP_KERNEL));
            }
            v
        };
        let word = |v: &KVec<(u32, u64)>, r: u32| v.iter().find(|e| e.0 == r).map(|e| e.1);
        let u32_at = |b: &[u8], o: usize| {
            u32::from_le_bytes([
                *ok!(b.get(o)),
                *ok!(b.get(o + 1)),
                *ok!(b.get(o + 2)),
                *ok!(b.get(o + 3)),
            ])
        };
        let tables = ray.tables.gen1_words();
        for g15s in [false, true] {
            let base_n = if g15s { 74 } else { 66 };
            /* TA without, then with ray queries. */
            cmd::encode_classic_ta_v26(
                w.as_mut_slice(),
                q.as_mut_slice(),
                g15s,
                &r,
                &p,
                &pkt,
                &geo,
                5,
                0x100,
                &none,
            );
            let v = regs(w.as_slice(), 0x40, 0x748);
            assert_eq!(v.len(), base_n);
            assert_eq!(word(&v, 0x017d9), None);
            assert_eq!(word(&v, 0x1a099), Some(0));
            assert_eq!(word(&v, 0x0d471), Some(0));
            assert_eq!(word(&v, 0x1a0f1), Some(8));
            assert_eq!(word(&v, 0x10799), Some(0xff_0000));
            assert_eq!(u32_at(q.as_slice(), 0x60), 0);
            cmd::encode_classic_ta_v26(
                w.as_mut_slice(),
                q.as_mut_slice(),
                g15s,
                &r,
                &p,
                &pkt,
                &geo,
                5,
                0x100,
                &ray,
            );
            let v = regs(w.as_slice(), 0x40, 0x748);
            assert_eq!(v.len(), base_n + 2);
            assert_eq!(*ok!(v.first()), (0x017e1, 1));
            assert_eq!(*ok!(v.last()), (0x017d9, 1));
            for (reg, t) in [0x1a099, 0x1a0a1, 0x1a069, 0x1a071, 0x1a0c9, 0x1a0d1]
                .into_iter()
                .zip(tables)
            {
                assert_eq!(word(&v, reg), Some(t));
            }
            assert_eq!(word(&v, 0x101c9), Some(0x403dd));
            assert_eq!(word(&v, 0x0d471), Some(0x2c));
            assert_eq!(word(&v, 0x1a0f1), Some(0x70));
            assert_eq!(word(&v, 0x10799), Some(0x160_0000));
            assert_eq!(u32_at(q.as_slice(), 0x60), 1);
            /* FS without, then with ray queries. */
            cmd::encode_classic_fs_v26(
                w.as_mut_slice(),
                q.as_mut_slice(),
                g15s,
                &r,
                &p,
                &pkt,
                &geo,
                5,
                0x100,
                &none,
            );
            let v = regs(w.as_slice(), 0x80, 0x788);
            assert_eq!(v.len(), 82);
            assert_eq!(word(&v, 0x10791), Some(0xff_0200));
            assert_eq!(word(&v, 0x1a0f9), Some(8));
            assert_eq!(u32_at(q.as_slice(), 0x78), 0);
            cmd::encode_classic_fs_v26(
                w.as_mut_slice(),
                q.as_mut_slice(),
                g15s,
                &r,
                &p,
                &pkt,
                &geo,
                5,
                0x100,
                &ray,
            );
            let v = regs(w.as_slice(), 0x80, 0x788);
            assert_eq!(v.len(), 84);
            assert_eq!(*ok!(v.first()), (0x1739, 1));
            assert_eq!(*ok!(v.get(1)), (0x017e1, 1));
            assert_eq!(*ok!(v.last()), (0x017d9, 1));
            for (reg, t) in [0x1a0a9, 0x1a0b1, 0x1a079, 0x1a081, 0x1a0d9, 0x1a0e1]
                .into_iter()
                .zip(tables)
            {
                assert_eq!(word(&v, reg), Some(t));
            }
            assert_eq!(word(&v, 0x101c1), Some(0x403dd));
            assert_eq!(word(&v, 0x0d469), Some(0x2c));
            assert_eq!(word(&v, 0x1a0f9), Some(0x70));
            assert_eq!(word(&v, 0x10791), Some(0x160_0200));
            assert_eq!(u32_at(q.as_slice(), 0x78), 1);
        }
    }

    /// A Classic queue's render reservation and renders (stock `reserve_render_scs`,
    /// g16/queue.rs:375-394; `check_render_ray`, g16/command.rs:1360-1384): both stages of one
    /// render fit one SCS-capable pool, a render's stages fit the reservation (EINVAL), and its
    /// allocator's pool is sized for the reservation, from 0x70_d000_0000 with its records past
    /// the pair's (g16/hw.rs:1376-1404).
    #[test]
    fn test_classic_render_scs() {
        use rt::classic::Seeds;
        let layout = 0x0130_0000_6001_0070;
        for spec in crate::chip::CHIPS.iter().filter(|s| s.is_classic()) {
            assert!(ring::render_ray(spec));
            assert_eq!(
                queue::render_scs_pages(spec, 18, 3, [layout, layout]),
                Ok([989, 989])
            );
            assert_eq!(
                queue::render_scs_pages(spec, 18, 3, [0x1460_0000_6000_0000, 0]).err(),
                Some(E2BIG)
            );
        }
        assert_eq!(
            Seeds::render(20, [989, 989], [989, 989]),
            Ok(Seeds {
                needed: 95 * 512,
                pool: 95 * 512
            })
        );
        assert_eq!(
            Seeds::render(18, [989, 0], [989, 989]),
            Ok(Seeds {
                needed: 52 * 512,
                pool: 87 * 512
            })
        );
        assert_eq!(Seeds::render(18, [989, 989], [989, 0]), Err(EINVAL));
        assert_eq!(Seeds::render(18, [1, 0], [0, 0]), Err(EINVAL));
        assert_eq!(Seeds::render(18, [0, 0], [0, 0]), Ok(Seeds::default()));
        let r = vm::classic_scs_render_ranges(95 * 512);
        assert_eq!(r[0], (0x70_d000_0000, 190 << 20));
        assert_eq!(r[1], (0x70_d000_0000 + (190 << 20), 0x40_0000));
        assert_eq!(r[2], (0x70_1212_0000, 0x4000));
        assert_eq!(r[3], (0x70_1213_0000, 0x4000));
        let max = vm::classic_scs_render_ranges(rt::classic::MAX_SCS_SEEDS);
        assert_eq!(max[1].0 + max[1].1, 0x70_e000_0000);
    }

    /// Classic scheduling of ray-tracing compute (stock g16/engine.rs:170-180, 2390-2465): it
    /// shares the engine only with ray-tracing compute of its VM, so each kind waits for the
    /// VM's computes of the other; and a long job's oldest command gets at least ten seconds
    /// (g16/recovery/logic.rs:239-256).
    #[test]
    fn test_classic_rt_compute_rules() {
        use kernel::dma_fence::RawDmaFence;
        let slot = |qid| {
            Value::value(kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(qid, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            ))
        };
        let (a, b) = (ok!(slot(8)), ok!(slot(9)));
        let (plain, _) = ok!(a.push(true));
        let (traced, _) = ok!(b.push(true));
        let mut active = KVec::new();
        ok!(active.push((1u32, plain.clone()), GFP_KERNEL));
        ok!(active.push((1u32, traced.clone()), GFP_KERNEL));
        let mut active_rt = KVec::new();
        ok!(active_rt.push((1u32, traced.clone()), GFP_KERNEL));
        let raw = |f: Option<kernel::dma_fence::Fence>| f.map(|f| f.raw());
        assert_eq!(
            raw(fw::rt_compute_blocker(&active, &active_rt, 1, true)),
            Some(plain.raw())
        );
        assert_eq!(
            raw(fw::rt_compute_blocker(&active, &active_rt, 1, false)),
            Some(traced.raw())
        );
        /* Another VM's computes are `other_vms_fences`'s. */
        assert!(fw::rt_compute_blocker(&active, &active_rt, 2, true).is_none());
        /* Of one kind only: nothing to wait for. */
        let only_rt: [(u32, kernel::dma_fence::Fence); 1] = [(1, traced.clone())];
        assert!(fw::rt_compute_blocker(&only_rt, &active_rt, 1, true).is_none());
        assert_eq!(fw::classic_long_deadline_ms(0), 0);
        assert_eq!(fw::classic_long_deadline_ms(5000), 10_000);
        assert_eq!(fw::classic_long_deadline_ms(10_000), 10_000);
        assert_eq!(fw::classic_long_deadline_ms(30_000), 30_000);
    }

    /// A G17P render whose stages run ray queries: the SCS enable `0x017d9 = 1` second in the
    /// stage's array (after 0x01748 in the tiling one, 0x01739 in the fragment one), every
    /// checkpoint after it and the fragment's entry count one more, the stage's table and scratch
    /// words, 0x10791 with bit 9 (stock g17/fw/render.rs:90-100, 606-668, 863-942, 1299-1308,
    /// 1661-1673), and the stage's kick bit 61 (g17/queue/render.rs:1490-1493).
    #[test]
    fn test_g17p_render_ray_words_and_kick() {
        let pkt = uapi::drm_aurora_pkt_render {
            vdm_ctrl_stream_base: 0x5a_fd00_0000,
            isp_scissor_base: 0x5a_fe00_0000,
            width_px: 256,
            height_px: 256,
            layers: 1,
            samples: 1,
            sample_size_bytes: 4,
            utile_width_px: 32,
            utile_height_px: 32,
            ..Default::default()
        };
        let stage = ok!(rt::StageRay::new(&mesa_ray_query(
            0x0130_0000_6001_0070,
            0x10_0040_0000
        )));
        let mut ta = KVec::new();
        ok!(ta.resize(0x9c0, 0u8, GFP_KERNEL));
        let mut fs = KVec::new();
        ok!(fs.resize(0x2240, 0u8, GFP_KERNEL));
        let base = render_args(&pkt);
        let (ta0, fs0) = cmd::encode_sksm_render_g17p(&mut ta, &mut fs, &base);
        let ta_plain = descriptor_regs(&ta, 0x60, usize::from(rd16(&ta, 0x768)));
        let fs_plain = descriptor_regs(&fs, 0xa0, usize::from(rd16(&fs, 0x7a8)));
        assert_eq!((ta_plain.len(), fs_plain.len()), (73, 89));
        assert_eq!((ta0[0], fs0[0]), (Some((0x060, 71)), Some((0x0a0, 86))));
        let both = cmd::SksmRenderArgs {
            ray: [stage, stage],
            ..base
        };
        let (ta1, fs1) = cmd::encode_sksm_render_g17p(&mut ta, &mut fs, &both);
        let ta_rq = descriptor_regs(&ta, 0x60, usize::from(rd16(&ta, 0x768)));
        let fs_rq = descriptor_regs(&fs, 0xa0, usize::from(rd16(&fs, 0x7a8)));
        assert_eq!((ta_rq.len(), fs_rq.len()), (74, 90));
        assert_eq!((ta1[0], fs1[0]), (Some((0x060, 72)), Some((0x0a0, 87))));
        assert_eq!(
            [rd16(&ta, 0x38), rd16(&ta, 0x3a), rd16(&ta, 0x3c)],
            [72, 74, 74]
        );
        assert_eq!(
            [
                rd16(&fs, 0x80),
                rd16(&fs, 0x82),
                rd16(&fs, 0x84),
                rd16(&fs, 0x88)
            ],
            [87, 88, 88, 90]
        );
        assert_eq!(ta_rq.get(1).copied(), Some((0x017d9, 1)));
        assert_eq!(fs_rq.get(1).copied(), Some((0x017d9, 1)));
        /* Adaptive TA notification policy and G17P TA descriptor +0x8c2 wiring. */
        assert_eq!(u32::from_le_bytes(ok!(ta[0x8c2..0x8c6].try_into())), 1);
        let quiet = cmd::SksmRenderArgs {
            ta_notify: false,
            ..base
        };
        cmd::encode_sksm_render_g17p(&mut ta, &mut fs, &quiet);
        assert_eq!(u32::from_le_bytes(ok!(ta[0x8c2..0x8c6].try_into())), 0);
        assert!(cmd::ta_notify_for_depth(0, 0, 1, 0, 32));
        assert!(cmd::ta_notify_for_depth(5, 0, 1, 0, 32));
        assert!(!cmd::ta_notify_for_depth(5, 15, 1, 0, 32));
        assert!(!cmd::ta_notify_for_depth(8, 16, 16, 0, 32));
        assert!(cmd::ta_notify_for_depth(8, 16, 17, 0, 32));
        assert!(!cmd::ta_notify_for_depth(9, 16, 17, 0, 32));
        assert!(cmd::ta_notify_for_depth(9, 31, 17, 0, 32));

        /* G17P render descriptor template: Full -> Verified -> Patched byte-for-byte. */
        let mut tpl = ok!(template::TemplateSlot::new_for(false));
        let alloc_buf = |len: usize, fill: u8| -> Option<KVec<u8>> {
            let mut v = KVec::new();
            v.resize(len, fill, GFP_KERNEL).ok()?;
            Some(v)
        };
        let mut slot0_ta = ok!(alloc_buf(template::G17P_TA_BYTES, 0xa5));
        let mut slot0_fs = ok!(alloc_buf(template::FRAGMENT_BYTES, 0x5a));
        let mut slot1_ta = ok!(alloc_buf(template::G17P_TA_BYTES, 0x3c));
        let mut slot1_fs = ok!(alloc_buf(template::FRAGMENT_BYTES, 0xc3));
        let mut full_ta = ok!(alloc_buf(template::G17P_TA_BYTES, 0));
        let mut full_fs = ok!(alloc_buf(template::FRAGMENT_BYTES, 0));

        let mut p1 = pkt;
        p1.vdm_ctrl_stream_base = 0x2200_0000;
        p1.isp_scissor_base = 0x2201_0000;
        p1.isp_dbias_base = 0x2202_0000;
        p1.isp_oclqry_base = 0x2203_0000;
        p1.depth_clear_value = 0x3f80_0000;
        p1.isp_bgobjvals = 0x1234_5678;
        p1.bg.usc_offset = 0x100;
        p1.eot.usc_offset = 0x200;
        p1.partial_bg.usc_offset = 0x300;
        p1.partial_eot.usc_offset = 0x400;
        p1.sampler_heap = 0x2300_0000;
        p1.sampler_count = 7;

        let a0 = cmd::SksmRenderArgs {
            ordinal: 0,
            ta_notify: true,
            ..base
        };
        let a1 = cmd::SksmRenderArgs {
            pkt: &p1,
            ordinal: 1,
            ta_notify: false,
            fragment_busy: true,
            ta_kick_ts: 0x101,
            fs_kick_ts: 0x101,
            pass_seq: 1,
            stamp_val: 0x101,
            work_state_word: 0x41,
            ta_ids: 0x6_0000_0009,
            fs_ids: 0x6_0000_0008,
            ta_desc_low_va: 0x71_0008_8000,
            fs_desc_low_va: 0x71_0008_c000,
            ..base
        };
        let a2 = cmd::SksmRenderArgs {
            pkt: &p1,
            ordinal: 2,
            ta_notify: false,
            fragment_busy: false,
            ta_kick_ts: 0x102,
            fs_kick_ts: 0x102,
            pass_seq: 2,
            stamp_val: 0x102,
            work_state_word: 0x42,
            ta_ids: 0x7_0000_000b,
            fs_ids: 0x7_0000_000a,
            ..base
        };
        let (_, path0) = template::encode_g17p(
            ok!(slot0_ta.as_mut_slice().try_into()),
            ok!(slot0_fs.as_mut_slice().try_into()),
            0,
            &a0,
            &mut tpl,
        );
        assert_eq!(path0, template::Path::Full);
        let (_, path1) = template::encode_g17p(
            ok!(slot1_ta.as_mut_slice().try_into()),
            ok!(slot1_fs.as_mut_slice().try_into()),
            1,
            &a1,
            &mut tpl,
        );
        assert_eq!(path1, template::Path::Verified);
        let (rce2, path2) = template::encode_g17p(
            ok!(slot0_ta.as_mut_slice().try_into()),
            ok!(slot0_fs.as_mut_slice().try_into()),
            0,
            &a2,
            &mut tpl,
        );
        assert_eq!(path2, template::Path::Patched);
        let full_rce2 =
            cmd::encode_sksm_render_g17p(full_ta.as_mut_slice(), full_fs.as_mut_slice(), &a2);
        assert_eq!(rce2, full_rce2);
        assert_eq!(slot0_ta.as_slice(), full_ta.as_slice());
        assert_eq!(slot0_fs.as_slice(), full_fs.as_slice());
        /* Same slot with ray-query enabled keys separately and verifies cleanly. */
        let a3 = cmd::SksmRenderArgs {
            ordinal: 3,
            ray: [stage, stage],
            ..a2
        };
        let a4 = cmd::SksmRenderArgs {
            ordinal: 4,
            ta_notify: true,
            ..a3
        };
        assert_eq!(
            template::encode_g17p(
                ok!(slot0_ta.as_mut_slice().try_into()),
                ok!(slot0_fs.as_mut_slice().try_into()),
                0,
                &a3,
                &mut tpl,
            )
            .1,
            template::Path::Full
        );
        assert_eq!(
            template::encode_g17p(
                ok!(slot1_ta.as_mut_slice().try_into()),
                ok!(slot1_fs.as_mut_slice().try_into()),
                1,
                &a4,
                &mut tpl,
            )
            .1,
            template::Path::Verified
        );

        /* Host-refill & GPU-bound feed detector transitions (24 MHz ticks). */
        let d = fw::FeedDetector::new(fence::COMMAND_TIMESTAMP_HZ);
        let mut t = 24_000u64;
        let mut now = 1_000_000_000u64;
        /* Paced passes (> 2 ms gap) never request a floor. */
        for _ in 0..12 {
            d.note(1, t, t + 1_200, now);
            t += 240_000; /* 10 ms */
            now += 10_000_000;
        }
        assert!(!d.wanted(now));
        assert!(!d.bound(now));
        assert!(!d.take_pending());
        /* Refill-bound stream (50 us pass, 100 us gap -> idle/busy = 2 >= 1/4) engages floor. */
        for _ in 0..10 {
            d.note(1, t, t + 1_200, now);
            t += 3_600; /* 150 us period = 50 us pass + 100 us gap */
            now += 150_000;
        }
        assert!(d.wanted(now));
        assert!(d.take_pending());
        assert!(!d.take_pending());
        /* GPU-bound stream (10 ms pass, 10 us gap) sets bound without extending wanted. */
        let d2 = fw::FeedDetector::new(fence::COMMAND_TIMESTAMP_HZ);
        let mut t2 = 24_000u64;
        let mut now2 = 2_000_000_000u64;
        for _ in 0..10 {
            d2.note(2, t2, t2 + 240_000, now2);
            t2 += 240_240; /* 10 us gap */
            now2 += 10_010_000;
        }
        assert!(!d2.wanted(now2));
        assert!(d2.gpu_bound(now2));
        d2.begin_shutdown();
        assert!(!d2.bound(now2));

        /* Cross-queue firmware wait error and G17P producer-tracking boundaries. */
        let s1 = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(10, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let s2 = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(11, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (f1, _) = ok!(s1.push(true));
        let (f2, _) = ok!(s2.push(true));
        fence::export_source(
            &f1,
            fence::FwSource {
                qid: 10,
                ts: 1,
                render: false,
                vm: 7,
                gen: 0,
                has_host_ts: false,
            },
        );
        fence::export_source(
            &f2,
            fence::FwSource {
                qid: 11,
                ts: 2,
                render: false,
                vm: 7,
                gen: 0,
                has_host_ts: false,
            },
        );
        /* 1) Single-hop G17P fast path is representable; two foreign or mixed local+foreign
         *    defers to host so no producer error can be lost. */
        assert!(queue::g17p_fw_wait_representable(0, true));
        assert!(queue::g17p_fw_wait_representable(1, false));
        assert!(!queue::g17p_fw_wait_representable(2, false));
        assert!(!queue::g17p_fw_wait_representable(1, true));
        let mut fw_multi = queue::FwWaits::new();
        assert!(fw_multi.adopt(&f1, 7, false));
        assert_eq!(fw_multi.live_count(), 1);
        assert!(fw_multi.adopt(&f2, 7, false));
        assert_eq!(fw_multi.live_count(), 2);
        assert!(!queue::g17p_fw_wait_representable(
            fw_multi.live_count(),
            false
        ));
        /* 2) Single OutFence aggregate unwrapping to 2 live foreign producers with max_waits=1
         *    moves the original aggregate to host waits in settle_inputs_max (no retry loop). */
        use kernel::dma_fence::RawDmaFence;
        let agg_live = ok!(shim::OutFence::new()).arm(&[f1.raw(), f2.raw()], None);
        let mut agg_inputs = KVec::new();
        assert!(agg_inputs.push(agg_live.clone(), GFP_KERNEL).is_ok());
        let mut agg_waits = KVec::new();
        let mut agg_failed = false;
        let mut fw_capped = queue::FwWaits::new();
        ok!(queue::settle_inputs_max(
            &mut agg_inputs,
            &mut agg_waits,
            &mut agg_failed,
            1,
            None,
            false,
            &mut fw_capped,
            7,
            0,
        ));
        assert!(agg_inputs.is_empty());
        assert_eq!(agg_waits.len(), 1);
        assert!(!fw_capped.has_pending());
        assert!(!agg_failed);
        /* 3) OutFence armed with explicit error + live child must NOT adopt the live child. */
        let agg_armed_err = ok!(shim::OutFence::new()).arm(&[f1.raw()], Some(EIO));
        let mut fw_armed_err = queue::FwWaits::new();
        assert!(!fw_armed_err.adopt(&agg_armed_err, 7, false));
        assert!(!fw_armed_err.has_pending());
        /* 4) Nested OutputAnchor::scope: OutFence wrapping previous dma_fence_chain + current
         *    stamp unwraps cleanly to one latest leaf, and propagates an earlier chain error. */
        {
            use kernel::dma_fence::FenceChain;
            let anchor = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
            let user_tl = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
            let sa = ok!(kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(12, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            ));
            let mut latest_f = None;
            for pt in 1..=6u64 {
                let (cf, _) = ok!(sa.push(true));
                fence::export_source(
                    &cf,
                    fence::FwSource {
                        qid: 12,
                        ts: 0x200 + pt,
                        render: false,
                        vm: 7,
                        gen: 0,
                        has_host_ts: false,
                    },
                );
                let prev = anchor.fence_get();
                anchor.add_point(ok!(FenceChain::new()), &cf, pt);
                let exported = match prev {
                    Some(p) => ok!(shim::OutFence::new()).arm(&[p.raw(), cf.raw()], None),
                    None => cf.clone(),
                };
                user_tl.add_point(ok!(FenceChain::new()), &exported, pt);
                latest_f = Some(cf);
            }
            let head = ok!(user_tl.fence_get());
            let pt6 = ok!(ok!(head.chain_find_seqno(6)));
            let mut lbuf = [const { None }; 8];
            assert_eq!(shim::fence_leaves(&pt6, &mut lbuf), Some(1));
            assert_eq!(
                lbuf[0].as_ref().map(|f| f.raw()),
                latest_f.as_ref().map(|f| f.raw())
            );
            let mut fw_scope = queue::FwWaits::new();
            assert!(fw_scope.adopt(&pt6, 7, false));
            assert_eq!(fw_scope.live_foreign_count(None), 1);
            /* Errored earlier point inside previous chain forces host fallback (-ECANCELED). */
            let s_err = ok!(kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(13, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            ));
            let (fe, _) = ok!(s_err.push(true));
            let tl_err = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
            tl_err.add_point(ok!(FenceChain::new()), &fe, 1);
            let prev_err = ok!(tl_err.fence_get());
            let scope_err = ok!(shim::OutFence::new()).arm(&[prev_err.raw(), f1.raw()], None);
            s_err.abort_all(ENODATA);
            let mut fw_scope_err = queue::FwWaits::new();
            assert!(!fw_scope_err.adopt(&scope_err, 7, false));
            assert!(!fw_scope_err.has_pending());
            sa.abort_all(EIO);
        }
        /* 5) G17P same-QID omission: own + 1 foreign fits (omits own dep, retains both fences),
         *    own + 2 foreign defers, own old-gen / post-adopt error fails settled(), and a 2nd
         *    failed producer on StampSlot cancels retirement with ECANCELED. */
        {
            let s_own = ok!(kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(20, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            ));
            let s_old = ok!(kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(20, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            ));
            let (f_own, _) = ok!(s_own.push(true));
            fence::export_source(
                &f_own,
                fence::FwSource {
                    qid: 20,
                    ts: 5,
                    render: false,
                    vm: 7,
                    gen: 3,
                    has_host_ts: false,
                },
            );
            let (f_f1, _) = ok!(s1.push(true));
            fence::export_source(
                &f_f1,
                fence::FwSource {
                    qid: 10,
                    ts: 6,
                    render: false,
                    vm: 7,
                    gen: 3,
                    has_host_ts: false,
                },
            );
            let (f_f2, _) = ok!(s2.push(true));
            fence::export_source(
                &f_f2,
                fence::FwSource {
                    qid: 11,
                    ts: 7,
                    render: false,
                    vm: 7,
                    gen: 3,
                    has_host_ts: false,
                },
            );
            let mut fw_own1 = queue::FwWaits::new();
            assert!(fw_own1.adopt(&f_own, 7, false));
            assert!(fw_own1.adopt(&f_f1, 7, false));
            assert!(fw_own1.settled(true, 0, 3));
            assert_eq!(fw_own1.live_foreign_count(Some(20)), 1);
            assert!(queue::g17p_fw_wait_representable(
                fw_own1.live_foreign_count(Some(20)),
                false
            ));
            assert_eq!(
                fw_own1.own_fence(20).map(|f| f.raw()),
                Some(f_own.raw())
            );
            assert_eq!(
                fw_own1.first_foreign_fence(Some(20)).map(|f| f.raw()),
                Some(f_f1.raw())
            );
            let mut deps = [(0u32, 0u64, 0u64); 4];
            assert_eq!(fw_own1.take_for_qid(true, 0, Some(20), &mut deps), 1);
            assert_eq!(deps[0].0, 10);
            /* Own + 2 foreign defers via settle_inputs_max with max_waits=1, own_qid=Some(20). */
            let agg_o2 =
                ok!(shim::OutFence::new()).arm(&[f_own.raw(), f_f1.raw(), f_f2.raw()], None);
            let mut in_o2 = KVec::new();
            assert!(in_o2.push(agg_o2, GFP_KERNEL).is_ok());
            let mut w_o2 = KVec::new();
            let mut fail_o2 = false;
            let mut fw_o2 = queue::FwWaits::new();
            ok!(queue::settle_inputs_max(
                &mut in_o2,
                &mut w_o2,
                &mut fail_o2,
                1,
                Some(20),
                false,
                &mut fw_o2,
                7,
                3,
            ));
            assert!(in_o2.is_empty());
            assert_eq!(w_o2.len(), 1);
            assert!(!fw_o2.has_pending());
            /* Same-QID old generation fails settled(). */
            let (f_old, _) = ok!(s_old.push(true));
            fence::export_source(
                &f_old,
                fence::FwSource {
                    qid: 20,
                    ts: 1,
                    render: false,
                    vm: 7,
                    gen: 2,
                    has_host_ts: false,
                },
            );
            let mut fw_old = queue::FwWaits::new();
            assert!(fw_old.adopt(&f_old, 7, false));
            assert!(!fw_old.settled(true, 0, 3));
            /* 2-slot StampSlot producer error propagation + same-QID post-adopt error. */
            let s_cons = ok!(kernel::sync::Arc::pin_init(
                fence::StampSlot::new_with_base(20, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            ));
            let (f_cons, st_cons) = ok!(s_cons.push(true));
            s_cons.set_producer(st_cons, &f_f1);
            s_cons.set_producer(st_cons, &f_own);
            let mut fw_own_err = queue::FwWaits::new();
            assert!(fw_own_err.adopt(&f_own, 7, false));
            s_own.abort_all(ENODATA);
            assert!(!fw_own_err.settled(true, 0, 3));
            assert_eq!(s_cons.retire_hardirq(st_cons, 1), 1);
            assert_eq!(shim::fence_error(f_cons.raw()), ECANCELED.to_errno());
            s_old.abort_all(EIO);
        }
        /* 6) Producer failing between adopt() and settled() must NOT be dropped, and an
         *    OutFence whose child failed before adopt() while a sibling stays live must
         *    refuse adoption so host cancellation preserves the error. */
        let mut fw_err = queue::FwWaits::new();
        assert!(fw_err.adopt(&f1, 7, false));
        assert!(fw_err.adopt(&f2, 7, false));
        s2.abort_all(ENODATA);
        assert!(!fw_err.settled(true, 0, 0));
        assert!(fw_err.has_pending());
        let mut fw_agg_err = queue::FwWaits::new();
        assert!(!fw_agg_err.adopt(&agg_live, 7, false));
        assert!(!fw_agg_err.has_pending());
        s1.abort_all(EIO);

        /* Bounded firmware-cached budget: >64 contexts and failed descriptor setups fall back
         * cleanly to uncached, rollback frees pre-mapping slots, and late drops after
         * release_cached() see released=true so they free immediately. */
        {
            let mut b = fw::FwCachedBudget::default();
            for _ in 0..fw::FW_CACHED_CTX_MAX {
                assert!(b.can_reserve(CachedFamily::Context, 0xc000));
                b.commit_reserve(CachedFamily::Context, 0xc000);
            }
            assert!(!b.can_reserve(CachedFamily::Context, 0xc000));
            /* Descriptor budget stays independent up to FW_CACHED_DESC_MAX_BYTES / MAX_OBJS. */
            let chunk = 512 * 1024;
            let mut desc_n = 0usize;
            while b.can_reserve(CachedFamily::Descriptor, chunk) {
                b.commit_reserve(CachedFamily::Descriptor, chunk);
                desc_n += 1;
            }
            assert!(desc_n > 0);
            assert!(b.desc_bytes <= fw::FW_CACHED_DESC_MAX_BYTES);
            assert!(b.total_objs <= fw::FW_CACHED_MAX_OBJS);
            assert!(!b.can_reserve(CachedFamily::Descriptor, chunk));
            /* Rollback on pre-mapping failure returns the slot. */
            b.rollback_reserve(CachedFamily::Descriptor, chunk);
            assert!(b.can_reserve(CachedFamily::Descriptor, chunk));
            /* Late drop after release_cached() observes released=true and rejects new reserves. */
            b.mark_released();
            assert!(b.is_released());
            assert!(!b.can_reserve(CachedFamily::Context, 0xc000));
            assert!(!b.can_reserve(CachedFamily::Descriptor, chunk));
            b.reset();
            assert!(!b.is_released());
            assert!(b.can_reserve(CachedFamily::Context, 0xc000));
        }

        /* G17P compute MCache range encoding & KickEntry binding (stock g17/fw/kick.rs). */
        let mut cdesc = ok!(alloc_buf(0x1000, 0));
        let mcnt = ok!(cmd::write_sksm_compute_mcache_g17p(
            cdesc.as_mut_slice(),
            6,
            &[(0x10_0000_0000, 0x10_0400_0000)],
        ));
        assert_eq!(mcnt, 1);
        let w_start = u64::from_le_bytes(ok!(
            cdesc[cmd::G17P_MCACHE_OFFSET..cmd::G17P_MCACHE_OFFSET + 8].try_into()
        ));
        let w_end = u64::from_le_bytes(ok!(
            cdesc[cmd::G17P_MCACHE_OFFSET + 8..cmd::G17P_MCACHE_OFFSET + 16].try_into()
        ));
        assert_eq!(
            w_start,
            (0x10_0000_0000u64 / 0x80) | (6u64 << 41) | (0x118u64 << 47)
        );
        assert_eq!(
            w_end,
            (0x10_0400_0000u64 / 0x80) | (1u64 << 41) | (1u64 << 43)
        );
        let mut ke = [0u8; 0x200];
        let mva = 0x71_0008_0000u64 + cmd::G17P_MCACHE_OFFSET as u64;
        cmd::set_sksm_kick_entry_mcache(&mut ke, mva, mcnt);
        assert_eq!(
            u64::from_le_bytes(ok!(ke[0..8].try_into())) & (1u64 << 58),
            1u64 << 58
        );
        assert_eq!(
            u64::from_le_bytes(ok!(ke[8..16].try_into())),
            (mva >> 5) << 6
        );
        let value = |v: &[(u32, u64)], r: u32| v.iter().find(|&&(x, _)| x == r).map(|&(_, x)| x);
        for (r, want) in [
            (0x1a099, 0x10_0040_0080),
            (0x1a0a1, 0xc000_3800),
            (0x1a069, 0x6f_0000_0000),
            (0x1a071, 0x3feff),
            (0x1a0c9, 0x100_1002_0000),
            (0x1a0d1, 0x160_0000_0000),
            (0x101c9, 0x403dd),
            (0x0d471, 8),
            (0x1a0f1, 0x70),
            (0x10799, 0x160_0000),
        ] {
            assert_eq!(value(&ta_rq, r), Some(want));
        }
        for (r, want) in [
            (0x1a0a9, 0x10_0040_0080),
            (0x1a0b1, 0xc000_3800),
            (0x1a079, 0x6f_0000_0000),
            (0x1a081, 0x3feff),
            (0x1a0d9, 0x100_1002_0000),
            (0x1a0e1, 0x160_0000_0000),
            (0x101c1, 0x403dd),
            (0x0d469, 8),
            (0x1a0f9, 0x70),
            (0x10791, 0x160_0200),
        ] {
            assert_eq!(value(&fs_rq, r), Some(want));
        }
        assert_eq!(value(&fs_plain, 0x10791), Some(0xff_0200));
        /* Everything else in order, as without ray queries. */
        let others = |v: &[(u32, u64)]| v.iter().filter(|&&(r, _)| r != 0x017d9).count();
        assert_eq!((others(&ta_rq), others(&fs_rq)), (73, 89));
        assert!(ta_rq
            .iter()
            .filter(|&&(r, _)| r != 0x017d9)
            .zip(ta_plain.iter())
            .all(|(&(a, _), &(b, _))| a == b));
        let mut ke = [0u8; 0x200];
        for scs in [false, true] {
            cmd::encode_sksm_render_kick_entry(
                &mut ke,
                false,
                true,
                7,
                2,
                1,
                0,
                &[],
                0,
                0x70_6400_0000,
                0,
                32,
                fs1,
                false,
                None,
                scs,
            );
            let hdr = rd64(&ke, 0);
            assert_eq!(hdr >> 61 & 1, u64::from(scs));
        }
    }

    #[test]
    fn test_classic_priv_cluster_layout() {
        let spec = ok!(chip::lookup_by_id(0x8132));
        let prof = abi::select_profile(spec, core::ptr::null_mut());
        let opp = chip::OppTable::load(core::ptr::null_mut(), false, 720);

        let mk_buf = |v: &mut KVVec<u8>, va: u64| -> initdata::FwBuf {
            initdata::FwBuf {
                cpu: v.as_mut_ptr(),
                pages_ptr: core::ptr::null(),
                nr_pages: 0,
                gpu_va: va,
                size: v.len(),
            }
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
        let mut hwdata_b: KVVec<u8> = ok!(KVVec::with_capacity(0x8000, GFP_KERNEL));
        ok!(hwdata_b.resize(0x8000, 0, GFP_KERNEL));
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
        initdata::populate_classic_bundle(spec, 0, None, &opp, 10, &mut data);

        /* Every Classic 27.2 (`26B123`) sub-object inside `priv_cluster` with its exact ABI size. */
        let rt = 0x3000usize;
        let off = |va: u64| -> usize {
            assert!(va >= pva);
            (va - pva) as usize
        };
        let regions: [(usize, usize); 21] = [
            (off(rd64(&bundle, rt + 0x1a0)), 0x30),
            (off(rd64(&bundle, rt + 0x1c0)), 0x30),
            (
                off(rd64(&root, core::mem::offset_of!(abi::FwRoot, status_a_va))),
                0x20,
            ),
            (off(rd64(&bundle, rt + 0x1e0)), 0x30),
            (off(rd64(&bundle, rt + 0x1f0)), 0x30),
            (off(rd64(&hwdata_b, 0x3b98)), 0x4),
            (off(rd64(&bundle, rt + 0x1d0)), 0x1b0),
            (off(rd64(&bundle, rt + 0x20)), 12 * 0x40),
            (off(rd64(&bundle, rt + 0x1b8)), 0x4000),
            (off(rd64(&bundle, rt + 0x1c8)), 0x4800),
            (off(rd64(&bundle, rt + 0x1e8)), 0x4800),
            (
                off(rd64(&root, core::mem::offset_of!(abi::FwRoot, status_b_va))),
                0xedd0,
            ),
            (off(rd64(&bundle, rt + 0x2c8)), 0x4000),
            (off(rd64(&bundle, rt + 0x254)), 0xc18),
            (off(rd64(&bundle, rt + 0x25c)), 0x1248),
            (off(rd64(&bundle, rt + 0x264)), 0xe10),
            (off(rd64(&bundle, rt + 0x26c)), 0x60),
            (off(rd64(&bundle, rt + 0x38)), 12 * 0x2000),
            (off(rd64(&bundle, rt + 0x1d8)), 0x28800),
            (off(rd64(&bundle, rt + 0x200)), 0x79800),
            (off(rd64(&bundle, rt + 0x1f8)), 0x9000),
        ];

        for (i, &(start_a, len_a)) in regions.iter().enumerate() {
            let end_a = start_a + len_a;
            assert!(end_a <= initdata::CLASSIC_PRIV_CLUSTER_SIZE);
            for &(start_b, len_b) in &regions[i + 1..] {
                let end_b = start_b + len_b;
                assert!(end_a <= start_b || end_b <= start_a);
            }
        }
    }

    #[test]
    fn test_abandoned_vm_eviction_policy() {
        /* SKSM evicts once userspace released the VM, it is quarantined, and no queue remains. */
        assert!(vm::should_evict_abandoned_vm(false, true, true, 0));
        assert!(!vm::should_evict_abandoned_vm(false, false, true, 0));
        assert!(!vm::should_evict_abandoned_vm(false, true, false, 0));
        assert!(!vm::should_evict_abandoned_vm(false, true, true, 1));
        /* Classic has no ContextKill: quarantined pipes keep running until reclaim drops the VM. */
        assert!(!vm::should_evict_abandoned_vm(true, true, true, 0));
        assert!(!vm::should_evict_abandoned_vm(true, false, true, 0));
        assert!(!vm::should_evict_abandoned_vm(true, true, false, 0));
    }

    #[test]
    fn test_stage_a_eligibility() {
        use sleep::{FabricSnapshot, StageAController, StageAQuiescence};

        let quiet = StageAQuiescence { healthy: true, ..Default::default() };
        let classic = ok!(chip::lookup_by_id(0x8132));
        let neo = ok!(chip::lookup_by_id(0x8140));
        let mut ctl = StageAController::new();
        assert_eq!(ctl.arm(ctl.can_restart(classic), quiet, 0), Err(EOPNOTSUPP));
        assert!(ctl.arm(ctl.can_restart(neo), quiet, 0).is_ok());
        ok!(ctl.cancel());
        ctl.fabric = FabricSnapshot::capture(classic, 0x0100_1000, |_| 1);
        assert!(ctl.arm(ctl.can_restart(classic), quiet, 0).is_ok());
        ok!(ctl.cancel());
        for spec in chip::CHIPS.iter().filter(|s| s.hal_gen >= 300) {
            assert_eq!(ctl.arm(ctl.can_restart(spec), quiet, 0), Err(EOPNOTSUPP));
        }
    }

    #[test]
    fn test_stage_b_capabilities() {
        use chip::{CHIP_F_AXI2AF, CHIP_F_DUAL_ASC, CHIP_F_FABRIC_BRIDGE};

        let mut classic = *ok!(chip::lookup_by_id(0x8132));
        let mut dual = *ok!(chip::lookup_by_id(0x8140));
        // Neither path relies on the identity of the part carrying the capabilities.
        classic.chip_id = 0;
        dual.chip_id = 0;
        assert!(sleep::supported(&classic));
        assert!(sleep::supported(&dual));
        assert!(!sleep::supported(ok!(chip::lookup_by_id(0x6030))));

        classic.flags |= CHIP_F_DUAL_ASC;
        assert!(!sleep::supported(&classic));
        classic.flags &= !(CHIP_F_DUAL_ASC | CHIP_F_AXI2AF);
        assert!(!sleep::supported(&classic));
        for flag in [CHIP_F_DUAL_ASC, CHIP_F_FABRIC_BRIDGE] {
            let mut missing = dual;
            missing.flags &= !flag;
            assert!(!sleep::supported(&missing));
        }
        // Even a dual-ASC part with a bridge cannot use HAL200 recovery offsets on HAL300.
        dual.hal_gen = 300;
        assert!(!sleep::supported(&dual));
        for spec in chip::CHIPS.iter().filter(|s| s.hal_gen >= 300) {
            let mut bridged = *spec;
            bridged.flags |= CHIP_F_FABRIC_BRIDGE | CHIP_F_DUAL_ASC;
            assert!(!sleep::supported(&bridged));
        }
    }

    #[test]
    fn test_stage_b_mmio_bounds() {
        let classic = ok!(chip::lookup_by_id(0x8132));
        let dual = ok!(chip::lookup_by_id(0x8140));
        let asc = (regs::ASC_CPU_STATUS + 4) as u64;
        let bridge = (regs::SGX_G17_BRIDGE_CTRL_1 + 4) as u64;
        let fabric = 0x0100_1000;
        assert!(sleep::mmio_supported(classic, asc, fabric));
        assert!(!sleep::mmio_supported(classic, asc - 1, fabric));
        assert!(!sleep::mmio_supported(classic, asc, fabric - 1));
        assert!(sleep::mmio_supported(dual, 0, bridge));
        assert!(!sleep::mmio_supported(dual, 0, bridge - 1));
        assert!(!sleep::mmio_supported(dual, asc, 0));
    }

    #[test]
    fn test_stage_a_dual_asc_order_and_failures() {
        use sleep::Asc::{Gfx, Gfx1};
        use sleep::WakeStep::*;
        use sleep::{CompleteAction, StageAController, StageAQuiescence, StageAState};

        let quiet = StageAQuiescence { healthy: true, ..Default::default() };
        let mut ctl = StageAController::new();
        let neo = ok!(chip::lookup_by_id(0x8140));
        let generation = ok!(ctl.arm(ctl.can_restart(neo), quiet, 9));
        ok!(ctl.begin_prepare(true, quiet, 9));
        assert_eq!(sleep::STOP_ORDER, [Gfx, Gfx1]);

        let mut abort = ctl;
        abort.abort_prepare_before_commit();
        assert!(matches!(abort.state(), StageAState::Armed { .. }));
        ok!(abort.begin_prepare(true, quiet, 9));
        assert_eq!(abort.on_complete(false, false, false, 9, false),
                   CompleteAction::AbortedBeforeStop);
        assert!(abort.allows_open());
        for (ran, ok) in [(false, false), (true, false)] {
            let mut failed = ctl;
            assert!(matches!(failed.on_complete(ran, ok, true, 10, false),
                             CompleteAction::PinFailed { .. }));
            assert!(!failed.allows_open());
        }

        assert_eq!(ctl.on_complete(true, true, true, 10, false),
                   CompleteAction::WarmRestart { generation });
        let expected = [
            Raise, Bridge, Auto, Pmp, Gating, Rings, Restart(Gfx1), Restart(Gfx),
            PowerOnDone(Gfx), PowerOnDone(Gfx1),
        ];
        for fail in 0..=expected.len() {
            let mut attempt = ctl;
            let mut seen = [None; 10];
            let mut count = 0;
            let result = sleep::wake_g17p(|step| {
                if let Some(slot) = seen.get_mut(count) {
                    *slot = Some(step);
                }
                count += 1;
                if count == fail + 1 { Err(EIO) } else { Ok(()) }
            });
            let n = (fail + 1).min(expected.len());
            assert_eq!(count, n);
            assert_eq!(&seen[..n], &expected.map(Some)[..n]);
            attempt.finish_restart(result.is_ok());
            if fail == expected.len() {
                assert_eq!(attempt.state(), StageAState::Running);
                assert_eq!(attempt.epoch(), 1);
            } else {
                assert!(matches!(attempt.state(), StageAState::FailedPinned { .. }));
                assert_eq!(attempt.epoch(), 0);
                assert!(!attempt.allows_open());
            }
        }
    }

    #[test]
    fn test_stage_a_cached_pool_restart() {
        use CachedFamily::{Context, Descriptor, Qrec};

        let mut pool = fw::FwPoolInner::default();
        let sizes = [0xc000, 0xc000, fw::SKSM_RENDER_QUEUE_SIZE];
        let mut previous = [0; 3];
        for cycle in 0..4 {
            for (i, family) in [Context, Descriptor, Qrec].into_iter().enumerate() {
                let size = sizes[i];
                assert!(pool.reserve_cached(family, size));
                pool.stats.allocated(family, true);
                let va = ok!(pool.alloc_va(size));
                if cycle != 0 {
                    assert_eq!(va, previous[i]);
                }
                previous[i] = va;
                pool.retain(fw::RetainedFwObj::kunit_entry(family, 17, true));
            }
            assert_eq!(pool.cached.total_objs, 3);
            assert_eq!(pool.stats.qrec_retained, 1);
            let retained = pool.release_cached();
            assert_eq!(retained.len(), 3);
            assert!(pool.cached.is_released());
            assert!(!pool.reserve_cached(Qrec, sizes[2]));
            assert_eq!(pool.cached.total_objs, 0);
            assert_eq!(pool.cached.qrec_count, 0);
            assert_eq!(pool.cached.ctx_count, 0);
            assert_eq!(pool.cached.desc_bytes, 0);
            assert_eq!(pool.stats.qrec_fresh, 0);
            assert_eq!(pool.stats.qrec_retained, 0);
            assert_eq!(pool.stats.ctx_retained, 0);
            assert_eq!(pool.stats.desc_retained, 0);
            for (va, size) in previous.into_iter().zip(sizes) {
                pool.return_va(va, size);
            }
            pool.cached.reset();
            assert!(pool.take_qrec(u64::MAX, u64::MAX).is_none());
            assert!(pool.take_ctx(u64::MAX).is_none());
        }
    }

    #[test]
    fn test_stage_a_fabric_restore() {
        use core::cell::Cell;
        use sleep::FabricSnapshot;

        const BASE: usize = 0x0100_0000;
        const SIZE: u64 = 0x0100_1000;
        let spec = ok!(chip::lookup_by_id(0x8132));
        let boot = |off: usize| 0x8000_0000 | off as u32;
        let mut captured = 0;
        let snapshot = FabricSnapshot::capture(spec, SIZE, |off| {
            captured += 1;
            boot(off)
        });
        assert_eq!(captured, 29);

        // Mix retained and reset words. Track the final read relative to the last write.
        let lost = [BASE + 0x24c, BASE + 0x104, BASE + 0x600, BASE + 0xc00, BASE];
        let mut writes = [(0, 0); 5];
        let mut count = 0;
        let mut reads = 0;
        let last_read = Cell::new(None);
        snapshot.restore(
            spec,
            SIZE,
            |off| {
                reads += 1;
                last_read.set(Some(off));
                if lost.contains(&off) { 0 } else { boot(off) }
            },
            |off, val| {
                last_read.set(None);
                if let Some(slot) = writes.get_mut(count) {
                    *slot = (off, val);
                }
                count += 1;
            },
        );
        assert_eq!(count, lost.len());
        assert_eq!(writes, lost.map(|off| (off, boot(off))));
        assert_eq!(reads, 30);
        assert_eq!(last_read.get(), Some(BASE));

        // A later wake loses auto-gating alone. Still flush through unchanged global control.
        let mut reads = 0;
        let mut writes = 0;
        let mut restored = None;
        snapshot.restore(
            spec,
            SIZE,
            |off| {
                reads += 1;
                last_read.set(Some(off));
                if off == BASE + 0x600 { 0 } else { boot(off) }
            },
            |off, val| {
                writes += 1;
                restored = Some((off, val));
            },
        );
        assert_eq!(writes, 1);
        assert_eq!(restored, Some((BASE + 0x600, boot(BASE + 0x600))));
        assert_eq!(reads, 30);
        assert_eq!(last_read.get(), Some(BASE));

        // No reset means no writes and no extra read-back.
        let mut reads = 0;
        let mut writes = 0;
        snapshot.restore(
            spec,
            SIZE,
            |off| {
                reads += 1;
                boot(off)
            },
            |_, _| writes += 1,
        );
        assert_eq!(reads, 29);
        assert_eq!(writes, 0);
    }

    #[test]
    fn test_stage_a_fabric_restore_guards() {
        use sleep::FabricSnapshot;

        let classic = ok!(chip::lookup_by_id(0x8132));
        let g15s = ok!(chip::lookup_by_id(0x6030));
        let g17p = ok!(chip::lookup_by_id(0x8140));
        let size = 0x0100_1000;
        let valid = FabricSnapshot::capture(classic, size, |_| 1);
        let mut reads = 0;
        let mut writes = 0;
        let mut read = |_| {
            reads += 1;
            0
        };
        let mut write = |_, _| writes += 1;
        FabricSnapshot::EMPTY.restore(classic, size, &mut read, &mut write);
        for (spec, len) in [(classic, size - 1), (g15s, 0x0100_0000), (g17p, size)] {
            let invalid = FabricSnapshot::capture(spec, len, &mut read);
            invalid.restore(classic, size, &mut read, &mut write);
            valid.restore(spec, len, &mut read, &mut write);
        }
        assert_eq!(reads, 0);
        assert_eq!(writes, 0);
    }

    #[test]
    fn test_stage_a_s2r_state_machine_and_aborts() {
        use sleep::{CompleteAction, PrepareAction, StageAController, StageAQuiescence, StageAState};

        let quiet = StageAQuiescence {
            healthy: true,
            ..StageAQuiescence::default()
        };

        /* 1. Unsupported chip refuses arming. */
        let mut ctl = StageAController::new();
        assert!(ctl.allows_open());
        assert_eq!(ctl.arm(false, quiet, 0), Err(EOPNOTSUPP));
        assert_eq!(ctl.state(), StageAState::Running);

        /* 2. Every non-quiescent condition refuses arming and keeps admission open. */
        for busy in [
            StageAQuiescence { open_files: 1, ..quiet },
            StageAQuiescence { live_vms: 1, ..quiet },
            StageAQuiescence { active_kicks: 1, ..quiet },
            StageAQuiescence { quarantined_classic_comp: 1, ..quiet },
            StageAQuiescence { quarantined_classic_render: 1, ..quiet },
            StageAQuiescence { quarantined_sksm_comp: 1, ..quiet },
            StageAQuiescence { quarantined_sksm_render: 1, ..quiet },
            StageAQuiescence { held_kills: 1, ..quiet },
            StageAQuiescence { address_space_leaked: true, ..quiet },
            StageAQuiescence { recovery_active: true, ..quiet },
            StageAQuiescence { healthy: false, ..quiet },
            StageAQuiescence { stopped: true, ..quiet },
        ] {
            assert_eq!(ctl.arm(true, busy, 0), Err(EBUSY));
            assert_eq!(ctl.state(), StageAState::Running);
            assert!(ctl.allows_open());
        }

        /* 3. Unarmed firmware sleep is refused; unarmed s2idle skips while holding genpd. */
        assert_eq!(ctl.begin_prepare(true, quiet, 0), Err(EBUSY));
        assert_eq!(
            ctl.begin_prepare(false, quiet, 0),
            Ok(PrepareAction::SkipNonFirmware)
        );
        assert!(ctl.holds_genpd_noirq(false));

        /* 4. Arm closes admission; cancel cleanly reopens admission. */
        let gen1 = ok!(ctl.arm(true, quiet, 5));
        assert!(!ctl.allows_open());
        assert!(matches!(
            ctl.state(),
            StageAState::Armed { generation, pre_resume_count: 5 } if generation == gen1
        ));
        assert_eq!(ctl.begin_prepare(false, quiet, 5), Err(EBUSY)); /* s2idle refused when armed */
        assert_eq!(ctl.cancel(), Ok(()));
        assert_eq!(ctl.state(), StageAState::Running);
        assert!(ctl.allows_open());

        /* 5. Aborted suspend BEFORE commit stop restores Running cleanly. */
        let gen2 = ok!(ctl.arm(true, quiet, 5));
        assert_eq!(
            ctl.begin_prepare(true, quiet, 5),
            Ok(PrepareAction::ArmCommitStop { generation: gen2 })
        );
        assert!(ctl.holds_genpd_noirq(true));
        assert_eq!(ctl.cancel(), Err(EBUSY)); /* cannot cancel once Quiesced */
        assert_eq!(
            ctl.on_complete(false, false, false, 5, false),
            CompleteAction::AbortedBeforeStop
        );
        assert_eq!(ctl.state(), StageAState::Running);
        assert_eq!(ctl.restart_count(), 0);
        assert!(ctl.allows_open());

        /* 6. Failed commit-prepare rollback returns cleanly to Armed so operator can cancel. */
        let _ = ok!(ctl.arm(true, quiet, 5));
        assert!(ctl.begin_prepare(true, quiet, 5).is_ok());
        ctl.abort_prepare_before_commit();
        assert!(matches!(ctl.state(), StageAState::Armed { .. }));
        assert_eq!(ctl.cancel(), Ok(()));

        /* 7. Genuine physical S2R (commit ok + pm_resume_via_firmware + resume counter advance)
         *    warms firmware and advances restart_count & epoch. */
        let gen3 = ok!(ctl.arm(true, quiet, 5));
        assert_eq!(
            ctl.begin_prepare(true, quiet, 5),
            Ok(PrepareAction::ArmCommitStop { generation: gen3 })
        );
        assert_eq!(
            ctl.on_complete(true, true, true, 6, false),
            CompleteAction::WarmRestart { generation: gen3 }
        );
        assert!(!ctl.allows_open());
        ctl.finish_restart(true);
        assert_eq!(ctl.state(), StageAState::Running);
        assert_eq!(ctl.restart_count(), 1);
        assert_eq!(ctl.epoch(), 1);
        assert!(ctl.allows_open());

        /* 8. Dark wake stays parked until real non-dark wake advances resume counter. */
        let gen4 = ok!(ctl.arm(true, quiet, 6));
        assert!(ctl.begin_prepare(true, quiet, 6).is_ok());
        assert_eq!(
            ctl.on_complete(true, true, true, 7, true),
            CompleteAction::DeferDarkWake
        );
        assert!(matches!(ctl.state(), StageAState::Stopped { .. }));
        assert_eq!(ctl.begin_prepare(true, quiet, 7), Ok(PrepareAction::KeepParked));
        let mut failed = ctl;
        failed.park_failed();
        assert!(matches!(failed.state(), StageAState::FailedPinned { .. }));
        assert_eq!(failed.cancel(), Err(EBUSY));
        let mut aborted = ctl;
        assert_eq!(
            aborted.on_complete(false, false, true, 7, false),
            CompleteAction::PinFailed { reason: "no_physical_wake" }
        );
        assert_eq!(
            ctl.on_complete(false, false, true, 8, false),
            CompleteAction::WarmRestart { generation: gen4 }
        );
        ctl.finish_restart(true);
        assert_eq!(ctl.restart_count(), 2);

        /* 9. A stopped ASC without a resume counter advance stays pinned. */
        let mut ctl_ab = StageAController::new();
        let _ = ok!(ctl_ab.arm(true, quiet, 10));
        assert!(ctl_ab.begin_prepare(true, quiet, 10).is_ok());
        assert_eq!(
            ctl_ab.on_complete(true, true, true, 10, false),
            CompleteAction::PinFailed { reason: "no_physical_wake" }
        );
        assert!(!ctl_ab.allows_open());
        assert_eq!(ctl_ab.cancel(), Err(EBUSY));
        assert_eq!(ctl_ab.arm(true, quiet, 11), Err(EBUSY));

        /* 10. A failed stop must stay pinned even if the first wake was dark. */
        for dark_wake in [false, true] {
            let mut ctl_ce = StageAController::new();
            let _ = ok!(ctl_ce.arm(true, quiet, 10));
            assert!(ctl_ce.begin_prepare(true, quiet, 10).is_ok());
            assert_eq!(
                ctl_ce.on_complete(true, false, true, 11, dark_wake),
                CompleteAction::PinFailed { reason: "commit_stop_failed" }
            );
            assert!(!ctl_ce.allows_open());
            assert_eq!(ctl_ce.begin_prepare(true, quiet, 11), Err(EBUSY));
        }

        /* 11. Warm restart handshake failure -> FailedPinned! */
        let mut ctl_wf = StageAController::new();
        let _ = ok!(ctl_wf.arm(true, quiet, 10));
        assert!(ctl_wf.begin_prepare(true, quiet, 10).is_ok());
        assert!(matches!(
            ctl_wf.on_complete(true, true, true, 11, false),
            CompleteAction::WarmRestart { .. }
        ));
        ctl_wf.finish_restart(false);
        assert!(matches!(
            ctl_wf.state(),
            StageAState::FailedPinned { reason: "warm_restart_failed" }
        ));
        assert!(!ctl_wf.allows_open());
    }

    #[test]
    fn test_stage_c_classic_live_client_s2r() {
        use sleep::{
            CompleteAction, PrepareAction, StageAController, StageAQuiescence, StageAState,
        };

        let classic = ok!(chip::lookup_by_id(0x8132));
        let neo = ok!(chip::lookup_by_id(0x8140));
        let g15s = ok!(chip::lookup_by_id(0x6030));
        assert!(sleep::live_clients_supported(classic));
        assert!(sleep::live_clients_supported(neo));
        assert!(!sleep::live_clients_supported(g15s));
        for spec in chip::CHIPS.iter().filter(|s| s.hal_gen >= 300) {
            assert!(!sleep::live_clients_supported(spec));
        }

        let live = StageAQuiescence {
            open_files: 6,
            live_vms: 2,
            healthy: true,
            ..Default::default()
        };
        assert!(!live.is_quiescent());
        assert!(live.is_quiescent_live());

        /* 1. Unarmed auto live-client deep sleep succeeds with live clients/VMs. */
        let mut ctl = StageAController::new();
        assert_eq!(
            ctl.begin_prepare_live(true, live, 4, true),
            Ok(PrepareAction::ArmCommitStop { generation: 1 })
        );
        assert!(matches!(
            ctl.state(),
            StageAState::Quiesced {
                generation: 1,
                pre_resume_count: 4,
                auto_live: true,
            }
        ));
        assert!(!ctl.allows_open());
        assert!(ctl.holds_genpd_noirq(true));
        assert_eq!(
            ctl.on_complete(true, true, true, 5, false),
            CompleteAction::WarmRestart { generation: 1 }
        );
        ctl.finish_restart(true);
        assert_eq!(ctl.state(), StageAState::Running);
        assert!(ctl.allows_open());
        assert_eq!(ctl.restart_count(), 1);
        assert_eq!(ctl.epoch(), 1);

        /* 2. Active kicks, quarantine, leak, or recovery still refuse live-client S2R. */
        for busy in [
            StageAQuiescence { active_kicks: 1, ..live },
            StageAQuiescence { quarantined_classic_render: 1, ..live },
            StageAQuiescence { address_space_leaked: true, ..live },
            StageAQuiescence { recovery_active: true, ..live },
        ] {
            assert!(!busy.is_quiescent_live());
            assert_eq!(ctl.begin_prepare_live(true, busy, 5, true), Err(EBUSY));
            assert_eq!(ctl.state(), StageAState::Running);
            assert_eq!(ctl.last_outcome(), "refused_busy");
        }

        /* 3. Prepare-time abort rolls auto_live back to Running (not Armed). */
        assert!(ctl.begin_prepare_live(true, live, 5, true).is_ok());
        ctl.abort_prepare_before_commit();
        assert_eq!(ctl.state(), StageAState::Running);
        assert!(ctl.allows_open());

        /* 4. Pre-commit sleep abort returns cleanly to Running. */
        assert!(ctl.begin_prepare_live(true, live, 5, true).is_ok());
        assert_eq!(
            ctl.on_complete(false, false, false, 5, false),
            CompleteAction::AbortedBeforeStop
        );
        assert_eq!(ctl.state(), StageAState::Running);
        assert!(ctl.allows_open());

        /* 5. Dark wake preserves auto_live across Stopped -> KeepParked -> WarmRestart. */
        assert!(ctl.begin_prepare_live(true, live, 5, true).is_ok());
        assert!(ctl.is_auto_live());
        assert_eq!(
            ctl.on_complete(true, true, true, 6, true),
            CompleteAction::DeferDarkWake
        );
        assert!(ctl.is_auto_live());
        assert_eq!(
            ctl.begin_prepare_live(true, live, 6, true),
            Ok(PrepareAction::KeepParked)
        );
        assert!(ctl.is_auto_live());
        assert!(matches!(
            ctl.on_complete(false, false, true, 7, false),
            CompleteAction::WarmRestart { .. }
        ));
        ctl.finish_restart(true);
        assert!(!ctl.is_auto_live());
        assert_eq!(ctl.state(), StageAState::Running);

        /* 6. s2idle stays SkipNonFirmware; non-Stage-C (allow_auto_live=false) stays refused. */
        assert_eq!(
            ctl.begin_prepare_live(false, live, 7, true),
            Ok(PrepareAction::SkipNonFirmware)
        );
        assert_eq!(ctl.begin_prepare_live(true, live, 7, false), Err(EBUSY));
        assert_eq!(ctl.last_outcome(), "refused_unarmed");

        /* 7. Dark-wake KeepParked failure pins auto_live controller closed (caller fail_stops). */
        assert_eq!(
            ctl.begin_prepare_live(true, live, 7, true),
            Ok(PrepareAction::ArmCommitStop { generation: 5 })
        );
        assert_eq!(
            ctl.on_complete(true, true, true, 8, true),
            CompleteAction::DeferDarkWake
        );
        assert_eq!(
            ctl.begin_prepare_live(true, live, 8, true),
            Ok(PrepareAction::KeepParked)
        );
        ctl.park_failed();
        assert!(matches!(
            ctl.state(),
            StageAState::FailedPinned { reason: "park_failed" }
        ));
        assert!(!ctl.allows_open());
        assert_eq!(ctl.begin_prepare_live(true, live, 8, true), Err(EBUSY));

        /* 8. Kick gate sleep-pause step: cancelled workers / KICK never block while sleeping. */
        assert_eq!(fw::kick_gate_sleep_step(false, false), fw::KickGateStep::Enter);
        assert_eq!(fw::kick_gate_sleep_step(false, true), fw::KickGateStep::Enter);
        assert_eq!(fw::kick_gate_sleep_step(true, false), fw::KickGateStep::Keep);
        assert_eq!(fw::kick_gate_sleep_step(true, true), fw::KickGateStep::Wait);
    }

    /* Expand each wire offset separately so KUnit reports the failing field. */
    macro_rules! check_words {
        ($read:ident, $buf:expr; $($offset:expr => $value:expr),+ $(,)?) => {
            $(assert_eq!($read($buf, $offset), $value);)+
        };
    }

    fn wire_buf(size: usize) -> KVVec<u8> {
        ok!(KVVec::from_elem(0, size, GFP_KERNEL))
    }

    fn register_off(slot: usize) -> usize {
        v::V26B123_REGISTER_MAP_OFF + slot * v::V26B123_REGISTER_MAP_ENTRY_SIZE
    }

    #[test]
    fn test_v26b123_register_table_and_remap() {
        let mut hw = wire_buf(v::V26B123_HWDATA_ALLOC_SIZE);
        let windows = &v::T6040_REGISTER_WINDOWS;
        let mut mapped_instances = 0usize;
        let mut saw_slot41 = false;
        let map = |va, phys, span, _| {
            mapped_instances += 1;
            saw_slot41 |= (phys, va, span) == (0x2_88e1_c000, 0xffff_fc21_8046_8000, 0x8000);
            Ok(())
        };
        ok!(v::populate_v26b123_register_table(&mut hw, windows, 0, map));
        /* Slots 3 and 20 each map four instances. */
        assert_eq!(mapped_instances, 31);
        assert!(saw_slot41);

        /* Reserved slots, read-only slot 4, GPTBAT (32 -> 37) and the last window (43 -> 48). */
        let reserved = [
            2, 5, 6, 7, 8, 25, 26, 27, 32, 35, 43, 47, 52, 53, 54, 55, 58,
        ];
        for slot in reserved {
            let off = register_off(slot);
            assert_eq!(rd64(&hw, off), 0);
            assert_eq!(rd32(&hw, off + 0x20), 2);
        }
        let gptbat = register_off(37);
        let last = register_off(48);
        check_words!(rd64, &hw;
            register_off(4) => 0x5_0244_c000, gptbat => v::GPTBAT_PHYS,
            gptbat + 8 => 0xffff_fc21_8041_0000, gptbat + 0x18 => 0xd6_0000,
            last => 0x2_88e6_0000, last + 0x18 => 0xe6_0000,
        );
        check_words!(rd32, &hw;
            register_off(4) + 0x20 => 0, gptbat + 0x10 => 0x2_0000,
            gptbat + 0x14 => 0x2_0000, gptbat + 0x20 => 2, last + 0x10 => 0x58,
        );

        let ignore = |_, _, _, _| Ok(());
        assert!(v::populate_v26b123_register_table(&mut hw, &windows[..24], 0, ignore).is_err());
        assert_eq!(v::v26b123_register_slot(25), None);
        assert_eq!(v::v26b123_register_slot(43), Some(48));
    }

    #[test]
    fn test_v26b123_hwdata_and_power_config() {
        let states_a = ok!(v::v26b123_parse_perf_map(&[
            0, 1, 2, 3, 4, 6, 8, 10, 12, 14, 15, 0, 0, 0, 0, 0,
        ]));
        let states_b = ok!(v::v26b123_parse_perf_map(&[
            0, 1, 2, 3, 4, 6, 7, 9, 11, 13, 15, 0, 0, 0, 0, 0,
        ]));
        let mut leakage = [0u32; 56];
        leakage[0] = 0x4120_0000;
        leakage[1] = 0x4130_0000;
        leakage[32] = 0x4080_0000;
        leakage[33] = 0x40a0_0000;
        leakage[52] = 0x4000_0000;
        leakage[54] = 0x3f80_0000;
        let cal = v::T6040Calibration {
            states_a,
            states_b,
            relative_a: [0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100],
            relative_b: [0, 0, 7, 14, 21, 35, 50, 64, 78, 92, 100],
            sram_min_mv: 810,
            leakage,
            max_power_mw: 70_000,
            active_mcc_mask: None,
            aon_table: None,
            clusters: 2,
            core_mask: 0xfffff,
            base_pstate: 1,
        };

        let mut opps = ok!(KVVec::from_elem(v::V26b123Opp::default(), 16, GFP_KERNEL));
        for (i, opp) in opps.iter_mut().enumerate() {
            opp.cells = 2;
            opp.freq_hz = i as u64 * 100_000_000;
            if i != 0 {
                opp.volt_uv[0] = 600_000 + i as u32 * 25_000;
                opp.volt_uv[1] = 605_000 + i as u32 * 25_000;
            }
        }
        assert!(cal.check_opps(&opps).is_ok());
        assert!(cal.check_cores(&[0x3ff, 0x3ff]).is_ok());
        assert!(cal.check_cores(&[0x3ff, 0x1ff]).is_err());

        let mut aux_opps = ok!(KVVec::from_elem(v::V26b123Opp::default(), 4, GFP_KERNEL));
        for (i, opp) in aux_opps.iter_mut().enumerate() {
            opp.cells = 1;
            opp.freq_hz = (i as u64 + 1) * 300_000_000;
            opp.volt_uv[0] = 700_000 + i as u32 * 50_000;
        }

        let mut hw = wire_buf(v::V26B123_HWDATA_ALLOC_SIZE);
        ok!(v::populate_v26b123_register_table(
            &mut hw,
            &v::T6040_REGISTER_WINDOWS,
            0,
            |_, _, _, _| Ok(()),
        ));
        let hw_args = v::V26b123HwDataArgs {
            chip_id: 0x6040,
            active_cores: 20,
            opps: &opps,
            cs_opps: Some(&aux_opps),
            afr_opps: &aux_opps,
            cal: &cal,
            perf_a_replicate_lanes: false,
            gptbat_va: 0xffff_fc21_8041_0000,
            gptbat_size: v::GPTBAT_SIZE,
            completion_low: [0x70_03f0_0000, 0x70_03f2_8000],
            completion_high: [0xffff_fc20_0048_0000, 0xffff_fc20_0070_0000],
            qos_va: 0xffff_fc20_0080_0000,
            auxiliary_va: 0xffff_fc20_0090_0000,
            relative_words: None,
            legacy_hw_overlay: &[],
            overrides: &v::T6040_HWDATA_OVERRIDES,
        };
        ok!(v::populate_v26b123_hwdata(&mut hw, &hw_args));

        /* The register map survives the HWData writes. Check both relative ladders, the
         * T6040 override, completion rings, QoS and policy tail. */
        check_words!(rd64, &hw;
            register_off(37) => v::GPTBAT_PHYS, 0x0fa0 => 0xffff_fc21_8041_0000,
            0x2740 => 0x70_03f0_0000, 0x2788 => 0xffff_fc20_0070_0000,
            0x27d8 => 0xffff_fc20_0080_0000, 0x27e0 => 0xffff_fc20_0090_0000,
        );
        check_words!(rd32, &hw;
            0x0fa8 => v::GPTBAT_SIZE, 0x0fb0 => 0x6040, 0x1044 => 12, 0x10a4 => 20,
            0x10d4 => 19, 0x10dc => 20, 0x19e4 => 0, 0x19e4 + 10 * 4 => 0x42c8_0000,
            0x1a24 + 10 * 4 => 0x42c8_0000, 0x268c => 20, 0x271c => 150, 0x2734 => 1,
            0x2844 => 0x10000, 0x2848 => 0x10000,
        );

        /* PowerConfig (0x6c48 bytes in 0x8000 alloc) */
        let mut pwr = wire_buf(v::V26B123_POWER_CONFIG_ALLOC_SIZE);
        let pwr_args = v::V26b123PowerConfigArgs {
            config_va: 0xffff_fc20_0100_0000,
            aon_va: 0xffff_fc20_c050_0000,
            startup_word: 0xdead_beef,
            max_power_mw: 70_000,
            leakage: &leakage,
            legacy_power_overlay: &[],
        };
        ok!(v::populate_v26b123_power_config(&mut pwr, &pwr_args));
        check_words!(rd32, &pwr;
            0x0004 => 200_000, 0x009c => 1, 0x00d0 => 0x3f82_8f5c,
            0x09f0 => v::u32_to_f32_bits(70_000), 0x09fc => v::neg_1000_div_u32_f32_bits(70_000),
            0x0a14 => 70_000, 0x0ac8 => 0, 0x0acc => 70_000, 0x0ae0 => 0x5dc00,
            0x2a2c => v::u32_to_f32_bits(70_000), 0x6348 => u32::from_be_bytes(*b"g0TR"),
            0x6a7c => 0xdead_beef, 0x6ac8 => 1, 0x6ad4 => 0x4120_0000,
            0x6ad4 + 54 * 4 => 0x3f80_0000,
        );
        check_words!(rd64, &pwr; 0x3b98 => 0xffff_fc20_0100_0080, 0x6340 => 0xffff_fc20_c050_0000);
    }

    #[test]
    fn test_v26b123_power_state_region_c_aon_main_root_initbm() {
        /* PowerState with all 6 T6040 overrides */
        let mut ps = wire_buf(v::V26B123_POWER_STATE_ALLOC_SIZE);
        ok!(v::populate_v26b123_power_state(
            &mut ps,
            70_000,
            &v::T6040_POWER_STATE_OVERRIDES,
        ));
        check_words!(rd32, &ps;
            0x010 => 31, 0x014 => 0x3d25_bea1, 0x018 => 0x3f4f_2e49, 0x0d8 => 0x4214_0000,
            0x0dc => 0x414e_eeee, 0x12c => 70_000, 0x130 => 0x3ecf_2e49, 0x134 => 0x3e3b_d7b3,
            0x640 => 900,
        );

        /* RegionC with +4 shift after +0x38 */
        let mut rc = wire_buf(v::V26B123_REGION_C_SIZE);
        ok!(v::populate_v26b123_region_c(&mut rc, &v::T6040_REGION_C, 70_000));
        check_words!(rd32, &rc;
            0x0024 => 0xbb8, 0x0030 => 1, 0x0038 => 1, 0x0040 => 0x78, 0x0088 => 70_000,
            0x07c8 => 1500, 0x09dc => 50, 0x09e4 => 1, 0x09e8 => 0x0102_0200,
            0x0e0c => 250, 0x0e21 => 1, 0x0e3d => 3, 0x0e41 => 1,
        );
        assert_eq!(*ok!(rc.get(0x006e)), 1);

        /* AON table */
        let mut aon = [0u8; v::V26B123_AON_TABLE_SIZE];
        ok!(v::populate_v26b123_aon_table(&mut aon, &v::T6040_AON_SENSORS));
        check_words!(rd32, &aon;
            0 => u32::from_be_bytes(*b"g0TR"), 4 => 0x006b_0001, 8 => 0x0000_1401,
            24 => u32::from_be_bytes(*b"r0TR"), 28 => 0x00c1_0001, 36 => 0,
        );

        /* MainConfig */
        let mut mc = wire_buf(v::MAIN_CONFIG_SIZE);
        let bva = 0xffff_fc20_0050_0000u64;
        let pva = 0xffff_fc20_0100_0000u64;
        let mc_args = v::V26b123MainConfigArgs {
            hw_data_va: 0xffff_fc20_0091_0000,
            main_config_va: bva + v::MAIN_CONFIG_OFF as u64,
            state_grid_va: pva,
            status_a_va: pva + v::STATUS_A_OFF as u64,
            work_rings_va: bva + v::WORK_RINGS_OFF as u64,
            view_va: [1, 2, 3, 4, 5],
            firmware_area_va: [0xffff_fc20_0041_0000; 2],
            zero_page_va: 0xffff_fc20_0054_0000,
            pb_descriptors_low_va: 0x70_0183_8000,
            pb_descriptors_va: 0xffff_fc20_0060_0000,
            page_pool_descriptors_low_va: 0x70_0184_0000,
            page_pool_descriptors_va: 0xffff_fc20_0060_4000,
            power_config_va: 0xffff_fc20_0092_0000,
        };
        ok!(v::populate_v26b123_main_config(&mut mc, &mc_args));
        check_words!(rd64, &mc;
            0x000 => 0xffff_fc20_0091_0000, 0x1a0 + 0x18 => bva + v::DEVCTL_RING_OFF as u64,
            0x471 => 0, 0x481 => 0xffff_fc20_0092_0000,
        );
        check_words!(rd32, &mc; 0x300 => 4, 0x32c => 0, 0x344 => 0, 0x3e0 => 0xff);

        /* MergedRoot */
        let mut root = [0u8; v::V26B123_MERGED_ROOT_SIZE];
        let root_args = v::V26b123MergedRootArgs {
            region_a_va: 0xffff_fc20_0010_0000,
            main_config_va: bva + v::MAIN_CONFIG_OFF as u64,
            region_c_va: 0xffff_fc20_0020_0000,
            status_a_va: pva + v::STATUS_A_OFF as u64,
            status_b_va: pva + v::STATUS_B_OFF as u64,
            power_state_va: 0xffff_fc20_0017_0000,
            config_va: pva + v::CONFIG_OFF as u64,
            uat_ias: 42,
            uat_oas: 42,
        };
        ok!(v::populate_v26b123_merged_root(&mut root, &root_args));
        check_words!(rd64, &root;
            0x00 => v::ROOT_VER_V26B123_HAL200, 0xa8 => pva + v::STATUS_A_OFF as u64,
            0xb0 => pva + v::STATUS_B_OFF as u64, 0xb8 => 0xffff_fc20_0017_0000,
            0xc0 => pva + v::CONFIG_OFF as u64,
        );
        check_words!(rd32, &root; 0x28 => 0, 0x2c => 1);

        /* InitBufferManager (tag = 5, 0x18 bytes) */
        let mut bm = [0u8; v::SKSM_INIT_BUFFER_MANAGER_SIZE];
        ok!(v::encode_sksm_init_buffer_manager(
            &mut bm,
            7,
            3,
            0xffff_fc20_0123_4000,
            0x400
        ));
        check_words!(rd32, &bm; 0x00 => 5, 0x04 => 7, 0x08 => 3, 0x14 => 0x400);
        assert_eq!(rd64(&bm, 0x0c), 0xffff_fc20_0123_4000);
    }

    #[test]
    fn test_t6040_v26b123_protocol_and_layout() {
        /* ChipSpec & ABI profile */
        let spec = ok!(chip::lookup_by_id(0x6040));
        assert!(spec.is_sksm_v26b123());
        assert!(spec.has_sksm_gtp_slices());
        assert!(!spec.is_m5_family());
        assert!(!spec.is_classic());
        assert!(spec.has_flag(chip::CHIP_F_CLEAN_TABLES));
        assert!(spec.has_flag(chip::CHIP_F_PAGE_TLBI));
        assert!(spec.has_flag(chip::CHIP_F_NATIVE_GPU_PERMS));
        assert_eq!(spec.max_tile_buffer_bytes, 32768);
        assert_eq!(spec.max_mesh_workgroups, 256);
        let prof = abi::select_profile(spec, core::ptr::null_mut());
        assert_eq!(
            abi::root_version_word(spec, prof),
            abi::ROOT_VER_SKSM_26B123
        );

        /* Native GPU PTE translation: AP_GPU (2<<6) -> AP_FW_GPU (0<<6), PXN=read, UXN=write. */
        let rw = uat::to_native_gpu_pte(uat::PTE_GPU_SHARED_RW);
        let ro = uat::to_native_gpu_pte(uat::PTE_GPU_SHARED_RO);
        assert_eq!(rw & (3u64 << 6), 0);
        assert_eq!(ro & (3u64 << 6), 0);
        assert_ne!(rw & (1u64 << 53), 0);
        assert_ne!(rw & (1u64 << 54), 0);
        assert_ne!(ro & (1u64 << 53), 0);
        assert_eq!(ro & (1u64 << 54), 0);
        assert_eq!(
            uat::to_native_gpu_pte(uat::PTE_FW_SHARED_RW),
            uat::PTE_FW_SHARED_RW
        );

        /* V25G83/26B123 PointerBlock layout (producer @ +0x50, no recovery slot) */
        assert_eq!(cmd::sksm_pointer_prod_off(true), 0x50);
        assert_eq!(cmd::sksm_pointer_prod_off(false), 0x40);
        let mut pb = [0xffu8; 0x80];
        cmd::encode_sksm_pointer_block_v25g83(&mut pb);
        check_words!(rd32, &pb; 0x40 => 0, 0x50 => 0, 0x60 => cmd::SKSM_ITEM_RING_ENTRIES);

        /* Compute & Render layouts for 2-cluster T6040 (GTP enabled, zero VA overlap) */
        assert_ne!((uat::PTE_GPU_FW_SHARED_RW | uat::PTE_NG) & uat::PTE_NG, 0);
        let clay = queue::SksmComputeLayout::new_for(false, true, 32);
        let (op_va, op_sz) = clay.range(queue::CompObj::Operand);
        let (cpool_va, _) = clay.range(queue::CompObj::Pool);
        assert_eq!(op_sz, 0x44000);
        assert!(op_va + op_sz <= cpool_va);

        let rlay = queue::SksmRenderLayout::new_for(cmd::PbLayout::new(false, 24 << 30), true, 0);
        let (trec_va, trec_sz) = rlay.range(queue::RendObj::TargetRec);
        let (tpc_va, tpc_sz) = rlay.range(queue::RendObj::Tpc);
        let (tvb_va, tvb_sz) = rlay.range(queue::RendObj::Tvb);
        assert_eq!(tpc_sz, 0x00a4_0000);
        assert!(trec_va + trec_sz <= tpc_va);
        assert!(tpc_va + tpc_sz <= tvb_va);
        assert!(
            tvb_va + tvb_sz
                <= queue::SKSM_RENDER_COMPACT_BASE + queue::sksm_render_compact_slice(false, false)
        );

        /* V25F84 compute descriptor & kick entry encoding */
        let mut cdesc = ok!(KVec::from_elem(0u8, 0x1000, GFP_KERNEL));
        let cargs = cmd::SksmComputeArgs {
            preempt_gva: 0x70_0418_0000,
            operand_gva: 0x70_041a_0000,
            usage_gva: 0x70_0419_0000,
            usage_fw_va: 0xffff_fc20_2100_0000,
            cdm_base_va: 0x10_1000_0000,
            cdm_end_va: 0x10_1000_1000,
            sampler_heap_va: 0x10_1000_2000,
            sampler_count: 1,
            usc_exec_base: 0x10_0000_0000,
            work_state_va: 0xffff_fc20_2200_4000,
            work_state_word: 1,
            free_list_slot: 33,
            free_list_control_va: 0xffff_fc20_2400_0000,
            stamp_va: 0xffff_fc20_1000_0300,
            aux_stamp_va: 0xffff_fc20_1000_0308,
            status_va: [0xffff_fc20_2000_0000, 0xffff_fc20_2000_4000],
            ts_start_va: 0xffff_fc20_2300_1000,
            ts_end_va: 0xffff_fc20_2300_1008,
            context_id: 5,
            ..compute_args()
        };
        cmd::encode_sksm_compute_v25f84(&mut cdesc, &cargs);
        check_words!(rd16, &cdesc; 0x018 => 34, 0x01a => 35, 0x01c => 35, 0x01e => 36);
        check_words!(rd32, &cdesc;
            0x748 => ((36 * 12) << 16) | 36, 0x0fba => 0x6c00_0001, 0x0fbe => 6,
        );
        assert_eq!(cdesc[0x0fc5], 0x5f);
        assert_eq!(cdesc[0x0fc6], 4);

        let mut ke = [0u8; 0x200];
        cmd::encode_sksm_kick_entry_v25f84(
            &mut ke,
            32,
            2,
            1,
            0,
            &[],
            0xffff_fc20_3000_0000,
            0x70_0404_0000,
            0xffff_fc20_3100_0000,
            0,
            5,
            false,
        );
        assert_eq!(rd64(&ke, 0x150) >> 43, 34);

        /* V25G83 render descriptor encoding (83 TA regs + 91 FS regs) */
        let mut ta_desc = ok!(KVec::from_elem(0u8, 0x1000, GFP_KERNEL));
        let mut fs_desc = ok!(KVec::from_elem(0u8, 0x3000, GFP_KERNEL));
        let rpkt = uapi::drm_aurora_pkt_render {
            width_px: 1920,
            height_px: 1080,
            layers: 1,
            samples: 1,
            utile_width_px: 32,
            utile_height_px: 32,
            sample_size_bytes: 16,
            ..Default::default()
        };
        let tpc_geom = target::TpcGeometry::default_for(true);
        let gtp_va = tpc_geom.gtp_va(0x10_02c0_0000, true);
        let rargs = cmd::SksmRenderArgs {
            usc_exec_base: 0x10_0000_0000,
            context_id: 5,
            ta_desc_low_va: 0x70_6008_0000,
            fs_desc_low_va: 0x70_6008_4000,
            ta_stamp_va: 0xffff_fc20_4000_0300,
            ta_aux_stamp_va: 0xffff_fc20_4000_0308,
            fs_stamp_va: 0xffff_fc20_4001_0300,
            fs_aux_stamp_va: 0xffff_fc20_4001_0308,
            ta_kick_ts: 1,
            fs_kick_ts: 1,
            pass_seq: 1,
            pb_va: 0xffff_fc20_4100_0000,
            scene_va: 0xffff_fc20_4103_8000,
            scene_end_va: 0xffff_fc20_4103_9c00,
            pm_scratch: 0x10_0204_0000,
            pm_metric: 0x10_0202_0000,
            fl_ctrl_va: 0xffff_fc20_4200_0000,
            kick_record_va: 0xffff_fc20_4300_4000,
            tilemap_va: 0x10_0280_0000,
            heapmeta_va: 0x10_0280_0400,
            layermeta_va: 0x10_0280_0200,
            tpc_va: 0x10_02c0_0000,
            tpc_size: 0x20000,
            gtp_va,
            ta_usage_fw_va: 0xffff_fc20_4400_4000,
            fs_status_fw_va: 0xffff_fc20_4400_8000,
            fs_usage_fw_va: 0xffff_fc20_4400_8000,
            timestamp_va: 0xffff_fc20_4500_1000,
            sgx_2104: 0x100,
            sgx_210c: 0x200,
            num_clusters: 2,
            fragment_busy: true,
            ta_notify: false,
            work_state_word: 1,
            ta_ids: 1,
            fs_ids: 2,
            ..render_args(&rpkt)
        };
        let (ta_rce, fs_rce) = cmd::encode_sksm_render_v25g83(&mut ta_desc, &mut fs_desc, &rargs);
        assert_eq!(ta_rce[0], Some((0x060, 81)));
        assert_eq!(fs_rce[0], Some((0x0a0, 87)));
        assert_eq!(rd32(&ta_desc, 0x060 + 0x708), ((83 * 12) << 16) | 83);
        assert_eq!(rd32(&fs_desc, 0x0a0 + 0x708), ((91 * 12) << 16) | 91);
        assert_eq!(rd32(&ta_desc, 0x0892), 0);
        assert_eq!(ta_desc[0x0932], 79);
        assert_eq!(fs_desc[0x21cc], 84);
    }

    #[test]
    fn test_review10_hardening_helpers() {
        use core::sync::atomic::AtomicU32;

        /* Non-zero ID allocator skips 0 on wrap-around. */
        let ctr = AtomicU32::new(u32::MAX);
        assert_eq!(file::alloc_nonzero_id(&ctr), u32::MAX);
        assert_eq!(file::alloc_nonzero_id(&ctr), 1);
        assert_eq!(file::alloc_nonzero_id(&ctr), 2);

        /* RTKit shmem alignment rejects zero, overflow, and oversized firmware requests. */
        assert_eq!(fw::rtkit_shmem_aligned_size(0), None);
        assert_eq!(fw::rtkit_shmem_aligned_size(1), Some(chip::PAGE_SIZE));
        assert_eq!(
            fw::rtkit_shmem_aligned_size(chip::PAGE_SIZE),
            Some(chip::PAGE_SIZE)
        );
        assert_eq!(fw::rtkit_shmem_aligned_size(usize::MAX), None);
        assert_eq!(fw::rtkit_shmem_aligned_size((64 << 20) + 1), None);
        assert_eq!(fw::rtkit_shmem_aligned_size(64 << 20), Some(64 << 20));

        /* VM object quota is bounded and kept for process fair-share admission. */
        let spec = ok!(chip::lookup_by_id(0x8132));
        let quota = ok!(file::FileQuota::new(spec));
        assert!(file::QuotaKind::VmObject.kept());
        assert!(quota.pool(file::QuotaKind::VmObject) > 0);
        let claim = ok!(quota.claim(file::QuotaKind::VmObject));
        assert_eq!(quota.held(file::QuotaKind::VmObject), 1);
        drop(claim);
        assert_eq!(quota.held(file::QuotaKind::VmObject), 0);
    }

    #[test]
    fn test_g16g_zls_depth_only_admission() {
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rsz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let decode = |r: &uapi::drm_aurora_pkt_render, lim: &ring::RenderLimits| {
            let mut buf = [0u8; 512];
            let hdr = uapi::drm_aurora_pkt_hdr {
                type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16,
                flags: 0,
                size_bytes: (hsz + rsz) as u32,
            };
            let off = put_pod(&mut buf, 0, &hdr);
            put_pod(&mut buf, off, r);
            ring::decode_packet(buf.get(..hsz + rsz).ok_or(EFAULT)?, lim, None).map(|_| ())
        };

        /* Only Classic G16G advertises and admits depth-only ZLS control bit 0. */
        let zls_bit = u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_ZLS_DEPTH_ONLY);
        let prior_bits =
            u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_KICK_NO_QUERY_ACCESS)
                | u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_EXACT_COMPUTE_PRIOR)
                | u64::from(
                    uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_QUEUE_PROGRESS_TIMELINE,
                )
                | u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_PLACEMENT);
        assert_eq!(zls_bit, 1u64 << 21);
        assert_eq!(zls_bit & prior_bits, 0);
        for spec in &chip::CHIPS {
            let want = spec.is_classic() && spec.gpu_gen == 16 && spec.gpu_variant == 'G' as u32;
            assert_eq!(spec.supports_zls_depth_only(), want);
            assert_eq!(ring::RenderLimits::of(spec).zls_depth_only, want);
        }

        let g16g = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8132)));
        let g15s = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x6030)));

        let depth_only = uapi::drm_aurora_pkt_render {
            width_px: 64,
            height_px: 64,
            layers: 1,
            samples: 1,
            sample_size_bytes: 0,
            utile_width_px: 32,
            utile_height_px: 32,
            vdm_ctrl_stream_base: 0x10_1000_0000,
            isp_scissor_base: 0x10_1000_1000,
            depth_base: 0x10_2000_0000,
            stencil_base: 0,
            zls_ctrl: 1 | (1 << 19),
            ..Default::default()
        };
        /* Depth store, depth load, and depth load+store all admitted on G16G. */
        assert!(decode(&depth_only, &g16g).is_ok());
        assert!(decode(
            &uapi::drm_aurora_pkt_render {
                zls_ctrl: 1 | (1 << 15),
                ..depth_only
            },
            &g16g
        )
        .is_ok());
        assert!(decode(
            &uapi::drm_aurora_pkt_render {
                zls_ctrl: 1 | (1 << 15) | (1 << 19),
                ..depth_only
            },
            &g16g
        )
        .is_ok());

        /* G15S refuses bit 0 even with identical depth-only packet properties. */
        assert_eq!(decode(&depth_only, &g15s).err(), Some(EINVAL));

        /* Every depth-only precondition violation is refused with EINVAL on G16G. */
        let bad: [&dyn Fn(&mut uapi::drm_aurora_pkt_render); 6] = [
            &|r| r.samples = 2,
            &|r| r.sample_size_bytes = 4,
            &|r| r.depth_base = 0,
            &|r| r.stencil_base = 0x10_3000_0000,
            &|r| r.zls_ctrl = 1,
            &|r| r.zls_ctrl = 1 | (1 << 19) | (1 << 20),
        ];
        for edit in bad {
            let mut pkt = depth_only;
            edit(&mut pkt);
            assert_eq!(decode(&pkt, &g16g).err(), Some(EINVAL));
        }
    }

    #[test]
    fn test_j700_26b123_profile_initdata_pools_and_commands() {
        let rd32 = |b: &[u8], off: usize| -> u32 {
            u32::from_le_bytes(ok!((*ok!(b.get(off..off + 4))).try_into()))
        };
        let rd64 = |b: &[u8], off: usize| -> u64 {
            u64::from_le_bytes(ok!((*ok!(b.get(off..off + 8))).try_into()))
        };

        /* 1. Firmware-version selection: 26.6.2 / < 27.2 keeps HAL200; >= 27.2 picks Common 26B123. */
        let hal200 = ok!(chip::lookup_by_id(0x8140));
        assert!(!hal200.is_m5_family() && !hal200.is_g17p_silicon() && !hal200.is_common26_graph());
        assert!(core::ptr::eq(
            chip::select_sksm_for_fw(hal200, [0, 0, 0]),
            hal200
        ));
        assert!(core::ptr::eq(
            chip::select_sksm_for_fw(hal200, [26, 6, 2]),
            hal200
        ));
        assert!(core::ptr::eq(
            chip::select_sksm_for_fw(hal200, [27, 1, 9]),
            hal200
        ));
        let j700 = chip::select_sksm_for_fw(hal200, [27, 2, 0]);
        assert!(j700.is_m5_family() && j700.is_g17p_silicon() && j700.is_common26_graph());
        assert_eq!(j700.max_tile_buffer_bytes, 49152);
        assert!(j700.has_flag(chip::CHIP_F_FABRIC_BRIDGE));
        assert!(!j700.has_flag(chip::CHIP_F_M5_FW_PREP));
        let limits = ring::RenderLimits::of(j700);
        assert!(!limits.samples8);
        assert_eq!(limits.max_tile_buffer, 49152);
        let prof = abi::select_profile(j700, core::ptr::null_mut());
        assert_eq!(prof.abi_id, abi::PROFILE_HAL300_27_2.abi_id);
        assert_eq!(abi::root_version_word(j700, prof), abi::ROOT_VER_SKSM_26B123);
        assert!(sleep::supported(j700) && sleep::live_clients_supported(j700));

        /* 2. Loader OPP rows: J700 DT has 16 rows, picked at J700_LOADER_ROWS with 765 mV SRAM floor. */
        let board = ok!(j700.m5);
        assert!(
            board.loader_required
                && board.j813_forms
                && board.g17p_regs
                && board.common26_graph
        );
        let table = ok!(board.perf_states);
        let pick = ok!(board.loader_rows);
        assert_eq!(pick.len(), 11);
        let mut hz = [0u64; 16];
        let mut core = [[0u32; chip::M5_PERF_TABLES]; 16];
        let sram = [[0u32; chip::M5_PERF_TABLES]; 16];
        let cells = [1u32; 16];
        let sram_cells = [0u32; 16];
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
        for (state, &src) in pick.iter().enumerate() {
            hz[src] = u64::from(table[state].0) * 1_000_000;
            /* Shift active states by +5 mV to verify per-part loader voltage adoption + 765 mV floor. */
            let delta = if state > 0 { 5 } else { 0 };
            core[src][0] = (table[state].1[0] + delta) * 1000;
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
        assert_eq!(rows.loader, Ok(13));
        assert_eq!(rows.states[0].1[0], 125);
        assert_eq!(rows.states[0].2[0], 765);
        assert_eq!(rows.states[1].1[0], 610);
        assert_eq!(rows.states[1].2[0], 765);
        assert_eq!(rows.states[6].1[0], 805);
        assert_eq!(rows.states[6].2[0], 805);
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

        /* 3. Compact render layout (54 MiB slices, Metrics mapped in kernel-lower VM) & target arena. */
        let rlay = queue::SksmRenderLayout::new_for_compact(
            cmd::PbLayout::new(true, 8 << 30),
            true,
            true,
            0,
        );
        assert_eq!(rlay.range(queue::RendObj::Metrics), (0x10_0203_0000, 0x4000));
        assert!(rlay
            .lower_ranges()
            .contains(&rlay.range(queue::RendObj::Metrics)));
        assert_eq!(
            (
                target::target_arena_start(true, true),
                target::target_arena_end(true, true)
            ),
            (0x10_6e00_0000, 0x10_8000_0000)
        );

        /* 4. J813 0x40-byte run-list pools and 24-byte G17P page-pool descriptor (word 3 preserved). */
        let play = queue::SksmPoolLayout::m5_with_blocks(board, false, 0x84_0000_0000, 8);
        assert_eq!(play.blk_bytes, 0x10_0000);
        let mut tbl: KVVec<u8> = ok!(KVVec::with_capacity(play.table_bytes, GFP_KERNEL));
        ok!(tbl.resize(play.table_bytes, 0, GFP_KERNEL));
        play.encode_tables(&mut tbl);
        let run_base = (board.dir_entries() as usize) * 8;
        let first_blk = 0x84_0000_0000u64 + play.table_bytes as u64;
        assert_eq!(
            rd64(&tbl, run_base),
            first_blk | ((0x10_0000u64 >> 12) << 52)
        );
        assert_eq!(
            rd64(&tbl, run_base + 0x40),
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

        /* 5. Common 26B123 InitData graph layout (all large buffers on heap). */
        let mut root: KVec<u8> = KVec::new();
        let mut region_a: KVec<u8> = KVec::new();
        let mut bundle: KVec<u8> = KVec::new();
        let mut priv_cluster: KVec<u8> = KVec::new();
        let mut policy: KVec<u8> = KVec::new();
        let mut qos: KVec<u8> = KVec::new();
        let mut zero_page: KVec<u8> = KVec::new();
        let mut log_buf: KVec<u8> = KVec::new();
        let mut fwctl: KVec<u8> = KVec::new();
        let mut pb_desc: KVec<u8> = KVec::new();
        let mut pp_desc: KVec<u8> = KVec::new();
        let mut comp_ring0: KVec<u8> = KVec::new();
        let mut comp_ring1: KVec<u8> = KVec::new();
        ok!(root.resize(0xc000, 0, GFP_KERNEL));
        ok!(region_a.resize(0x4000, 0, GFP_KERNEL));
        ok!(bundle.resize(0x30000, 0, GFP_KERNEL));
        ok!(priv_cluster.resize(0x180000, 0, GFP_KERNEL));
        ok!(policy.resize(0x4000, 0, GFP_KERNEL));
        ok!(qos.resize(0x4000, 0, GFP_KERNEL));
        ok!(zero_page.resize(0x4000, 0, GFP_KERNEL));
        ok!(log_buf.resize(0x4000, 0, GFP_KERNEL));
        ok!(fwctl.resize(0x4000, 0, GFP_KERNEL));
        ok!(pb_desc.resize(0x4000, 0, GFP_KERNEL));
        ok!(pp_desc.resize(0x4000, 0, GFP_KERNEL));
        ok!(comp_ring0.resize(0xa0000, 0, GFP_KERNEL));
        ok!(comp_ring1.resize(0x4000, 0, GFP_KERNEL));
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
        let mut opp = chip::OppTable {
            count: 10,
            lanes: 1,
            freq_mhz: [0; chip::MAX_OPPS],
            main_aux_freq_mhz: [0; chip::MAX_OPPS],
            volt_mv: [0; chip::MAX_OPPS],
            sram_mv: [0; chip::MAX_OPPS],
            volt1_mv: [0; chip::MAX_OPPS],
            sram1_mv: [0; chip::MAX_OPPS],
            aux_count: 0,
            aux_lanes: 0,
            aux_sram_floor_mv: 0,
            aux_freq_mhz: [0; 16],
            aux_volt0_mv: [0; 16],
            aux_volt1_mv: [0; 16],
            m5_rows: Some(rows),
            t6040_cal: None,
        };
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

        /* 6. Compute descriptor & kick entry for G17P 26B123. */
        let mut cd: KVec<u8> = KVec::new();
        ok!(cd.resize(0x1000, 0, GFP_KERNEL));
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
            channel_index: 0,
            g17d: false,
            j813_forms: true,
            g17p_regs: true,
            common26_tail: true,
            ray: rt::ComputeRay::default(),
        };
        cmd::encode_sksm_compute_m5(&mut cd, &cargs);
        assert_eq!(rd32(&cd, 0x748), 36);
        assert_eq!(rd64(&cd, 0xfb2), cargs.free_list_control_va);
        assert_eq!(rd64(&cd, 0xfb2 + 0x21), 0x0400_0000_0000_0002);
        let mut ke = [0u8; 0x200];
        cmd::encode_sksm_kick_entry(
            &mut ke,
            32,
            2,
            1,
            0,
            true,
            &[],
            0xffff_fc20_0010_0000,
            0x70_0404_0000,
            0xffff_fc20_0020_0000,
            32,
            6,
            true,
            false,
            true,
            true,
            false,
            false,
        );
        assert_eq!(rd64(&ke, 0x130), 1 << 6);
        assert_eq!(rd64(&ke, 0x138), 0);
        assert_eq!(rd64(&ke, 0x150) >> 43, 34);
        assert_eq!(rd64(&ke, 0x180), 1);

        /* 7. Render descriptors + TemplateSlot round-trip for G17P 26B123. */
        let mut ta: KVBox<[u8; template::TA_BYTES]> =
            ok!(KVBox::new([0u8; template::TA_BYTES], GFP_KERNEL));
        let mut fs: KVBox<[u8; template::FRAGMENT_BYTES]> =
            ok!(KVBox::new([0u8; template::FRAGMENT_BYTES], GFP_KERNEL));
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
            j813_forms: true,
            g17p_regs: true,
            common26_tail: true,
            mesh_class: resources::MESH_CLASS_NONE,
            mesh_storage: 0,
            ray: [rt::StageRay::default(); 2],
        };
        let mut tpl = ok!(template::TemplateSlot::new_for(true));
        let ((ta_rce, fs_rce), p0) = template::encode(&mut ta, &mut fs, 0, &rargs, &mut tpl);
        assert!(ta_rce[0].is_some() && fs_rce[0].is_some());
        assert_eq!(p0, template::Path::Full);
        assert_eq!(rd64(&ta[..], 0x934), rargs.fl_ctrl_va);
        assert_eq!(rd64(&fs[..], 0x21ce), rargs.fl_ctrl_va);
        rargs.ordinal = 1;
        rargs.stamp_val = 0x200;
        let ((_, _), p1) = template::encode(&mut ta, &mut fs, 0, &rargs, &mut tpl);
        assert_eq!(p1, template::Path::Verified);
        rargs.ordinal = 2;
        rargs.stamp_val = 0x300;
        let ((_, _), p2) = template::encode(&mut ta, &mut fs, 0, &rargs, &mut tpl);
        assert_eq!(p2, template::Path::Patched);
    }
}
