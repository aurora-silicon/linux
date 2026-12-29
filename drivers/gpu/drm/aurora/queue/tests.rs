// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests for queue scheduling, syncobj handling, TVB shrink, and scratch buffers.

#[kernel::macros::kunit_tests(aurora_render_overlap)]
mod render_overlap_tests {
    use super::super::*;
    #[test]
    fn test_hal200_replay_order() {
        let mut cmds = [2, 4, 5];
        let mut saved = [12, 14, 15];
        let mut tail = [0, 1, 3, 6];
        let mut pending = [10, 11, 13, 16];
        merge_render_replays(&mut cmds, &mut saved, &mut tail[1..], &mut pending[1..], |c| *c);
        assert_eq!(cmds, [1, 2, 3]);
        assert_eq!(saved, [11, 12, 13]);
        assert_eq!(tail, [0, 4, 5, 6]);
        assert_eq!(pending, [10, 14, 15, 16]);
        assert!(render_engine(0) != render_engine(1));
        assert!(paired_waits_fit(2, 0, false));
        assert!(!paired_waits_fit(2, 0, true));
        assert!(paired_waits_fit(1, 1, false));
        assert!(!paired_waits_fit(1, 1, true));
        assert_eq!(render_engine(1), RETAINED_SIBLING);
    }
    #[test]
    fn test_hal200_review_fixes() {
        // 1. render_prefix_target keeps full wait when prior >= rseq, and takes max of stages.
        let mut a = DecodedCmd::zeroed();
        a.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        a.rseq = 1;
        a.attachments.count = 1;
        a.attachments.ranges[0] = (0x1000, 0x2000);
        let mut b = DecodedCmd::zeroed();
        b.pkt_type = a.pkt_type;
        b.rseq = 2;
        b.attachments.count = 1;
        b.attachments.ranges[0] = (0x4000, 0x5000);
        assert_eq!(render_prefix_target(&b), 0);
        b.render.ta_prior_render = 2;
        assert_eq!(render_prefix_target(&b), 1);
        assert!(!renders_independent(&[a.clone(), b.clone()], 0, 1));
        b.render.ta_prior_render = 5;
        assert_eq!(render_prefix_target(&b), 1);
        assert!(!renders_independent(&[a.clone(), b.clone()], 0, 1));
        let mut c = b.clone();
        c.rseq = 3;
        c.render.ta_prior_render = 5;
        c.render.frag_prior_render = 2;
        assert_eq!(render_prefix_target(&c), 2);
        c.render.ta_prior_render = 0;
        assert_eq!(render_prefix_target(&c), 1);
        let mut first = a.clone();
        first.render.ta_prior_render = 1;
        assert_eq!(render_prefix_target(&first), 0);

        // 2. RenderLog::clear_pair drops reclaimed sibling entries and through() orders by seq.
        let mut log = RenderLog::new().unwrap();
        log.note(RenderMark { seq: 1, kick: 500, stamp: 1, pair: 1, initbm: false });
        log.note(RenderMark { seq: 2, kick: 100, stamp: 2, pair: 0, initbm: false });
        log.clear_pair(1);
        assert_eq!(log.through(2, 1), Through::Nothing);
        assert_eq!(
            log.through(2, 0),
            Through::At(RenderMark { seq: 2, kick: 100, stamp: 2, pair: 0, initbm: false }),
        );
        log.note(RenderMark { seq: 3, kick: 900, stamp: 3, pair: 1, initbm: false });
        log.note(RenderMark { seq: 4, kick: 10, stamp: 1, pair: 1, initbm: false });
        assert_eq!(
            log.through(4, 1),
            Through::At(RenderMark { seq: 4, kick: 10, stamp: 1, pair: 1, initbm: false }),
        );

        // 3. Non-M5 backlog caps firmware waits at 1 and rejects compute with busy local render.
        assert_eq!(backlog_max_fw_waits(true, true, false, false), FW_WAITS);
        assert_eq!(backlog_max_fw_waits(false, true, false, false), 1);
        assert_eq!(backlog_max_fw_waits(false, true, true, false), 1);
        assert_eq!(backlog_max_fw_waits(false, true, true, true), 0);
    }
    #[test]
    fn test_hal200_fragment_wait() {
        let mut live = KVVec::new();
        let depth = render_depth(false, 2);
        assert!(live.resize(2 * depth, None, GFP_KERNEL).is_ok());
        let mut ranges = ring::Attachments { ranges: [(0, 0); ring::MAX_ATTACHMENTS], count: 1 };
        ranges.ranges[0] = (100, 200);
        let mut objects = crate::vm::ObjectSpans::empty();
        objects.push(17, 0, 100);
        let mut f = Footprint { ranges, whole: true, objects };
        let at = |stamp, ord, q, footprint| Some(LiveRender {
            stamp, seq: ord, ord, fs_kick: (q, stamp), footprint,
        });
        live[1] = at(1, 1, 7, f);
        f.ranges.ranges[0] = (200, 300);
        f.objects.spans[0].object = 18;
        live[depth + 1] = at(1, 2, 9, f);
        live[depth + 2] = at(2, 3, 9, f);
        let wait = |p: usize, retired, prefix, f: &Footprint| {
            hal200_fragment_wait(&live[p * depth..(p + 1) * depth], retired, prefix, f)
                .map(|(kick, _)| kick)
        };
        assert_eq!(wait(0, 0, 0, &f), None);
        assert_eq!(wait(1, 0, 2, &f), Some((9, 2)));
        f.ranges.ranges[0] = (300, 400);
        f.objects.spans[0].object = 17;
        assert_eq!(wait(0, 0, 0, &f), Some((7, 1)));
        assert_eq!(wait(1, 0, 0, &f), None);
        assert_eq!(wait(1, 0, 2, &f), Some((9, 1)));
        assert_eq!(wait(1, 1, 2, &f), None);
        f.ranges.count = 0;
        assert_eq!(wait(1, 1, 0, &f), Some((9, 2)));
        assert_eq!(wait(0, 1, 0, &f), None);
        live[depth + 2] = at(2, 3, 9, f);
        f.ranges.count = 1;
        assert_eq!(hal200_fragment_wait(&live[depth..], 0, 0, &f), Some(((9, 2), 2)));
        clear_live_render_pair(&mut live, 1, 2);
        assert_eq!(hal200_fragment_wait(&live[depth..], 0, 0, &f), None);

        // Reset clears old identities. Pair zero's replay publishes a new
        // stamp and kick before the next pair's TA resolves its waits.
        clear_live_render_pair(&mut live, 0, 2);
        assert_eq!(hal200_fragment_wait(&live[..depth], 0, 1, &f), None);
        let new_stamp = depth as u64 + 1;
        live[1] = Some(LiveRender {
            stamp: new_stamp, seq: 4, ord: 1, fs_kick: (13, 900), footprint: f,
        });
        for prefix in [0, 1] {
            assert_eq!(
                hal200_fragment_wait(&live[..depth], new_stamp - 1, prefix, &f),
                Some(((13, 900), new_stamp)),
            );
        }
        assert_eq!(hal200_fragment_wait(&live[..depth], new_stamp, 1, &f), None);
    }
    #[test]
    fn test_upper_half_render_hazard() {
        let mut live = KVVec::new();
        assert!(live.resize(64, None, GFP_KERNEL).is_ok());
        let mut ranges = ring::Attachments { ranges: [(0, 0); ring::MAX_ATTACHMENTS], count: 1 };
        ranges.ranges[0] = (0x1000, 0x2000);
        let footprint = Footprint { ranges, whole: false, objects: crate::vm::ObjectSpans::empty() };
        let kick = (7, 105);
        live[33] = Some(LiveRender { stamp: 33, seq: 33, ord: 33, fs_kick: kick, footprint });
        let lookup = |pairs, retired, pair, after| {
            find_live_render_overlap(&live, pairs, retired, &footprint, pair, after)
        };
        let pending = [32, u64::MAX];
        assert_eq!(lookup(1, pending, Some(0), 32), Some((0, kick, 33)));
        assert_eq!(lookup(1, pending, None, 32), Some((0, kick, 33)));
        assert_eq!(lookup(1, pending, Some(0), 33), None);
        assert_eq!(lookup(1, [33, u64::MAX], Some(0), 32), None);
        assert_eq!(lookup(2, [0, 32], Some(0), 32), None);
        assert_eq!(lookup(2, [0, 32], Some(1), 32), Some((1, kick, 33)));
    }
    #[test]
    fn test_park_retry_step() {
        let mut n = 0;
        /* Slots full: park under the turn, wait without it. */
        assert_eq!(park_retry_step(true, true, &mut n), ParkStep::Park);
        assert_eq!(park_retry_step(true, false, &mut n), ParkStep::Wait);
        /* Transient frees seen without the turn never fail, however many. */
        for _ in 0..16 { assert_eq!(park_retry_step(false, false, &mut n), ParkStep::Wait); }
        assert_eq!(n, 0);
        /* Under the turn: three retries, then not slot exhaustion. */
        for _ in 0..3 { assert_eq!(park_retry_step(false, true, &mut n), ParkStep::Retry); }
        assert_eq!(park_retry_step(false, true, &mut n), ParkStep::Fail);
        /* A full pool in between starts the count again. */
        n = 0;
        for _ in 0..3 { assert_eq!(park_retry_step(false, true, &mut n), ParkStep::Retry); }
        assert_eq!(park_retry_step(true, true, &mut n), ParkStep::Park);
        for _ in 0..3 { assert_eq!(park_retry_step(false, true, &mut n), ParkStep::Retry); }
    }
    #[test]
    fn test_g17p_parking_gate() {
        let mut tier3 = 0usize;
        let mut classic = 0usize;
        let mut g17p_hal200 = 0usize;
        let mut m5_family = 0usize;
        for spec in crate::chip::CHIPS.iter() {
            let is_g17p = crate::fw::Firmware::spec_is_g17p(spec);
            if spec.is_tier3() {
                assert!(!is_g17p);
                tier3 += 1;
            } else if spec.is_classic() {
                assert!(!is_g17p);
                classic += 1;
            } else if spec.is_m5_family() {
                assert!(!is_g17p);
                m5_family += 1;
            } else {
                assert!(is_g17p);
                g17p_hal200 += 1;
            }
        }
        assert!(tier3 >= 8);
        assert!(classic >= 6);
        assert!(g17p_hal200 >= 3);
        assert!(m5_family >= 7);
        assert!(crate::chip::CHIPS.iter().any(|s| {
            s.is_g17p_silicon() && !crate::fw::Firmware::spec_is_g17p(s)
        }));
        assert!(crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x6040).unwrap()));
        assert!(crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x6041).unwrap()));
        assert!(crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x8140).unwrap()));
        assert!(!crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x8103).unwrap()));
        assert!(!crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x6021).unwrap()));
        assert!(!crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x8132).unwrap()));
        assert!(!crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x6050).unwrap()));
        assert!(!crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x8142).unwrap()));
    }
    #[test]
    fn test_first_graph_outranks_second_ones() {
        /* The M5 Max waits for a second graph to come back, the M5 Pro has none. */
        let serves = |cores_id, core_id| {
            let pairs = crate::chip::select_t6050(cores_id, core_id).unwrap().render_pairs();
            [Park::Render, Park::Qid].map(|park| second_graph_serves(park, pairs))
        };
        assert_eq!(serves(0x0b04_1100, 0x0011_040a), [true, false]);
        assert_eq!(serves(0x0b03_1100, 0x0011_020a), [false, false]);
        /* While a queue waits, a busy client starts nothing on its second graph, so it runs dry.
         * It fills its first one as a queue does that never had a second. */
        let depth = render_depth(true, 2);
        let busy = [(depth, 5, true), (1, 6, true)];
        assert_eq!(render_pair(&busy[..usable_render_pairs(true, false, true)], depth, None, true), 1);
        assert_eq!(render_pair(&busy[..usable_render_pairs(true, true, true)], depth, None, true), 0);
        assert_eq!(render_pair(&busy[..usable_render_pairs(true, true, true)], depth, Some(1), true), 0);
        assert_eq!(render_pair(&busy[..usable_render_pairs(true, false, false)], depth, None, true), 0);
        assert_eq!(render_pair(&busy[..usable_render_pairs(true, false, false)], depth, Some(1), true), 0);
        assert_eq!(
            [
                usable_render_pairs(false, false, true),
                usable_render_pairs(false, true, true),
                usable_render_pairs(true, false, false),
            ],
            [1, 1, 1],
        );
        /* The idle shrink took a second graph's bulk memory, or a submit brings it back: the
         * graph stays for now. With nothing being mapped it goes back, also from a queue that
         * submits. */
        assert_eq!(
            [(false, true), (false, false), (true, true), (true, false)]
                .map(|(has_bulk, claimed)| render_sibling_pinned(has_bulk, claimed)),
            [true, false, false, false],
        );
    }
    #[test]
    fn test_tvb_defer_ignores_eagain_race() {
        assert!(!should_defer_tvb(&Ok(()), 20, 20));
        assert!(!should_defer_tvb(&Err(EAGAIN), 20, 20));
        assert!(should_defer_tvb(&Ok(()), 10, 20));
        assert!(should_defer_tvb(&Err(ENOMEM), 20, 20));
        assert!(should_defer_tvb(&Err(ENOSPC), 20, 20));
    }
    #[test]
    fn test_non_m5_render_retains_foreign_fence() {
        let mk_slot = |qid| {
            Arc::pin_init(StampSlot::new(qid, core::ptr::null_mut()), GFP_KERNEL).unwrap()
        };
        let export = |f: &Fence, qid: u32, ts: u64, render: bool| {
            fence::export_source(
                f,
                FwSource { qid, ts, render, vm: 7, gen: 1, has_host_ts: false },
            );
        };

        /*
         * Single-pair HAL200 (paired_hal200 == false, e.g. T6041 with one render pair):
         * both a local compute producer and a foreign cross-queue FwWaits producer must be
         * stored in Retained.producers and attached to rend_slot.set_producer().
         */
        let comp_slot = mk_slot(32);
        let foreign_slot = mk_slot(33);
        let rend_slot = mk_slot(1);
        let (local_comp, s_comp) = comp_slot.push(true).unwrap();
        let (foreign, _s_for) = foreign_slot.push(true).unwrap();
        export(&foreign, 33, 5, false);
        let mut fw_waits = FwWaits::new();
        assert!(fw_waits.adopt(&foreign, 7, false));
        assert!(g17p_fw_wait_representable(fw_waits.live_foreign_count(None), false));

        let (rend_f, s_rend) = rend_slot.push(false).unwrap();
        let saved = collect_non_m5_render_producers(
            &comp_slot, None, &fw_waits, &rend_slot, false, s_rend,
            Some(local_comp.clone()), None,
        );
        let retained = Retained { stamp: s_rend, cmd: DecodedCmd::zeroed(), producers: saved };
        assert_eq!(retained.producers[0].as_ref().map(|f| f.raw()), Some(local_comp.raw()));
        assert_eq!(retained.producers[1].as_ref().map(|f| f.raw()), Some(foreign.raw()));

        /* Fault on the foreign producer must cancel the render even when local compute passes. */
        assert_eq!(comp_slot.retire_hardirq(s_comp, 1), 1);
        foreign_slot.abort_all(EIO);
        assert_eq!(rend_slot.retire_hardirq(s_rend, 2), 1);
        assert_eq!(shim::fence_error(rend_f.raw()), ECANCELED.to_errno());

        /* Single-pair with no local compute producer stores the foreign fence in slot 0. */
        let foreign_slot2 = mk_slot(34);
        let (foreign2, _) = foreign_slot2.push(true).unwrap();
        export(&foreign2, 34, 6, false);
        let mut fw_waits2 = FwWaits::new();
        assert!(fw_waits2.adopt(&foreign2, 7, false));
        let (rend_f2, s_rend2) = rend_slot.push(false).unwrap();
        let saved2 = collect_non_m5_render_producers(
            &comp_slot, None, &fw_waits2, &rend_slot, false, s_rend2, None, None,
        );
        assert_eq!(saved2[0].as_ref().map(|f| f.raw()), Some(foreign2.raw()));
        assert!(saved2[1].is_none());
        foreign_slot2.abort_all(EIO);
        assert_eq!(rend_slot.retire_hardirq(s_rend2, 3), 1);
        assert_eq!(shim::fence_error(rend_f2.raw()), ECANCELED.to_errno());

        /*
         * Paired HAL200 (paired_hal200 == true) with sibling render producer in saved[1]
         * and no local compute producer places the foreign fence in saved[0], and when both
         * slots are already occupied it neither overflows nor clobbers saved[1].
         */
        let other_slot = mk_slot(3);
        let foreign_slot3 = mk_slot(35);
        let (other_f, s_other) = other_slot.push(false).unwrap();
        let (foreign3, _) = foreign_slot3.push(true).unwrap();
        export(&foreign3, 35, 7, false);
        let mut fw_waits3 = FwWaits::new();
        assert!(fw_waits3.adopt(&foreign3, 7, false));
        let (rend_f3, s_rend3) = rend_slot.push(false).unwrap();
        let saved3 = collect_non_m5_render_producers(
            &comp_slot, Some(&other_slot), &fw_waits3, &rend_slot, true, s_rend3,
            None, Some(s_other),
        );
        assert_eq!(saved3[0].as_ref().map(|f| f.raw()), Some(foreign3.raw()));
        assert_eq!(saved3[1].as_ref().map(|f| f.raw()), Some(other_f.raw()));

        let (local_comp2, _) = comp_slot.push(true).unwrap();
        let (rend_f4, s_rend4) = rend_slot.push(false).unwrap();
        let saved4 = collect_non_m5_render_producers(
            &comp_slot, Some(&other_slot), &fw_waits3, &rend_slot, true, s_rend4,
            Some(local_comp2.clone()), Some(s_other),
        );
        assert_eq!(saved4[0].as_ref().map(|f| f.raw()), Some(local_comp2.raw()));
        assert_eq!(saved4[1].as_ref().map(|f| f.raw()), Some(other_f.raw()));

        foreign_slot3.abort_all(EIO);
        assert_eq!(rend_slot.retire_hardirq(s_rend3, 4), 1);
        assert_eq!(shim::fence_error(rend_f3.raw()), ECANCELED.to_errno());
        assert_eq!(rend_slot.retire_hardirq(s_rend4, 5), 1);
        assert_eq!(shim::fence_error(rend_f4.raw()), 0);
        other_slot.abort_all(ECANCELED);
        comp_slot.abort_all(ECANCELED);
    }
}

#[kernel::macros::kunit_tests(aurora_kick_inputs)]
mod kick_input_tests {
    use super::super::*;

    const BINARY: u32 = uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_SYNCOBJ;
    const TIMELINE: u32 = uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ;
    const CUMULATIVE: u32 = uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_CUMULATIVE;

    /// Whether the KICK waits for a fence, or the error that refuses it.
    fn waits(obj: &SyncObj, sync_type: u32, timeline_value: u64) -> Result<bool> {
        let sync = uapi::drm_aurora_sync { sync_type, timeline_value, ..Default::default() };
        in_sync_fence(obj, &sync).map(|f| f.is_some())
    }

    #[test]
    fn test_in_sync_without_a_fence_is_refused() {
        let obj = SyncObj::new_kunit().unwrap();
        assert_eq!(waits(&obj, BINARY, 0), Err(EINVAL));
        assert_eq!(waits(&obj, TIMELINE, 1), Err(EINVAL));
        /* A timeline starts at 0, so that point has always been reached. */
        assert_eq!(waits(&obj, TIMELINE, 0), Ok(false));

        /* The same syncobj is accepted once it has a fence, and refused again after a reset. */
        obj.replace_fence(Some(&shim::fence_stub()));
        assert_eq!(waits(&obj, BINARY, 0), Ok(true));
        obj.replace_fence(None);
        assert_eq!(waits(&obj, BINARY, 0), Err(EINVAL));
    }

    #[test]
    fn test_in_sync_points_and_types() {
        let slot = Arc::pin_init(
            StampSlot::new_with_base(0, 0, core::ptr::null_mut()), GFP_KERNEL,
        ).unwrap();
        let (fence, stamp) = slot.push(true).unwrap();
        let obj = SyncObj::new_kunit().unwrap();
        obj.add_point(FenceChain::new().unwrap(), &fence, 5);
        /* A pending point covers the ones before it; one never submitted has nothing to wait
         * for. */
        assert_eq!(waits(&obj, TIMELINE, 5), Ok(true));
        assert_eq!(waits(&obj, TIMELINE, 3), Ok(true));
        assert_eq!(waits(&obj, TIMELINE, 6), Err(EINVAL));
        assert_eq!(waits(&obj, BINARY, 5), Err(EINVAL));
        assert_eq!(waits(&obj, CUMULATIVE, 5), Err(EINVAL));
        slot.retire_hardirq(stamp, 1);
    }
}

#[kernel::macros::kunit_tests(aurora_kick_outputs)]
mod kick_output_tests {
    use super::super::*;
    #[test]
    fn m5_usage_records_are_private() {
        let support = 0x1_0000;
        let state = support + PAGE_SIZE as u64;
        let mut end = support + SKSM_SUPPORT_STAMP_OFF as u64 + 64;
        for slot in 0..SKSM_RENDER_SLOTS_MAX {
            let (off, [ta, fs]) = m5_render_usage(support, slot);
            assert_eq!(ta, support + off as u64);
            assert!(ta >= end);
            assert_eq!(fs, ta + 64);
            end = fs + 64;
            assert!(end <= state);
            for clusters in [2, 4, 8] {
                let (t, f, _) = sksm_state_pages(true, clusters);
                let base = state + (slot * SKSM_STATE_SLOT_STRIDE) as u64;
                assert!(end <= base + t as u64 && end <= base + f as u64);
            }
        }
    }
    #[test]
    fn test_m5_render_overlap() {
        let mut cmd = DecodedCmd::zeroed();
        cmd.attachments.count = 1;
        cmd.attachments.ranges[0] = (0x4000, 0x8000);
        cmd.render.render_flags = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS;
        let fp = Footprint::of(&cmd);
        assert!(fp.is_some());
        let Some(whole) = fp else { return };
        let split = Footprint { whole: false, ..whole };
        let entry = |stamp, footprint| {
            Some(LiveRender { stamp, seq: stamp, ord: stamp, fs_kick: (7, stamp), footprint })
        };
        let live = [entry(2, whole), entry(1, split)];
        assert!(!render_covered(&cmd));
        assert_eq!(prior_fragment(&live, &whole, 1, 3, true), None);
        assert_eq!(prior_fragment(&live, &whole, 0, 3, true), Some((7, 1)));
        assert_eq!(prior_fragment(&live, &split, 0, 3, true), Some((7, 2)));
        assert_eq!(prior_fragment(&live, &whole, 1, 3, false), Some((7, 2)));
        cmd.render.frag_prior_render = 1;
        assert!(render_covered(&cmd));
        cmd.render.frag_prior_render = 0;
        cmd.render.ta_prior_render = 1;
        assert!(render_covered(&cmd));
        assert!(!promote_frag_compute_to_ta(false, 2, true));
        assert!(!promote_frag_compute_to_ta(true, 1, false));
        assert!(!promote_frag_compute_to_ta(true, 1, true));
        assert!(!promote_frag_compute_to_ta(true, 2, false));
        assert!(promote_frag_compute_to_ta(true, 2, true));
    }
    fn retry_timeline() -> Result<bool> {
        let timeline = SyncObj::new_kunit()?;
        let slot = Arc::pin_init(
            StampSlot::new_with_base(0, 0, core::ptr::null_mut()), GFP_KERNEL,
        )?;
        let (published, stamp) = slot.push(true)?;
        let mut outputs = KickOutputs::default();
        outputs.stack[0] = Some((
            timeline.clone(), uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ, 1,
            Some(FenceChain::new()?),
        ));
        outputs.len = 1;
        outputs.published = true;
        let request = uapi::drm_aurora_kick {
            prod_bytes: 32, out_sync_count: 1, ..Default::default()
        };
        let mut saved = PendingKick {
            caller: ARef::from(&**kernel::current!()), request, outputs,
            fence: Some(shim::OutFence::new().ok_or(ENOMEM)?),
        };
        if !saved.matches(&request) || timeline.fence_get().is_some() { return Ok(false); }
        let another = uapi::drm_aurora_kick { prod_bytes: 64, ..request };
        if saved.matches(&another) { return Ok(false); }
        let failed = saved.fence.take().ok_or(EINVAL)?.arm(&[published.raw()], Some(EIO));
        saved.outputs.attach(failed.clone(), None, false, false, None)?;
        let point = timeline.fence_get().ok_or(EINVAL)?.chain_find_seqno(1)?.ok_or(EINVAL)?;
        if shim::fence_is_signaled(point.raw()) { return Ok(false); }
        slot.retire_hardirq(stamp, 1);
        Ok(shim::fence_is_signaled(point.raw())
            && shim::fence_error(failed.raw()) == EIO.to_errno())
    }
    #[test]
    fn test_g17p_partial_replay_reselects_before_sleep() {
        let gate = shim::fence_stub();
        assert!(matches!(blocked_next(Some(&gate), KeepReason::Replay, true), Next::Done));
        assert!(matches!(blocked_next(Some(&gate), KeepReason::Replay, false), Next::Wait(_)));
        assert!(matches!(blocked_next(None, KeepReason::Replay, false), Next::Done));
        assert!(matches!(blocked_next(None, KeepReason::Room, false), Next::Retry));
    }
    #[test]
    fn test_partial_kick_timeline_waits_for_published_prefix_on_error() {
        assert!(matches!(retry_timeline(), Ok(true)));
    }
    #[test]
    fn test_tier3_render_waits_prior_render_only_on_ta_prior() {
        let mut cmd = DecodedCmd::zeroed();
        cmd.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        cmd.render.frag_prior_render = 1;
        assert!(!Queue::tier3_render_waits_prior_render(&cmd));
        cmd.render.ta_prior_render = 1;
        assert!(Queue::tier3_render_waits_prior_render(&cmd));
        cmd.render.ta_prior_render = 2;
        assert!(Queue::tier3_render_waits_prior_render(&cmd));
        cmd.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        assert!(!Queue::tier3_render_waits_prior_render(&cmd));
    }
    #[test]
    fn test_classic_compute_skips_sksm_pool_retire() {
        // Classic queues have no SKSM compute graph (`comp_graph()` returns `Err(ENODEV)`),
        // so back-to-back dispatches must pipeline to depth >= 2 without `KeepReason::Pool`.
        for chip_id in [0x6030u32, 0x8132] {
            let spec = crate::chip::lookup_by_id(chip_id).unwrap();
            assert!(spec.is_classic());
            let slot = Arc::pin_init(
                StampSlot::new_with_base(6, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            )
            .unwrap();
            for from_kick in [true, true, false] {
                let retire = compute_pool_retire(
                    spec,
                    || Ok(0),
                    |_| Err(ENODEV),
                    || slot.latest_pending(),
                )
                .unwrap();
                assert!(pool_keep(from_kick, retire).is_none());
                assert!(slot.push(false).is_ok());
            }
            assert!(slot.in_flight() >= 2);
            slot.abort_all(ECANCELED);
        }

        // SKSM compute queues still gate on `KeepReason::Pool` whenever `pool_covers_compute`
        // is false, and pipeline cleanly once covered.
        let sksm_spec = crate::chip::lookup_by_id(0x6040).unwrap();
        assert!(!sksm_spec.is_classic());
        let sksm_slot = Arc::pin_init(
            StampSlot::new_with_base(7, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        )
        .unwrap();
        let mut cmd = DecodedCmd::zeroed();
        cmd.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;

        // Covered pool pipelines back-to-back dispatches to depth 2.
        let mut last_fence = None;
        let mut last_stamp = 0u64;
        for _ in 0..2 {
            let retire = compute_pool_retire(
                sksm_spec,
                || Ok(64),
                |need| Ok(compute_pool_covers(false, 64, None, &cmd, need)),
                || sksm_slot.latest_pending(),
            )
            .unwrap();
            assert!(pool_keep(true, retire).is_none());
            let (f, s) = sksm_slot.push(false).unwrap();
            last_fence = Some(f);
            last_stamp = s;
        }
        assert_eq!(sksm_slot.in_flight(), 2);
        let latest = last_fence.unwrap();

        // Uncovered pool blocks kick for worker and blocks worker on the latest pending fence.
        let retire_kick = compute_pool_retire(
            sksm_spec,
            || Ok(64),
            |need| Ok(compute_pool_covers(false, 16, None, &cmd, need)),
            || sksm_slot.latest_pending(),
        )
        .unwrap();
        assert!(matches!(pool_keep(true, retire_kick), Some((None, KeepReason::Pool))));

        let retire_worker = compute_pool_retire(
            sksm_spec,
            || Ok(64),
            |need| Ok(compute_pool_covers(false, 16, None, &cmd, need)),
            || sksm_slot.latest_pending(),
        )
        .unwrap();
        assert!(matches!(
            pool_keep(false, retire_worker),
            Some((Some(f), KeepReason::Pool)) if f.raw() == latest.raw()
        ));

        // Once drained, worker proceeds to grow (`PoolWait::Grow` -> `None`).
        assert_eq!(sksm_slot.retire_hardirq(last_stamp, 0), 2);
        let retire_drained = compute_pool_retire(
            sksm_spec,
            || Ok(64),
            |need| Ok(compute_pool_covers(false, 16, None, &cmd, need)),
            || sksm_slot.latest_pending(),
        )
        .unwrap();
        assert!(pool_keep(false, retire_drained).is_none());

        // HAL400 compute resources require an installed covering HWM before pipelining.
        let hal400_spec = crate::chip::lookup_by_id(0x8152).unwrap();
        assert!(!hal400_spec.is_classic() && hal400_spec.is_hal400());
        let raw_res = uapi::drm_aurora_g18_compute_resources {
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
        let mut res_cmd = DecodedCmd::zeroed();
        res_cmd.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        res_cmd.has_resources = true;
        res_cmd.compute_plan = hal400::plan_compute_uapi(&raw_res, 12, 22).unwrap();
        let hwm = res_cmd.compute_plan.g18_hwm();
        let (f_g18, _) = sksm_slot.push(false).unwrap();

        let g18_uncovered = compute_pool_retire(
            hal400_spec,
            || Ok(hwm.blocks),
            |need| Ok(compute_pool_covers(true, hwm.blocks, None, &res_cmd, need)),
            || sksm_slot.latest_pending(),
        )
        .unwrap();
        assert!(matches!(
            pool_keep(false, g18_uncovered),
            Some((Some(f), KeepReason::Pool)) if f.raw() == f_g18.raw()
        ));

        let g18_covered = compute_pool_retire(
            hal400_spec,
            || Ok(hwm.blocks),
            |need| Ok(compute_pool_covers(true, hwm.blocks, Some(hwm), &res_cmd, need)),
            || sksm_slot.latest_pending(),
        )
        .unwrap();
        assert!(pool_keep(true, g18_covered).is_none());
        sksm_slot.abort_all(ECANCELED);
    }
    #[test]
    fn test_tier3_cross_engine_prior_gating() {
        let mut comp = DecodedCmd::zeroed();
        comp.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        assert!(!Queue::tier3_compute_waits_prior_render(&comp));
        assert!(!Queue::tier3_render_waits_prior_compute(&comp));
        comp.compute.prior_render = 1;
        assert!(Queue::tier3_compute_waits_prior_render(&comp));
        comp.compute.prior_render = 3;
        assert!(Queue::tier3_compute_waits_prior_render(&comp));

        let mut rend = DecodedCmd::zeroed();
        rend.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        assert!(!Queue::tier3_render_waits_prior_compute(&rend));
        assert!(!Queue::tier3_compute_waits_prior_render(&rend));
        rend.render.ta_prior_compute = 1;
        assert!(Queue::tier3_render_waits_prior_compute(&rend));
        rend.render.ta_prior_compute = 0;
        rend.render.frag_prior_compute = 2;
        assert!(Queue::tier3_render_waits_prior_compute(&rend));
        rend.render.ta_prior_compute = 1;
        assert!(Queue::tier3_render_waits_prior_compute(&rend));
    }
}

#[kernel::macros::kunit_tests(aurora_sksm_tvb_shrink)]
mod sksm_tvb_shrink_tests {
    use super::super::*;

    struct DropTrack<'a>(&'a AtomicU32);

    impl Drop for DropTrack<'_> {
        fn drop(&mut self) {
            self.0.fetch_add(1, Ordering::Relaxed);
        }
    }

    fn rd32(buf: &[u8], off: usize) -> u32 {
        u32::from_le_bytes([buf[off], buf[off + 1], buf[off + 2], buf[off + 3]])
    }

    fn alloc_pb(bytes: usize) -> KVVec<u8> {
        let mut buf = KVVec::new();
        assert!(buf.resize(bytes, 0, GFP_KERNEL).is_ok());
        buf
    }

    fn make_base_blocks(is_m5: bool) -> [u64; 48] {
        let stride = if is_m5 { 0x88000u64 } else { 0x28000u64 };
        let base = if is_m5 { 0x10_03c0_0000u64 } else { 0x10_02e0_0000u64 };
        core::array::from_fn(|i| base + (i as u64) * stride)
    }

    fn init_pb(buf: &mut [u8], lay: cmd::PbLayout, base_blocks: &[u64]) {
        cmd::encode_sksm_pb_graph(
            buf,
            lay,
            0xffff_fe00_0010_0000,
            0x10_0200_0000,
            0x10_0202_0000,
            0xffff_fe00_0020_0000,
            base_blocks,
            0x10_0204_0000,
            0x10_0206_0000,
            2,
        );
    }

    #[test]
    fn test_sksm_pb_shrink_hal200_and_hal300() {
        for is_m5 in [false, true] {
            let lay = cmd::PbLayout::new(is_m5, 24 << 30);
            let n = if is_m5 { cmd::M5_TVB_BLOCKS } else { cmd::G17P_TVB_BLOCKS };
            let base = make_base_blocks(is_m5);
            let base_slice = &base[..n];
            let pages_per_blk = lay.block_pages();
            let expected_pages = (n * pages_per_blk) as u32;
            let control_off = lay.control_off();
            let blocks_off = lay.blocks_off();
            let counter_off = if is_m5 { 0x200 } else { 0x28000 };
            let scene_off = if is_m5 { 0x400 } else { 0x38000 };

            let mut fresh = alloc_pb(lay.bytes());
            init_pb(&mut fresh, lay, base_slice);
            let mut pb = alloc_pb(lay.bytes());
            pb.copy_from_slice(&fresh);

            // Simulate active renders mutating counters, scene state, peak stats, and grown TVB.
            put_u32(&mut pb, counter_off, 0x1234_5678);
            put_u32(&mut pb, scene_off + 0x48, 0xdead_beef);
            if is_m5 {
                let added = (0..64usize).map(|i| 0x10_8200_0000u64 + (i as u64) * 0x88000);
                let (h, list) = pb.split_at_mut(lay.pages_off);
                let (tot, grown_pages) =
                    lay.m5_idle_heap(h, n, added, 5, |i, p| put_u32(list, i * 4, p));
                put_u32(h, control_off, tot);
                put_u32(h, control_off + 4, tot);
                put_u32(h, control_off + 8, 5);
                put_u32(h, control_off + 0x40, grown_pages);
                put_u32(h, control_off + 0x60, 0);
            } else {
                let mut ext = [0u64; 64];
                for (i, slot) in ext.iter_mut().enumerate() {
                    *slot = 0x10_4200_8000u64 + (i as u64) * 0x28000;
                }
                put_u32(&mut pb, control_off + 8, 7);
                let r = cmd::encode_sksm_pb_growth(&mut pb, n, &ext, true);
                assert!(r.is_ok());
                if let Ok(r) = r {
                    put_u32(&mut pb, control_off, r.total);
                    put_u32(&mut pb, control_off + 4, r.total);
                }
                put_u32(&mut pb, cmd::G17P_PB_MAX_PAGES_OFF, 448);
                put_u32(&mut pb, control_off + 0x60, 0);
            }

            // Invalid inputs must return EINVAL without modifying `pb`.
            let mut snap = alloc_pb(lay.bytes());
            snap.copy_from_slice(&pb);
            assert_eq!(cmd::encode_sksm_pb_shrink(&mut pb, lay, &[]), Err(EINVAL));
            assert_eq!(cmd::encode_sksm_pb_shrink(&mut pb, lay, &[0x1000]), Err(EINVAL));
            assert_eq!(cmd::encode_sksm_pb_shrink(&mut pb, lay, &[0x10_02e0_4000]), Err(EINVAL));
            assert_eq!(&pb[..], &snap[..]);

            // Shrink back to base inventory.
            assert_eq!(
                cmd::encode_sksm_pb_shrink(&mut pb, lay, base_slice),
                Ok(expected_pages),
            );
            assert_eq!(rd32(&pb, 0x34), expected_pages);
            assert_eq!(rd32(&pb, 0x3c), n as u32);
            assert_eq!(rd32(&pb, 0x40), 0);
            assert_eq!(rd32(&pb, 0x54), expected_pages - 1);
            assert_eq!(rd32(&pb, control_off), n as u32);
            assert_eq!(rd32(&pb, control_off + 4), n as u32);
            assert_eq!(rd32(&pb, control_off + 8), 0);
            assert_eq!(rd32(&pb, control_off + 0x40), 0);
            assert_eq!(rd32(&pb, control_off + 0x60), 1);

            // Base block table and page list match fresh encoding; all grown tail slots are zero.
            assert_eq!(
                &pb[blocks_off..blocks_off + lay.slots * 8],
                &fresh[blocks_off..blocks_off + lay.slots * 8],
            );
            assert_eq!(
                &pb[lay.pages_off..lay.pages_off + lay.page_bytes],
                &fresh[lay.pages_off..lay.pages_off + lay.page_bytes],
            );
            // Live counters and scenes on the open queue are preserved.
            assert_eq!(rd32(&pb, counter_off), 0x1234_5678);
            assert_eq!(rd32(&pb, scene_off + 0x48), 0xdead_beef);

            // Re-growth after shrink succeeds cleanly on both HAL200 and HAL300.
            if is_m5 {
                let added = (0..16usize).map(|i| 0x10_8200_0000u64 + (i as u64) * 0x88000);
                let (h, list) = pb.split_at_mut(lay.pages_off);
                let (tot, pages) =
                    lay.m5_idle_heap(h, n, added, 0, |i, p| put_u32(list, i * 4, p));
                assert_eq!(tot, (n + 16) as u32);
                assert_eq!(pages, ((n + 16) * pages_per_blk) as u32);
            } else {
                let ext: [u64; 16] =
                    core::array::from_fn(|i| 0x10_4200_8000u64 + (i as u64) * 0x28000);
                assert_eq!(
                    cmd::encode_sksm_pb_growth(&mut pb, n, &ext, true),
                    Ok(cmd::SksmPbGrowth {
                        total: (n + 16) as u32,
                        pages: Some(((n + 16) * pages_per_blk) as u32),
                    }),
                );
            }
        }
    }

    #[test]
    fn test_m5_heap_rebind_after_reclaim() {
        let lay = cmd::PbLayout::new(true, 24 << 30);
        let n = cmd::M5_TVB_BLOCKS;
        let base = make_base_blocks(true);
        let mut fresh = alloc_pb(lay.bytes());
        init_pb(&mut fresh, lay, &base[..n]);
        let mut pb = alloc_pb(lay.bytes());
        pb.copy_from_slice(&fresh);

        // A large render grows the idle heap by 61 blocks.
        let added = (0..61usize).map(|i| 0x10_8200_0000u64 + (i as u64) * 0x88000);
        let (h, list) = pb.split_at_mut(lay.pages_off);
        let (total, pages) = lay.m5_idle_heap(h, n, added, 0, |i, p| put_u32(list, i * 4, p));
        assert_eq!((total, pages), (77, 77 * 16));

        // The idle reclaim takes the extensions, then the close resets only the control words.
        let control = lay.control_off();
        pb[control..control + 0x80].fill(0);
        put_u32(&mut pb, control, n as u32);
        put_u32(&mut pb, control + 4, n as u32);
        put_u32(&mut pb, control + 0x60, 1);

        // The next VM must get the base heap in the header, block table, page list and control.
        assert!(rebind_m5_heap(&mut pb, lay, &base[..n]).is_ok());
        assert_eq!(rd32(&pb, 0x34), (n * 16) as u32);
        assert_eq!(rd32(&pb, 0x54), (n * 16 - 1) as u32);
        assert!(pb[..] == fresh[..]);
    }

    #[test]
    fn test_sksm_tvb_shrink_state_and_guards() {
        for is_m5 in [false, true] {
            let lay = cmd::PbLayout::new(is_m5, 24 << 30);
            let n = if is_m5 { cmd::M5_TVB_BLOCKS } else { cmd::G17P_TVB_BLOCKS };
            let base = make_base_blocks(is_m5);
            let base_slice = &base[..n];
            let expected_pages = (n * lay.block_pages()) as u32;
            let mut pb = alloc_pb(lay.bytes());
            init_pb(&mut pb, lay, base_slice);
            put_u32(&mut pb, lay.control_off(), (n + 128) as u32);
            put_u32(&mut pb, lay.control_off() + 4, (n + 128) as u32);
            put_u32(&mut pb, lay.control_off() + 0x60, 0);

            let dropped = AtomicU32::new(0);
            let mut exts = KVec::new();
            assert!(exts.push(DropTrack(&dropped), GFP_KERNEL).is_ok());
            assert!(exts.push(DropTrack(&dropped), GFP_KERNEL).is_ok());
            let mut grown = 128usize;
            let mut meta = TvbShrinkMeta {
                pb_layout: lay,
                tvb_published: true,
                pb_initialized: true,
                needs_reconfig: false,
                pb_token: 41,
            };

            // Active/undrained render graph must refuse to shrink and keep all extensions live.
            let mut before = alloc_pb(lay.bytes());
            before.copy_from_slice(&pb);
            let active = apply_tvb_shrink(
                &mut pb, &mut meta, base_slice, false, &mut exts, &mut grown, || 42,
            );
            assert!(active.is_none());
            assert_eq!(exts.len(), 2);
            assert_eq!(grown, 128);
            assert_eq!(dropped.load(Ordering::Relaxed), 0);
            assert!(meta.tvb_published);
            assert!(meta.pb_initialized);
            assert!(!meta.needs_reconfig);
            assert_eq!(meta.pb_token, 41);
            assert_eq!(&pb[..], &before[..]);

            // Once drained, shrink resets PB to base blocks, frees all exts, and marks reconfig.
            let res = apply_tvb_shrink(
                &mut pb, &mut meta, base_slice, true, &mut exts, &mut grown, || 42,
            );
            assert!(res.is_some());
            if let Some((pages, freed_blocks, freed_exts)) = res {
                assert_eq!(pages, expected_pages);
                assert_eq!(freed_blocks, 128);
                assert_eq!(freed_exts.len(), 2);
                drop(freed_exts);
            }
            assert!(exts.is_empty());
            assert_eq!(grown, 0);
            assert_eq!(dropped.load(Ordering::Relaxed), 2);
            assert!(!meta.tvb_published);
            assert!(!meta.pb_initialized);
            assert!(meta.needs_reconfig);
            assert_eq!(meta.pb_token, 42);
            assert_eq!(rd32(&pb, lay.control_off()), n as u32);
            assert_eq!(rd32(&pb, lay.control_off() + 4), n as u32);
            assert_eq!(rd32(&pb, lay.control_off() + 0x60), 1);

            // Second call with no grown extensions is a no-op.
            meta.pb_initialized = true;
            meta.needs_reconfig = false;
            assert!(
                apply_tvb_shrink(
                    &mut pb, &mut meta, base_slice, true, &mut exts, &mut grown, || 43,
                )
                .is_none()
            );
            assert!(meta.pb_initialized);
            assert!(!meta.needs_reconfig);
            assert_eq!(meta.pb_token, 42);
        }
    }

    #[test]
    fn test_sksm_tvb_shrink_idle_and_pressure_policy() {
        let idle = TvbShrinkState {
            has_grown_tvb: true,
            open: true,
            claimed: false,
            has_render_backlog: false,
            in_flight: false,
            drained: true,
            healthy: true,
            killed: false,
            channel_ack_pending: false,
            restart_pending: false,
            m5_install_pending: false,
        };
        let t0 = 100_000_000_000u64;

        // Pressure shrinks immediately regardless of elapsed idle time.
        assert_eq!(sksm_tvb_shrink_due(idle, t0, t0, true), TvbShrinkDecision::ShrinkNow);
        assert_eq!(sksm_tvb_shrink_due(idle, t0 + 1, t0, true), TvbShrinkDecision::ShrinkNow);

        // Normal idle waits until TVB_SHRINK_IDLE_NS (5 s) has elapsed.
        assert_eq!(
            sksm_tvb_shrink_due(idle, t0 + 1_000_000_000, t0, false),
            TvbShrinkDecision::Wait(TVB_SHRINK_IDLE_NS - 1_000_000_000),
        );
        assert_eq!(
            sksm_tvb_shrink_due(idle, t0 + TVB_SHRINK_IDLE_NS, t0, false),
            TvbShrinkDecision::ShrinkNow,
        );

        // Every safety guard blocks both idle expiry and immediate pressure shrink.
        let guards: [&dyn Fn(&mut TvbShrinkState); 11] = [
            &|s| s.has_grown_tvb = false,
            &|s| s.open = false,
            &|s| s.claimed = true,
            &|s| s.has_render_backlog = true,
            &|s| s.in_flight = true,
            &|s| s.drained = false,
            &|s| s.healthy = false,
            &|s| s.killed = true,
            &|s| s.channel_ack_pending = true,
            &|s| s.restart_pending = true,
            &|s| s.m5_install_pending = true,
        ];
        for g in guards {
            let mut st = idle;
            g(&mut st);
            assert_eq!(
                sksm_tvb_shrink_due(st, t0 + TVB_SHRINK_IDLE_NS * 2, t0, true),
                TvbShrinkDecision::Skip,
            );
            assert_eq!(
                sksm_tvb_shrink_due(st, t0 + TVB_SHRINK_IDLE_NS * 2, t0, false),
                TvbShrinkDecision::Skip,
            );
        }
    }
}

#[kernel::macros::kunit_tests(aurora_sksm_base_mem)]
mod sksm_base_mem_tests {
    use super::super::*;

    fn render_pkt(w: u32, h: u32, layers: u16, utile: u8) -> uapi::drm_aurora_pkt_render {
        uapi::drm_aurora_pkt_render {
            width_px: w,
            height_px: h,
            layers,
            samples: 1,
            utile_width_px: utile,
            utile_height_px: utile,
            sample_size_bytes: 16,
            ..Default::default()
        }
    }

    #[test]
    fn test_sksm_trimmed_base_footprint_hal200_and_hal300() {
        // HAL200 (J700 MacBook Neo): 32 base TVB blocks (4 MiB), 64 KiB target records (2 MiB),
        // 512 KiB default TPC.
        let g17p_pb = cmd::PbLayout::new(false, 8 << 30);
        let g17p_r = SksmRenderLayout::new(g17p_pb, 0);
        assert_eq!(g17p_r.tvb_geometry(), (32, 0x20000, 0x28000));
        assert_eq!(g17p_r.tvb_bytes(), 4 << 20);
        assert_eq!(g17p_r.target_bytes(), 512 << 10);
        assert_eq!(g17p_r.range(RendObj::TargetRec).1, 32 * 0x1_0000);
        assert_eq!(g17p_r.pinned_bytes(), 56_992 * 1024);

        // HAL300 (M5 / M5 Pro / M5 Max / J700 27.2): 16 base TVB blocks (8 MiB), 64 KiB target
        // records (4 MiB), 4.75 MiB default TPC+GTP (512 KiB TPC + 64 * 64 KiB segs + 256 KiB),
        // plus 6 MiB state slots and 4 MiB target records.
        let m5_pb = cmd::PbLayout::new(true, 16 << 30);
        let m5_r = SksmRenderLayout::new(m5_pb, 0);
        assert_eq!(m5_r.tvb_geometry(), (16, 0x80000, 0x88000));
        assert_eq!(m5_r.tvb_bytes(), 8 << 20);
        assert_eq!(m5_r.target_bytes(), 0x4c_0000);
        assert_eq!(m5_r.range(RendObj::TargetRec).1, 64 * 0x1_0000);
        assert_eq!(m5_r.pinned_bytes(), 23_392 * 1024);

        // Bulk client ranges cover ONLY bulk objects and never touch retained control objects.
        for is_m5 in [false, true] {
            let clay = SksmComputeLayout::new_for_spec(is_m5, false, false, 2, 0, 0, 32);
            assert!(clay.is_ok());
            let Ok(clay) = clay else { return };
            let c_all = clay.client_ranges();
            let c_bulk = clay.bulk_client_ranges();
            for ((all, bulk), map) in c_all.iter().zip(c_bulk.iter()).zip(SKSM_COMPUTE_MAPS.iter())
            {
                if map.bulk {
                    assert_eq!(bulk, all);
                    assert_ne!(bulk.1, 0);
                } else {
                    assert_eq!(*bulk, (0, 0));
                }
            }
            let rlay = SksmRenderLayout::new(cmd::PbLayout::new(is_m5, 16 << 30), 0);
            let r_all = rlay.client_ranges();
            let r_bulk = rlay.bulk_client_ranges();
            for ((all, bulk), map) in r_all.iter().zip(r_bulk.iter()).zip(SKSM_RENDER_MAPS.iter())
            {
                if map.bulk {
                    assert_eq!(bulk, all);
                } else {
                    assert_eq!(*bulk, (0, 0));
                }
            }
        }
    }

    #[test]
    fn test_sksm_default_targets_cover_desktop_and_grow_cleanly() {
        // Common desktop passes up to 4K 32x32 and 1080p 16x16 MSAA fit without growth.
        for (is_m5, has_gtp, clusters) in [(false, false, 1u32), (true, true, 2), (true, true, 4)] {
            let targets = SksmTargets::new(is_m5, has_gtp, false);
            for (w, h, utile) in [
                (256u32, 256u32, 32u8),
                (1920, 1080, 32),
                (1920, 1080, 16),
                (2560, 1600, 32),
                (3840, 2160, 32),
            ] {
                let lay = SksmTargetLayout::new(&render_pkt(w, h, 1, utile), clusters);
                assert!(targets.holds(&lay));
            }
            // Oversized 4K 16x16 or 4-layer passes exceed defaults and trigger target growth.
            let uhd_msaa = SksmTargetLayout::new(&render_pkt(3840, 2160, 1, 16), clusters);
            assert!(!targets.holds(&uhd_msaa));
            let layered = SksmTargetLayout::new(&render_pkt(4096, 4096, 4, 32), clusters);
            assert!(!targets.holds(&layered));
        }

        // `SksmTargets::take_all()` resets stride and geometry back to trimmed defaults.
        let mut t = SksmTargets::new(true, true, false);
        let _ = t.take_all();
        assert_eq!(t.stride(), DEFAULT_RECORD_STRIDE);
        assert_eq!(t.geometry(), TpcGeometry::default_for(true));
    }

    #[test]
    fn test_sksm_bulk_reclaim_idle_pressure_and_guards() {
        let idle = BulkReclaimState {
            has_bulk: true,
            open: true,
            claimed: false,
            has_lane_backlog: false,
            in_flight: false,
            drained: true,
            pool_settled: true,
            healthy: true,
            killed: false,
            channel_ack_pending: false,
            traversal_running: false,
            restart_pending: false,
            m5_install_pending: false,
        };
        let t0 = 50_000_000_000u64;

        // Pressure reclaims immediately on a drained open graph.
        assert_eq!(
            sksm_bulk_reclaim_due(idle, t0, t0, true),
            BulkReclaimDecision::ReclaimNow,
        );
        // Normal idle waits for SKSM_BULK_RECLAIM_IDLE_NS (5 s).
        assert_eq!(
            sksm_bulk_reclaim_due(idle, t0 + 2_000_000_000, t0, false),
            BulkReclaimDecision::Wait(SKSM_BULK_RECLAIM_IDLE_NS - 2_000_000_000),
        );
        assert_eq!(
            sksm_bulk_reclaim_due(idle, t0 + SKSM_BULK_RECLAIM_IDLE_NS, t0, false),
            BulkReclaimDecision::ReclaimNow,
        );

        // Compute-idle engine on an actively rendering client reclaims independently while
        // the active render engine (in_flight = true) is untouched.
        let mut active_render = idle;
        active_render.in_flight = true;
        assert_eq!(
            sksm_bulk_reclaim_due(idle, t0 + SKSM_BULK_RECLAIM_IDLE_NS, t0, false),
            BulkReclaimDecision::ReclaimNow,
        );
        assert_eq!(
            sksm_bulk_reclaim_due(active_render, t0 + SKSM_BULK_RECLAIM_IDLE_NS, t0, true),
            BulkReclaimDecision::Skip,
        );

        // A graph that no job picks stays while another graph of its engine works, because the
        // next kick would restore it. It goes once the whole engine is idle.
        let busy = t0 + SKSM_BULK_RECLAIM_IDLE_NS;
        let last = engine_last_pub_ns(Some(busy), [t0].into_iter());
        assert_eq!(
            sksm_bulk_reclaim_due(idle, busy, last, false),
            BulkReclaimDecision::Wait(SKSM_BULK_RECLAIM_IDLE_NS),
        );
        assert_eq!(
            sksm_bulk_reclaim_due(idle, busy + SKSM_BULK_RECLAIM_IDLE_NS, last, false),
            BulkReclaimDecision::ReclaimNow,
        );
        assert_eq!(engine_last_pub_ns(Some(t0), [0, busy].into_iter()), busy);
        assert_eq!(engine_last_pub_ns(None, core::iter::empty()), 0);

        // The same graph, now with a pool that grew for a large job at `t0`. Small jobs need less
        // than half of it, so it goes back although the engine works, whichever graph they use.
        let needed = pool_needed_ns(t0, 74, 14, busy);
        assert_eq!(needed, t0);
        assert_eq!(
            sksm_bulk_reclaim_due(idle, busy, graph_last_use_ns(last, Some(needed)), false),
            BulkReclaimDecision::ReclaimNow,
        );
        // Jobs that need about this size keep it: the next one would grow it again.
        for blocks in [7, 13, 14, 20] {
            assert_eq!(pool_needed_ns(t0, 14, blocks, busy), busy);
        }
        assert_eq!(pool_needed_ns(t0, 14, 6, busy), t0);
        assert_eq!(
            sksm_bulk_reclaim_due(idle, busy, graph_last_use_ns(last, Some(busy)), false),
            BulkReclaimDecision::Wait(SKSM_BULK_RECLAIM_IDLE_NS),
        );
        // Without a grown pool only the engine's time counts.
        assert_eq!(graph_last_use_ns(last, None), last);

        // Every safety guard blocks both idle expiry and pressure reclaim.
        let guards: [&dyn Fn(&mut BulkReclaimState); 13] = [
            &|s| s.has_bulk = false,
            &|s| s.open = false,
            &|s| s.claimed = true,
            &|s| s.has_lane_backlog = true,
            &|s| s.in_flight = true,
            &|s| s.drained = false,
            &|s| s.pool_settled = false,
            &|s| s.healthy = false,
            &|s| s.killed = true,
            &|s| s.channel_ack_pending = true,
            &|s| s.traversal_running = true,
            &|s| s.restart_pending = true,
            &|s| s.m5_install_pending = true,
        ];
        for g in guards {
            let mut st = idle;
            g(&mut st);
            assert_eq!(
                sksm_bulk_reclaim_due(st, t0 + SKSM_BULK_RECLAIM_IDLE_NS * 2, t0, true),
                BulkReclaimDecision::Skip,
            );
            assert_eq!(
                sksm_bulk_reclaim_due(st, t0 + SKSM_BULK_RECLAIM_IDLE_NS * 2, t0, false),
                BulkReclaimDecision::Skip,
            );
        }
        assert!(!sksm_idle_shrink_deferred(false, false));
        assert!(sksm_idle_shrink_deferred(true, false));
        assert!(sksm_idle_shrink_deferred(false, true));
        assert!(sksm_idle_shrink_deferred(true, true));
    }
}

#[kernel::macros::kunit_tests(aurora_kick_scratch)]
mod kick_scratch_tests {
    use super::super::*;

    const RING_BYTES: usize = 4096;
    const RING_MASK: u32 = (RING_BYTES - 1) as u32;
    const COMPUTE_PKT_BYTES: u32 = (core::mem::size_of::<uapi::drm_aurora_pkt_hdr>()
        + core::mem::size_of::<uapi::drm_aurora_pkt_compute>()) as u32;

    fn write_ring(ring: &mut [u8], pos: &mut u32, pkt: &[u8]) {
        for (i, &b) in pkt.iter().enumerate() {
            ring[(*pos as usize + i) & (RING_BYTES - 1)] = b;
        }
        *pos = pos.wrapping_add(pkt.len() as u32);
    }

    fn push_nop(ring: &mut [u8], pos: &mut u32) {
        let mut pkt = [0u8; 8];
        put_u32(&mut pkt, 0, uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_NOP);
        put_u32(&mut pkt, 4, 8);
        write_ring(ring, pos, &pkt);
    }

    fn push_compute(ring: &mut [u8], pos: &mut u32, base: u64) {
        let mut pkt = [0u8; 64];
        assert_eq!(COMPUTE_PKT_BYTES as usize, pkt.len());
        put_u32(&mut pkt, 0, uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE);
        put_u32(&mut pkt, 4, COMPUTE_PKT_BYTES);
        put_u64(&mut pkt, 8 + 16, base);
        put_u64(&mut pkt, 8 + 24, base + 0x1000);
        write_ring(ring, pos, &pkt);
    }

    #[test]
    fn test_decoded_ring_single_pass_reuse_and_batch_cap() {
        let mut ring = KVVec::new();
        assert!(ring.resize(RING_BYTES, 0u8, GFP_KERNEL).is_ok());
        let mut pkt_buf = KVec::new();
        assert!(pkt_buf.resize(256, 0u8, GFP_KERNEL).is_ok());
        let Ok(mut scratch_box) = KickScratch::new_boxed() else {
            panic!("KickScratch::new_boxed failed");
        };
        let scratch = &mut *scratch_box;

        // Kick 1: interspersed NOPs + 3 compute commands wrapping across u32::MAX.
        let cons_start = u32::MAX.wrapping_sub(63);
        let mut prod = cons_start;
        push_nop(&mut ring, &mut prod);
        push_compute(&mut ring, &mut prod, 0x10_0001_0000);
        push_nop(&mut ring, &mut prod);
        push_compute(&mut ring, &mut prod, 0x10_0002_0000);
        push_compute(&mut ring, &mut prod, 0x10_0003_0000);
        push_nop(&mut ring, &mut prod);

        let view = ring::RingView::from_slice(&ring);
        let mut cons = cons_start;
        scratch.decoded.begin(cons_start, prod);
        while let Ok(Some(is_nop)) = ring::read_next_into(
            view, RING_MASK, &mut cons, prod, &mut pkt_buf, &ring::RenderLimits::KUNIT, None,
            &mut scratch.cmd,
        ) {
            if !is_nop {
                scratch.decoded.push(&scratch.cmd);
            }
        }
        scratch.decoded.finish(cons);

        assert!(scratch.decoded.matches(cons_start, prod));
        assert!(!scratch.decoded.matches(cons_start.wrapping_add(8), prod));
        assert!(!scratch.decoded.matches(cons_start, prod.wrapping_add(8)));
        assert_eq!(scratch.decoded.cmds.len(), 3);
        let cap_after_first = scratch.decoded.cmds.capacity();
        assert!(cap_after_first >= 3 && cap_after_first <= KICK_BATCH);

        // Single-pass decoded commands must match a fresh reference decode and numbering.
        let (mut r_pre, mut c_pre) = (10u64, 20u64);
        for cmd in scratch.decoded.cmds.iter_mut() {
            ring::number(cmd, &mut r_pre, &mut c_pre);
        }
        let mut ref_cons = cons_start;
        let (mut r_ref, mut c_ref) = (10u64, 20u64);
        let mut idx = 0usize;
        while let Ok(Some(is_nop)) = ring::read_next_into(
            view, RING_MASK, &mut ref_cons, prod, &mut pkt_buf, &ring::RenderLimits::KUNIT, None,
            &mut scratch.cmd,
        ) {
            if is_nop { continue; }
            ring::number(&mut scratch.cmd, &mut r_ref, &mut c_ref);
            let pre = &scratch.decoded.cmds[idx];
            assert_eq!(pre.pkt_type, scratch.cmd.pkt_type);
            assert_eq!(pre.end_cons, scratch.cmd.end_cons);
            assert_eq!(pre.compute.cdm_ctrl_stream_base, scratch.cmd.compute.cdm_ctrl_stream_base);
            assert_eq!(pre.rseq, scratch.cmd.rseq);
            assert_eq!(pre.cseq, scratch.cmd.cseq);
            idx += 1;
        }
        assert_eq!(idx, 3);
        assert_eq!((r_pre, c_pre), (r_ref, c_ref));

        // Kick 2: empty kick (prod == cons) and NOP-only kick reuse capacity without stale cmds.
        scratch.clear_and_trim();
        assert!(!scratch.decoded.matches(cons_start, prod));
        assert!(scratch.decoded.cmds.is_empty());
        assert_eq!(scratch.decoded.cmds.capacity(), cap_after_first);

        let cons2 = prod;
        scratch.decoded.begin(cons2, cons2);
        scratch.decoded.finish(cons2);
        assert!(scratch.decoded.matches(cons2, cons2));
        assert!(scratch.decoded.cmds.is_empty());

        let mut prod2 = cons2;
        push_nop(&mut ring, &mut prod2);
        let mut cons_nop = cons2;
        scratch.decoded.begin(cons2, prod2);
        while let Ok(Some(is_nop)) = ring::read_next_into(
            view, RING_MASK, &mut cons_nop, prod2, &mut pkt_buf, &ring::RenderLimits::KUNIT, None,
            &mut scratch.cmd,
        ) {
            if !is_nop {
                scratch.decoded.push(&scratch.cmd);
            }
        }
        scratch.decoded.finish(cons_nop);
        assert!(scratch.decoded.matches(cons2, prod2));
        assert!(scratch.decoded.cmds.is_empty());

        // Oversized kick (> KICK_BATCH commands) invalidates cache and never exceeds KICK_BATCH.
        let cons3 = prod2;
        let mut prod3 = cons3;
        for i in 0..=KICK_BATCH {
            push_compute(&mut ring, &mut prod3, 0x20_0000_0000 + (i as u64) * 0x1000);
        }
        let mut cons_big = cons3;
        scratch.decoded.begin(cons3, prod3);
        let mut seen = 0usize;
        while let Ok(Some(is_nop)) = ring::read_next_into(
            view, RING_MASK, &mut cons_big, prod3, &mut pkt_buf, &ring::RenderLimits::KUNIT, None,
            &mut scratch.cmd,
        ) {
            if !is_nop {
                seen += 1;
                scratch.decoded.push(&scratch.cmd);
            }
        }
        scratch.decoded.finish(cons_big);
        assert_eq!(seen, KICK_BATCH + 1);
        assert!(!scratch.decoded.matches(cons3, prod3));
        assert!(scratch.decoded.cmds.is_empty());
        assert!(scratch.decoded.cmds.capacity() <= KICK_BATCH);

        // Incomplete scan (early error before reaching prod) invalidates decoded cache.
        scratch.decoded.begin(cons3, prod3);
        scratch.decoded.push(&scratch.cmd);
        scratch.decoded.finish(cons3.wrapping_add(COMPUTE_PKT_BYTES));
        assert!(!scratch.decoded.matches(cons3, prod3));
        assert!(scratch.decoded.cmds.is_empty());
    }

    #[test]
    fn test_kick_scratch_reset_cleanup_and_capacity_bounds() {
        let Ok(mut scratch) = KickScratch::new_boxed() else {
            panic!("KickScratch::new_boxed failed");
        };
        let pkt = uapi::drm_aurora_pkt_render {
            width_px: 1920,
            height_px: 1080,
            layers: 1,
            samples: 1,
            utile_width_px: 32,
            utile_height_px: 32,
            sample_size_bytes: 16,
            ..Default::default()
        };
        let lay = SksmTargetLayout::new(&pkt, 1);

        // Simulated error path: KickScratchReset clears all entries and retains bounded capacity.
        {
            let guard = KickScratchReset(&mut *scratch);
            guard.0.decoded.begin(0, 64);
            guard.0.decoded.push(&guard.0.cmd);
            guard.0.decoded.finish(64);
            assert!(guard.0.render_targets.push((lay, pkt), GFP_KERNEL).is_ok());
            assert!(guard.0.in_fences.push(shim::fence_stub(), GFP_KERNEL).is_ok());
            assert!(guard.0.in_fences.push(shim::fence_stub(), GFP_KERNEL).is_ok());
        }
        assert!(!scratch.decoded.complete);
        assert!(scratch.decoded.cmds.is_empty());
        assert!(scratch.render_targets.is_empty());
        assert!(scratch.render_targets.capacity() > 0);
        assert!(scratch.render_targets.capacity() <= RENDER_TARGETS_SCRATCH_CAP);
        assert!(scratch.in_fences.is_empty());
        assert!(scratch.in_fences.capacity() > 0);
        assert!(scratch.in_fences.capacity() <= IN_FENCES_SCRATCH_CAP);

        // ScratchVec clears on drop and retains capacity when <= cap, trims when > cap.
        {
            let mut rt = ScratchVec::new(&mut scratch.render_targets, RENDER_TARGETS_SCRATCH_CAP);
            assert!(rt.push((lay, pkt), GFP_KERNEL).is_ok());
            assert_eq!(rt.len(), 1);
        }
        assert!(scratch.render_targets.is_empty());
        assert!(scratch.render_targets.capacity() > 0);

        {
            let mut rt = ScratchVec::new(&mut scratch.render_targets, RENDER_TARGETS_SCRATCH_CAP);
            for _ in 0..=RENDER_TARGETS_SCRATCH_CAP {
                assert!(rt.push((lay, pkt), GFP_KERNEL).is_ok());
            }
        }
        assert!(scratch.render_targets.is_empty());
        assert_eq!(scratch.render_targets.capacity(), 0);

        // Over-cap in_fences and prepared_ts are trimmed to zero capacity on reset/recycle.
        {
            let guard = KickScratchReset(&mut *scratch);
            for _ in 0..=IN_FENCES_SCRATCH_CAP {
                assert!(guard.0.in_fences.push(shim::fence_stub(), GFP_KERNEL).is_ok());
            }
        }
        assert!(scratch.in_fences.is_empty());
        assert_eq!(scratch.in_fences.capacity(), 0);

        let small_ts = KVec::with_capacity(4, GFP_KERNEL).unwrap_or_default();
        scratch.recycle_prepared_ts(small_ts);
        assert!(scratch.prepared_ts.is_empty());
        assert!(scratch.prepared_ts.capacity() >= 4);
        assert!(scratch.prepared_ts.capacity() <= PREPARED_TS_SCRATCH_CAP);

        let huge_ts = KVec::with_capacity(PREPARED_TS_SCRATCH_CAP + 4, GFP_KERNEL)
            .unwrap_or_default();
        scratch.recycle_prepared_ts(huge_ts);
        assert!(scratch.prepared_ts.is_empty());
        assert_eq!(scratch.prepared_ts.capacity(), 0);
    }
}

#[kernel::macros::kunit_tests(aurora_tier3_fence_history)]
mod tier3_fence_history_tests {
    use super::super::*;
    use crate::v27_2_rt::{
        Tier3HwWait, Tier3HwWaits, COMP_EVENT_SLOTS, FS_EVENT_SLOTS, TIER3_SOURCE_GEN_TAG,
    };

    fn make_slot(qid: u32) -> Arc<StampSlot> {
        Arc::pin_init(StampSlot::new_with_base(qid, 0, core::ptr::null_mut()), GFP_KERNEL).unwrap()
    }

    fn push_with_src(
        slot: &StampSlot,
        qid: u32,
        ts: u64,
        render: bool,
        vm: u32,
        gen: u64,
        has_host_ts: bool,
    ) -> (Fence, u64) {
        let (f, st) = slot.push(has_host_ts).unwrap();
        fence::export_source(
            &f,
            FwSource {
                qid,
                ts,
                render,
                vm,
                gen,
                has_host_ts,
            },
        );
        (f, st)
    }

    #[test]
    fn test_tier3_multi_render_out_of_order_no_clobber() {
        let gen = TIER3_SOURCE_GEN_TAG | 1;
        let mut hist = Tier3FenceHistory::new(TIER3_RENDER_HISTORY).unwrap();
        let slots: [Arc<StampSlot>; 8] = core::array::from_fn(|i| make_slot(FS_EVENT_SLOTS[i]));
        let mut fences: [Option<Fence>; 8] = [const { None }; 8];
        let mut stamps = [0u64; 8];

        // 8 overlapping independent renders across all 8 FS_EVENT_SLOTS.
        for i in 0..8 {
            let (f, st) = push_with_src(&slots[i], FS_EVENT_SLOTS[i], (i + 1) as u64, true, 11, gen, false);
            hist.record((i + 1) as u64, f.clone(), 0, false);
            fences[i] = Some(f);
            stamps[i] = st;
        }
        assert!(!hist.is_idle());
        assert_eq!(hist.count_uncovered(true), 8);

        // OutFence composition retains all 8 active overlapping renders.
        let mut own: [Option<Fence>; OUT_LEAVES] = [const { None }; OUT_LEAVES];
        let (n_own, truncated) = hist.uncovered_all(true, &mut own);
        assert!(!truncated);
        assert_eq!(n_own, 8);
        let (merged, n_merged) = Queue::tier3_merge_out_fences(&own[..n_own], &[], None);
        assert_eq!(n_merged, 8);
        for i in 0..8 {
            assert_eq!(
                merged[i].as_ref().unwrap().raw(),
                fences[i].as_ref().unwrap().raw()
            );
        }

        // Complete shorter even-indexed renders (seq 2, 4, 6, 8) out-of-order.
        for i in [1usize, 3, 5, 7] {
            slots[i].retire_hardirq(stamps[i], 0);
        }
        // Longer odd-indexed renders (seq 1, 3, 5, 7) MUST NOT be clobbered or lost.
        assert!(!hist.is_idle());
        assert_eq!(hist.count_uncovered(true), 4);
        assert_eq!(
            hist.latest_unsignaled_through(8).unwrap().raw(),
            fences[6].as_ref().unwrap().raw()
        );
        let mut rem: [Option<Fence>; OUT_LEAVES] = [const { None }; OUT_LEAVES];
        let (n_rem, trunc_rem) = hist.uncovered_all(true, &mut rem);
        assert!(!trunc_rem);
        assert_eq!(n_rem, 4);
        for (slot_idx, expected_i) in [0usize, 2, 4, 6].into_iter().enumerate() {
            assert_eq!(
                rem[slot_idx].as_ref().unwrap().raw(),
                fences[expected_i].as_ref().unwrap().raw()
            );
        }

        // Compute prior_render=1 (target=8) adopts all 4 remaining uncovered FS_EVENT_SLOTS.
        let mut comp_waits = Tier3HwWaits::new(gen);
        assert!(adopt_tier3_history_through(&hist, 8, &mut comp_waits, 11, gen, true, true).is_ok());
        assert_eq!(
            comp_waits.as_slice(),
            [
                Tier3HwWait { event_slot: FS_EVENT_SLOTS[0], stamp: 1 },
                Tier3HwWait { event_slot: FS_EVENT_SLOTS[2], stamp: 3 },
                Tier3HwWait { event_slot: FS_EVENT_SLOTS[4], stamp: 5 },
                Tier3HwWait { event_slot: FS_EVENT_SLOTS[6], stamp: 7 },
            ]
            .as_slice()
        );

        // Retiring 7, 5, 3 still leaves 1 active (#7123 CPU wait keeps waiting for 1).
        for i in [6usize, 4, 2] {
            slots[i].retire_hardirq(stamps[i], 0);
        }
        assert!(!hist.is_idle());
        assert_eq!(
            hist.latest_unsignaled_through(8).unwrap().raw(),
            fences[0].as_ref().unwrap().raw()
        );
        slots[0].retire_hardirq(stamps[0], 0);
        assert!(hist.is_idle());
        assert!(hist.latest_unsignaled_through(8).is_none());
    }

    #[test]
    fn test_tier3_exact_prior_distance_and_7123_cpu_gate() {
        let gen = TIER3_SOURCE_GEN_TAG | 2;
        let mut renders = Tier3FenceHistory::new(TIER3_RENDER_HISTORY).unwrap();
        let mut computes = Tier3FenceHistory::new(TIER3_COMP_HISTORY).unwrap();
        let rslot0 = make_slot(FS_EVENT_SLOTS[0]);
        let rslot1 = make_slot(FS_EVENT_SLOTS[1]);
        let cslot = make_slot(COMP_EVENT_SLOTS[0]);

        let (fr1, sr1) = push_with_src(&rslot0, FS_EVENT_SLOTS[0], 10, true, 5, gen, false);
        let (fr2, sr2) = push_with_src(&rslot1, FS_EVENT_SLOTS[1], 20, true, 5, gen, false);
        renders.record(1, fr1.clone(), 0, false);
        renders.record(2, fr2.clone(), 0, false);

        // Render 3 with ta_prior_render=2 (target=1) waits on R1 (not R2).
        let ta_t2 = tier3_render_prior_render_target(3, 2).unwrap();
        assert_eq!(ta_t2, 1);
        assert_eq!(renders.latest_unsignaled_through(ta_t2).unwrap().raw(), fr1.raw());

        // Render 3 with frag_prior_render=2 (target=1) adopts ONLY R1's FS_EVENT_SLOTS[0].
        let mut fs_waits = Tier3HwWaits::new(gen);
        assert!(adopt_tier3_history_through(&renders, ta_t2, &mut fs_waits, 5, gen, true, true).is_ok());
        assert_eq!(
            fs_waits.as_slice(),
            [Tier3HwWait { event_slot: FS_EVENT_SLOTS[0], stamp: 10 }].as_slice()
        );

        // Compute after 2 renders: prior_render=2 -> target=1 (R1 only); prior_render=3 -> None.
        let mut c_cmd = DecodedCmd::zeroed();
        c_cmd.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        c_cmd.rseq = 2;
        c_cmd.compute.prior_render = 2;
        assert_eq!(ring::render_target(&c_cmd), Some(1));
        let mut c_waits = Tier3HwWaits::new(gen);
        assert!(adopt_tier3_history_through(&renders, 1, &mut c_waits, 5, gen, true, true).is_ok());
        assert_eq!(
            c_waits.as_slice(),
            [Tier3HwWait { event_slot: FS_EVENT_SLOTS[0], stamp: 10 }].as_slice()
        );
        c_cmd.compute.prior_render = 3;
        assert_eq!(ring::render_target(&c_cmd), None);

        // #7123 safety invariant + exact skip: when R1 completes while R2 is still active,
        // ta_prior_render=2 (target=1) skips CPU wait, while ta_prior_render=1 (target=2)
        // and out-of-range ta_prior_render=99 (clamped to 2) still CPU-wait on R2.
        rslot0.retire_hardirq(sr1, 0);
        assert!(renders.latest_unsignaled_through(1).is_none());
        assert_eq!(
            renders.latest_unsignaled_through(tier3_render_prior_render_target(3, 1).unwrap()).unwrap().raw(),
            fr2.raw()
        );
        assert_eq!(
            renders.latest_unsignaled_through(tier3_render_prior_render_target(3, 99).unwrap()).unwrap().raw(),
            fr2.raw()
        );
        rslot1.retire_hardirq(sr2, 0);
        assert!(renders.is_idle());

        // Exact render->compute distance: C1 (stamp 100) and C2 (stamp 200, covers=1) active.
        let (fc1, sc1) = push_with_src(&cslot, COMP_EVENT_SLOTS[0], 100, false, 5, gen, false);
        let (fc2, sc2) = push_with_src(&cslot, COMP_EVENT_SLOTS[0], 200, false, 5, gen, false);
        computes.record(1, fc1.clone(), 0, false);
        computes.record(2, fc2.clone(), 1, false);

        // Render with ta_prior_compute=2 (target=1), frag_prior_compute=1 (target=2):
        // TA adopts C1's stamp (100), FS adopts C2's stamp (200).
        let mut r_cmd = DecodedCmd::zeroed();
        r_cmd.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        r_cmd.cseq = 2;
        r_cmd.render.ta_prior_compute = 2;
        r_cmd.render.frag_prior_compute = 1;
        let (ta_ct, frag_ct) = ring::render_compute_targets(&r_cmd);
        assert_eq!((ta_ct, frag_ct), (Some(1), Some(2)));
        let mut ta_w = Tier3HwWaits::new(gen);
        let mut fs_w = Tier3HwWaits::new(gen);
        assert!(adopt_tier3_history_through(&computes, 1, &mut ta_w, 5, gen, true, false).is_ok());
        assert!(adopt_tier3_history_through(&computes, 2, &mut fs_w, 5, gen, true, false).is_ok());
        assert_eq!(
            ta_w.as_slice(),
            [Tier3HwWait { event_slot: COMP_EVENT_SLOTS[0], stamp: 100 }].as_slice()
        );
        assert_eq!(
            fs_w.as_slice(),
            [Tier3HwWait { event_slot: COMP_EVENT_SLOTS[0], stamp: 200 }].as_slice()
        );

        // Once C1 retires while C2 is still active, ta_prior_compute=2 needs zero barriers
        // and zero CPU wait (even on single-compute-queue M1 Pro).
        cslot.retire_hardirq(sc1, 0);
        assert!(computes.latest_unsignaled_through(1).is_none());
        let mut ta_w2 = Tier3HwWaits::new(gen);
        assert!(adopt_tier3_history_through(&computes, 1, &mut ta_w2, 5, gen, true, false).is_ok());
        assert!(ta_w2.is_empty());
        assert_eq!(computes.latest_unsignaled_through(2).unwrap().raw(), fc2.raw());
        cslot.retire_hardirq(sc2, 0);
        assert!(computes.is_idle());
    }

    #[test]
    fn test_tier3_covers_before_prefix_and_ooo_uncovering() {
        let mut hist = Tier3FenceHistory::new(TIER3_RENDER_HISTORY).unwrap();
        let s1 = make_slot(FS_EVENT_SLOTS[0]);
        let s2 = make_slot(FS_EVENT_SLOTS[1]);
        let s3 = make_slot(FS_EVENT_SLOTS[2]);
        let (f1, st1) = s1.push(true).unwrap();
        let (f2, st2) = s2.push(false).unwrap();
        let (f3, st3) = s3.push(false).unwrap();

        // R1 (has_ts=true), R2 (independent), R3 (covers_before=1, has_ts=false).
        hist.record(1, f1.clone(), 0, true);
        hist.record(2, f2.clone(), 0, false);
        hist.record(3, f3.clone(), 1, false);

        // OutFence (preserve_ts=true) keeps R1 (has_ts=true), R2 (uncovered), R3.
        let mut out: [Option<Fence>; OUT_LEAVES] = [const { None }; OUT_LEAVES];
        let (n_ts, _) = hist.uncovered_all(true, &mut out);
        assert_eq!(n_ts, 3);

        // Hardware wait (preserve_ts=false): R3 covers R1, R2 stays uncovered -> [R2, R3].
        let (n_hw, _) = hist.uncovered_through(3, &mut out);
        assert_eq!(n_hw, 2);
        assert_eq!(out[0].as_ref().unwrap().raw(), f2.raw());
        assert_eq!(out[1].as_ref().unwrap().raw(), f3.raw());

        // Prefix query target=2 MUST NOT let R3 (seq=3 > 2) cover R1 -> [R1, R2].
        let (n_pre, _) = hist.uncovered_through(2, &mut out);
        assert_eq!(n_pre, 2);
        assert_eq!(out[0].as_ref().unwrap().raw(), f1.raw());
        assert_eq!(out[1].as_ref().unwrap().raw(), f2.raw());

        // TS query ignores covers_before and returns R1.
        assert_eq!(hist.ts_unsignaled_through(3).unwrap().raw(), f1.raw());

        // Out-of-order: retiring R3 before R1 immediately uncovers R1 again!
        s3.retire_hardirq(st3, 0);
        let (n_ooo, _) = hist.uncovered_through(3, &mut out);
        assert_eq!(n_ooo, 2);
        assert_eq!(out[0].as_ref().unwrap().raw(), f1.raw());
        assert_eq!(out[1].as_ref().unwrap().raw(), f2.raw());

        s1.retire_hardirq(st1, 0);
        s2.retire_hardirq(st2, 0);
        assert!(hist.is_idle());
    }

    #[test]
    fn test_tier3_history_overflow_fallback_and_out_leaves_budget() {
        let mut hist = Tier3FenceHistory::new(4).unwrap();
        let slots: [Arc<StampSlot>; 5] = core::array::from_fn(|i| make_slot(FS_EVENT_SLOTS[i]));
        let mut fences: [Option<Fence>; 5] = [const { None }; 5];
        let mut stamps = [0u64; 5];
        for i in 0..5 {
            let (f, st) = slots[i].push(i == 0).unwrap();
            fences[i] = Some(f);
            stamps[i] = st;
        }
        for i in 0..4 {
            hist.record((i + 1) as u64, fences[i].clone().unwrap(), 0, i == 0);
        }
        // At full unsignaled capacity, full_wait_fence returns oldest unsignaled fence (seq 1).
        assert_eq!(hist.full_wait_fence().unwrap().raw(), fences[0].as_ref().unwrap().raw());

        // Forced eviction (seq 5) moves seq 1 to overflow_fence and sets evicted_max_seq = 1.
        hist.record(5, fences[4].clone().unwrap(), 0, false);
        assert_eq!(hist.count_uncovered(true), 5);
        // Querying target=1 (<= evicted_max_seq) conservatively falls back to ALL active + overflow.
        let mut out: [Option<Fence>; OUT_LEAVES] = [const { None }; OUT_LEAVES];
        let (n_fb, trunc) = hist.uncovered_through(1, &mut out);
        assert!(!trunc);
        assert_eq!(n_fb, 5);
        assert_eq!(out[0].as_ref().unwrap().raw(), fences[0].as_ref().unwrap().raw());
        // Querying target=2 (> evicted_max_seq) stays exact (only seq 2).
        let (n_exact, _) = hist.uncovered_through(2, &mut out);
        assert_eq!(n_exact, 1);
        assert_eq!(out[0].as_ref().unwrap().raw(), fences[1].as_ref().unwrap().raw());
        // TS query targeting <= evicted_ts_max_seq falls back conservatively to oldest unsignaled.
        assert_eq!(hist.ts_unsignaled_through(1).unwrap().raw(), fences[0].as_ref().unwrap().raw());
        // CPU wait targeting <= evicted_max_seq walks newest down to overflow_fence.
        assert_eq!(hist.latest_unsignaled_through(1).unwrap().raw(), fences[4].as_ref().unwrap().raw());
        for i in (1..5).rev() {
            slots[i].retire_hardirq(stamps[i], 0);
        }
        assert_eq!(hist.latest_unsignaled_through(1).unwrap().raw(), fences[0].as_ref().unwrap().raw());
        slots[0].retire_hardirq(stamps[0], 0);
        assert!(hist.is_idle());
        assert!(hist.latest_unsignaled_through(1).is_none());

        // OUT_LEAVES budget check: 8 independent renders fit; a 9th triggers wait unless covering.
        let mut big = Tier3FenceHistory::new(TIER3_RENDER_HISTORY).unwrap();
        let rslots: [Arc<StampSlot>; 8] = core::array::from_fn(|i| make_slot(FS_EVENT_SLOTS[i]));
        let mut rstamps = [0u64; 8];
        for i in 0..8 {
            let (f, st) = rslots[i].push(false).unwrap();
            rstamps[i] = st;
            big.record((i + 1) as u64, f, 0, false);
        }
        assert_eq!(big.count_uncovered(true), OUT_LEAVES);
        assert_eq!(big.count_uncovered_after_push(0, false, true), OUT_LEAVES + 1);
        assert_eq!(big.count_uncovered_after_push(8, false, true), 1);
        for i in 0..8 {
            rslots[i].retire_hardirq(rstamps[i], 0);
        }
        assert!(big.is_idle());
    }
}
