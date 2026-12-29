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

        // 3. M5 allows FW_WAITS; Classic allows 2 (1 when local render busy); HAL200 caps at 1 (0 with local render).
        assert_eq!(backlog_max_fw_waits(true, false, true, false, false), FW_WAITS);
        assert_eq!(backlog_max_fw_waits(false, true, true, false, false), 2);
        assert_eq!(backlog_max_fw_waits(false, true, true, true, false), 2);
        assert_eq!(backlog_max_fw_waits(false, true, true, true, true), 1);
        assert_eq!(backlog_max_fw_waits(false, true, false, false, false), 0);
        assert_eq!(backlog_max_fw_waits(false, false, true, false, false), 1);
        assert_eq!(backlog_max_fw_waits(false, false, true, true, false), 1);
        assert_eq!(backlog_max_fw_waits(false, false, true, true, true), 0);

        // 4. Classic firmware wait representability & TA ring entry budget.
        assert!(classic_fw_wait_representable(false, 0, false, false));
        assert!(classic_fw_wait_representable(false, 2, true, true));
        assert!(!classic_fw_wait_representable(false, 3, false, false));
        assert!(classic_fw_wait_representable(true, 2, false, false));
        assert!(!classic_fw_wait_representable(true, 2, true, false));
        assert!(classic_fw_wait_representable(true, 1, true, false));
        assert!(classic_fw_wait_representable(true, 1, false, true));
        assert!(!classic_fw_wait_representable(true, 1, true, true));
        assert!(classic_fw_wait_representable(true, 0, true, true));
        assert_eq!(classic_stamp_max(0x100, 0x200), 0x200);
        assert_eq!(classic_stamp_max(0x200, 0x100), 0x200);
        assert_eq!(classic_stamp_max(0xffff_ff00, 0x0000_0100), 0x0000_0100);
        assert_eq!(classic_stamp_max(0x0000_0100, 0xffff_ff00), 0x0000_0100);
        assert_eq!(classic_ta_non_cross_entries(false, false, false, false, false), 1);
        assert_eq!(classic_ta_non_cross_entries(false, true, false, true, true), 4);
        assert_eq!(classic_ta_non_cross_entries(true, false, false, false, false), 2);
        assert_eq!(classic_ta_non_cross_entries(true, true, true, true, true), 4);
        assert!(classic_ta_non_cross_entries(true, true, true, true, true)
            <= crate::vm::CLASSIC_MAX_TA_RING_ENTRIES as usize);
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
            hal200_fragment_wait(&live[p * depth..(p + 1) * depth], retired, prefix, 0, f)
                .map(|(kick, _)| kick)
        };
        assert_eq!(wait(0, 0, 0, &f), None);
        assert_eq!(wait(1, 0, 2, &f), Some((9, 2)));
        // `max_ord` excludes younger live renders on `other_pair` during replay.
        assert_eq!(
            hal200_fragment_wait(&live[depth..], 0, 0, 2, &f),
            Some(((9, 1), 1)),
        );
        assert_eq!(hal200_fragment_wait(&live[depth..], 0, 0, 1, &f), None);
        f.ranges.ranges[0] = (300, 400);
        f.objects.spans[0].object = 17;
        assert_eq!(wait(0, 0, 0, &f), Some((7, 1)));
        assert_eq!(wait(1, 0, 0, &f), None);
        assert_eq!(wait(1, 0, 2, &f), Some((9, 1)));
        assert_eq!(wait(1, 1, 2, &f), None);
        f.ranges.count = 0;
        assert_eq!(wait(1, 1, 0, &f), Some((9, 2)));
        assert_eq!(hal200_fragment_wait(&live[depth..], 1, 0, 2, &f), None);
        assert_eq!(wait(0, 1, 0, &f), None);
        live[depth + 2] = at(2, 3, 9, f);
        f.ranges.count = 1;
        assert_eq!(hal200_fragment_wait(&live[depth..], 0, 0, 0, &f), Some(((9, 2), 2)));
        assert_eq!(hal200_fragment_wait(&live[depth..], 0, 0, 2, &f), None);
        assert_eq!(hal200_fragment_wait(&live[depth..], 0, 2, 2, &f), Some(((9, 1), 1)));
        clear_live_render_pair(&mut live, 1, 2);
        assert_eq!(hal200_fragment_wait(&live[depth..], 0, 0, 0, &f), None);

        // Reset clears old identities. Pair zero's replay publishes a new
        // stamp and kick before the next pair's TA resolves its waits.
        clear_live_render_pair(&mut live, 0, 2);
        assert_eq!(hal200_fragment_wait(&live[..depth], 0, 1, 0, &f), None);
        let new_stamp = depth as u64 + 1;
        live[1] = Some(LiveRender {
            stamp: new_stamp, seq: 4, ord: 1, fs_kick: (13, 900), footprint: f,
        });
        for prefix in [0, 1] {
            assert_eq!(
                hal200_fragment_wait(&live[..depth], new_stamp - 1, prefix, 0, &f),
                Some(((13, 900), new_stamp)),
            );
        }
        assert_eq!(hal200_fragment_wait(&live[..depth], new_stamp, 1, 0, &f), None);
    }
    #[test]
    fn test_g17p_replay_cross_pair_bounds() {
        let mut log = RenderLog::new().unwrap();
        let mark = |seq, pair, kick, stamp| RenderMark { seq, pair, kick, stamp, initbm: false };
        log.note(mark(2, 1, 200, 10));
        log.note(mark(5, 1, 500, 14));
        let last = Some((9, 500));

        // Replayed rseq=1 has no prior renders even with a full-prefix sentinel.
        assert_eq!(
            g17p_cross_pair_prefix(&log, last, || Some(14), 1, u64::MAX, 1, 0, true),
            None,
        );
        // Replayed rseq=4 with back >= rseq bounds to prior=3 (seq 2, stamp 10), not younger seq 5.
        assert_eq!(
            g17p_cross_pair_prefix(&log, last, || Some(14), 4, 10, 1, 0, true),
            Some(((9, 200), Some(10))),
        );
        assert_eq!(
            g17p_cross_pair_prefix(&log, last, || Some(14), 4, 10, 1, 10, true),
            None,
        );
        // Fallback preserves `other_stamp` on normal submit and bounds by `rseq - 1` on replay.
        assert_eq!(
            g17p_fallback_cross_wait(&log, last, || Some(14), 6, 1, true, 0, false),
            (last, Some(14)),
        );
        assert_eq!(
            g17p_fallback_cross_wait(&log, last, || Some(14), 4, 1, true, 0, true),
            (Some((9, 200)), Some(10)),
        );
        assert_eq!(
            g17p_fallback_cross_wait(&log, last, || Some(14), 1, 1, true, 0, true),
            (None, None),
        );

        // Once the render log overflows so `through()` returns `Through::Newest`, replay must not
        // fall back to younger `last`, while a fresh submit keeps conservative wait + stamp.
        for seq in 6..(RENDER_LOG as u64 + 10) {
            log.note(mark(seq, 0, seq * 100, seq));
        }
        assert_eq!(
            g17p_cross_pair_prefix(&log, last, || Some(14), 4, 10, 1, 0, true),
            None,
        );
        assert_eq!(
            g17p_cross_pair_prefix(&log, last, || Some(14), 4, 10, 1, 0, false),
            Some(((9, 500), Some(14))),
        );
        assert_eq!(
            g17p_fallback_cross_wait(&log, last, || Some(14), 4, 1, true, 0, true),
            (None, None),
        );
        assert_eq!(
            g17p_fallback_cross_wait(&log, last, || Some(14), 4, 1, true, 0, false),
            (last, Some(14)),
        );
    }
    #[test]
    fn test_g17p_forgotten_live_cross_pair_waits() {
        let mut log = RenderLog::new().unwrap();
        let mark = |seq, pair, kick, stamp| RenderMark { seq, pair, kick, stamp, initbm: false };
        let depth = render_depth(false, 2);
        let mut live = KVVec::new();
        assert!(live.resize(2 * depth, None, GFP_KERNEL).is_ok());

        let mk_fp = |start, end, obj| {
            let mut ranges = ring::Attachments {
                ranges: [(0, 0); ring::MAX_ATTACHMENTS],
                count: 1,
            };
            ranges.ranges[0] = (start, end);
            let mut objects = crate::vm::ObjectSpans::empty();
            objects.push(obj, 0, end - start);
            Footprint { ranges, whole: true, objects }
        };
        let fp_a = mk_fp(0x1000, 0x2000, 17);
        let fp_b = mk_fp(0x5000, 0x6000, 18);

        // Pre-reset surviving render R1 on pair 1 was cleared from `live` by `forget_live()`
        // (`live_forgotten = 10`) while `last_fs_kick[1]` survived at (9, 100).
        log.note(mark(1, 1, 100, 10));
        let last1 = Some((9, 100));
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[depth..]), last1, || Some(10), 2, 1, true, 0, 10, false, &fp_a,
            ),
            (last1, Some(10)),
        );

        // Even after a post-reset disjoint render R2 lands on pair 1 (repopulating `other_live`),
        // an overlapping fresh render R3 MUST still take the conservative fallback while R1 is
        // unretired (`other_retired < live_forgotten`).
        log.note(mark(2, 1, 200, 11));
        live[depth + (11 % depth)] = Some(LiveRender {
            stamp: 11, seq: 2, ord: 2, fs_kick: (9, 200), footprint: fp_b,
        });
        let last2 = Some((9, 200));
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[depth..]), last2, || Some(11), 3, 1, true, 0, 10, false, &fp_a,
            ),
            (last2, Some(11)),
        );

        // Replaying an older render (rseq=2) while R1 (seq=1) is unretired and younger R3 (seq=3)
        // landed on pair 1 bounds by `rseq - 1` (waits on R1, not younger R3).
        log.note(mark(3, 1, 300, 12));
        let last3 = Some((9, 300));
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[depth..]), last3, || Some(12), 2, 1, true, 0, 10, true, &fp_a,
            ),
            (Some((9, 100)), Some(10)),
        );

        // Once R1 retires (`other_retired == live_forgotten`), fine-grained footprint overlap
        // resumes: disjoint fp_a has no wait against R2 (fp_b), while overlapping fp_b waits on R2.
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[depth..]), last2, || Some(11), 3, 1, true, 10, 10, false, &fp_a,
            ),
            (None, None),
        );
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[depth..]), last2, || Some(11), 3, 1, true, 10, 10, false, &fp_b,
            ),
            (Some((9, 200)), Some(11)),
        );

        // Idle teardown resets `live_forgotten` to 0: a fresh sibling slot starting at retired=0
        // does not hit conservative fallback against disjoint renders.
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[depth..]), last2, || Some(11), 3, 1, true, 0, 0, false, &fp_a,
            ),
            (None, None),
        );

        // RenderLog overflow (`Through::Newest`) while `other_retired < live_forgotten`:
        // replay must not wait on younger work; fresh submit preserves conservative fallback.
        for seq in 4..(RENDER_LOG as u64 + 10) {
            log.note(mark(seq, 0, seq * 100, seq));
        }
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[depth..]), last3, || Some(12), 2, 1, true, 0, 10, true, &fp_a,
            ),
            (None, None),
        );
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[depth..]), last3, || Some(12), 2, 1, true, 0, 10, false, &fp_a,
            ),
            (last3, Some(12)),
        );

        // Edge cases: `other_pair == 0`, `last == None`, `rseq == 1`, `!other_busy`,
        // omitted attachments after retirement, and watermark monotonicity / zero-reset.
        let fp_empty = Footprint::empty();
        live[11 % depth] = Some(LiveRender {
            stamp: 11, seq: 2, ord: 2, fs_kick: (7, 200), footprint: fp_b,
        });
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[..depth]), Some((7, 200)), || Some(11), 3, 0, true, 0, 10, false,
                &fp_a,
            ),
            (Some((7, 200)), Some(11)),
        );
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[depth..]), None, || Some(12), 3, 1, true, 0, 10, false, &fp_a,
            ),
            (None, None),
        );
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[depth..]), last2, || Some(11), 1, 1, true, 0, 10, false, &fp_a,
            ),
            (None, None),
        );
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[depth..]), last2, || Some(11), 3, 1, false, 0, 10, false, &fp_a,
            ),
            (None, None),
        );
        assert_eq!(
            g17p_cross_pair_overlap(
                &log, Some(&live[depth..]), last2, || Some(11), 3, 1, true, 10, 10, false,
                &fp_empty,
            ),
            (Some((9, 200)), Some(11)),
        );
        assert_eq!(forget_live_watermark(0, 10), 10);
        assert_eq!(forget_live_watermark(10, 8), 10);
        assert_eq!(forget_live_watermark(10, 15), 15);
        assert_eq!(forget_live_watermark(15, 0), 0);
    }
    #[test]
    fn test_g17p_warm_fast_check_sibling_drop() {
        // Warm 2-pair G17P queue stays on the fast path when no sibling drop is pending.
        assert!(prepare::render_sibling_fast_ready(
            2, true, false, true, true, SiblingDrop::None, false, true, 1, || false,
        ));
        assert!(prepare::render_sibling_fast_ready(
            2, false, false, true, true, SiblingDrop::None, false, false, 0, || false,
        ));
        // Pending idle or pressure drop MUST bail out of the warm fast check when not yet tried
        // in this ioctl (both render and compute-only kicks, regardless of sibling/backoff state).
        for renders in [false, true] {
            for has_sib in [false, true] {
                for drop_kind in [SiblingDrop::Idle, SiblingDrop::Pressure] {
                    for backoff_ok in [false, true] {
                        assert!(!prepare::render_sibling_fast_ready(
                            2, renders, false, has_sib, true, drop_kind, false, backoff_ok, 1,
                            || false,
                        ));
                    }
                }
            }
        }
        // Once a drop was already attempted in this ioctl (`drop_tried = true`) and pair 1 could
        // not vacate yet, warm render and compute-only kicks stay on the fast path instead of
        // re-attempting the drop twice or looping on the slow path.
        for renders in [false, true] {
            for drop_kind in [SiblingDrop::Idle, SiblingDrop::Pressure] {
                assert!(prepare::render_sibling_fast_ready(
                    2, renders, false, true, true, drop_kind, true, true, 1, || false,
                ));
            }
        }
        // Single-pair queues stay on the fast path.
        assert!(prepare::render_sibling_fast_ready(
            1, true, false, false, false, SiblingDrop::Pressure, false, true, 1, || true,
        ));
        // Missing sibling: G17P builds only when claimed and out of backoff; M5 also checks burst.
        assert!(prepare::render_sibling_fast_ready(
            2, true, false, false, false, SiblingDrop::None, false, true, 2, || true,
        ));
        assert!(!prepare::render_sibling_fast_ready(
            2, true, false, false, true, SiblingDrop::None, false, true, 0, || false,
        ));
        assert!(prepare::render_sibling_fast_ready(
            2, true, false, false, true, SiblingDrop::None, false, false, 0, || false,
        ));
        assert!(!prepare::render_sibling_fast_ready(
            2, true, true, false, false, SiblingDrop::None, false, true, 2, || true,
        ));
        // Compute-only kick never tries to build a missing render sibling.
        assert!(prepare::render_sibling_fast_ready(
            2, false, false, false, true, SiblingDrop::None, false, true, 2, || true,
        ));
        // Atomic drop backoff resolution: Pressure never increments idle-drop streak.
        let (p_bo, p_streak) =
            reclaim::resolve_sibling_drop_backoff(None, SiblingDrop::Pressure, 2, 0);
        assert_eq!((p_bo, p_streak), (RENDER_SIBLING_BACKOFF_NS, 2));
        let (e_bo, e_streak) = reclaim::resolve_sibling_drop_backoff(
            Some(RENDER_SIBLING_BACKOFF_NS), SiblingDrop::Idle, 2, 0,
        );
        assert_eq!((e_bo, e_streak), (RENDER_SIBLING_BACKOFF_NS, 2));
        let (i_bo, i_streak) =
            reclaim::resolve_sibling_drop_backoff(None, SiblingDrop::Idle, 1, 0);
        assert_eq!(i_streak, 2);
        assert_eq!(i_bo, g17p_sibling_drop_backoff(1));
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
        let step = |full, turn, n: &mut u32| park_retry_step(full, turn, false, false, n);
        let mut n = 0;
        /* Slots full: park under the turn, wait without it. */
        assert_eq!(step(true, true, &mut n), ParkStep::Park);
        assert_eq!(step(true, false, &mut n), ParkStep::Wait);
        /* Transient frees seen without the turn never fail, however many. */
        for _ in 0..16 { assert_eq!(step(false, false, &mut n), ParkStep::Wait); }
        assert_eq!(n, 0);
        /* Under the turn: three retries, then not slot exhaustion. */
        for _ in 0..3 { assert_eq!(step(false, true, &mut n), ParkStep::Retry); }
        assert_eq!(step(false, true, &mut n), ParkStep::Fail);
        /* A full pool in between starts the count again. */
        n = 0;
        for _ in 0..3 { assert_eq!(step(false, true, &mut n), ParkStep::Retry); }
        assert_eq!(step(true, true, &mut n), ParkStep::Park);
        for _ in 0..3 { assert_eq!(step(false, true, &mut n), ParkStep::Retry); }
    }
    #[test]
    fn test_park_waits_out_a_restart() {
        let mut n = 0;
        /* Another client's GPU restart: wait for its end, as for an idle queue. */
        assert_eq!(park_retry_step(true, true, false, true, &mut n), ParkStep::Wait);
        assert_eq!(park_retry_step(true, false, false, true, &mut n), ParkStep::Wait);
        assert_eq!(park_retry_step(true, true, false, false, &mut n), ParkStep::Park);
        /* Going to sleep: give up at once, also while a restart runs. */
        assert_eq!(park_retry_step(true, true, true, false, &mut n), ParkStep::Fail);
        assert_eq!(park_retry_step(true, true, true, true, &mut n), ParkStep::Fail);
    }
    #[test]
    fn test_parked_channel_is_forgotten() {
        let mut log = ComputeLog::new().unwrap();
        let mark = |seq, kick, stamp, ch| ComputeMark { seq, kick, stamp, ch };
        /* Channel 1 ran computes 1 and 3 on a QID with high kick numbers. */
        for m in [mark(1, 5001, 11, 1), mark(2, 70, 40, 0), mark(3, 5002, 12, 1)] { log.note(m); }
        log.clear_channel(1);
        assert_eq!(log.through(3, 1), CompThrough::Nothing);
        assert_eq!(log.through(3, 0), CompThrough::At(mark(2, 70, 40, 0)));
        /* Added again on a QID with low ones: a wait for compute 5 has to find compute 5, not
         * compute 3, whose stamp reads as retired. */
        log.note(mark(5, 45, 90, 1));
        assert_eq!(log.through(5, 1), CompThrough::At(mark(5, 45, 90, 1)));
        /* The queue's own channel likewise: its stamps go on, but its next QID may count lower. */
        log.clear_channel(0);
        assert_eq!(log.through(5, 0), CompThrough::Nothing);
        log.note(mark(6, 20, 41, 0));
        assert_eq!(log.through(6, 0), CompThrough::At(mark(6, 20, 41, 0)));
        assert_eq!(log.through(6, 1), CompThrough::At(mark(5, 45, 90, 1)));
    }
    #[test]
    fn test_parked_queue_carries_its_stamp() {
        let slot = |base| {
            Arc::pin_init(StampSlot::new_with_base(1, base, core::ptr::null_mut()), GFP_KERNEL)
                .unwrap()
        };
        let word = SKSM_SUPPORT_STAMP_OFF / 4;
        let graph = |stamp: u32| {
            let mut cells = KVec::from_elem(0u32, word + 16, GFP_KERNEL).unwrap();
            cells[word] = (stamp << 8).to_le();
            cells
        };
        let carry = |s: &StampSlot, base: u32, ta: &mut KVec<u32>, fs: &mut KVec<u32>| {
            let view = |c: &mut KVec<u32>| {
                FwObj::kunit_view(c.as_mut_ptr().cast(), c.len() * 4, true)
            };
            carry_stamp(s, u64::from(base), &[&view(ta), &view(fs)])
        };
        let read = |c: &KVec<u32>| u32::from_le(c[word]);
        /* An object that ends before the 64 bytes that are cleaned for the cell is left alone. */
        let end = SKSM_SUPPORT_STAMP_OFF + 64;
        for (size, cell) in [(end - 60, 0x700), (end - 1, 0x700), (end, 0x2800)] {
            let (parked, mut cells) = (slot(40), graph(7));
            let view = FwObj::kunit_view(cells.as_mut_ptr().cast(), size, true);
            assert!(carry_stamp(&parked, 7, &[&view]));
            assert_eq!(read(&cells), cell);
        }
        /* A new queue takes over the graph's stamp and leaves its cells alone. */
        let (new, mut ta, mut fs) = (slot(0), graph(7), graph(7));
        assert!(!carry(&new, 7, &mut ta, &mut fs));
        assert_eq!((new.current_stamp(), read(&ta), read(&fs)), (7, 0x700, 0x700));
        /* A parked queue is ahead of the graph it takes next: its last render must not read as
         * still running there (`fragment_busy`), and its next one not as done. */
        for (at, base) in [(40u32, 7u32), (40, 0), (0x90_0000, 7), (0xff_ffff, 0)] {
            let (parked, mut ta, mut fs) = (slot(u64::from(at)), graph(base), graph(base));
            assert!(carry(&parked, base, &mut ta, &mut fs));
            assert_eq!(parked.current_stamp(), u64::from(at));
            for cell in [read(&ta), read(&fs)] {
                assert!(crate::target::stamp_passed(cell, at << 8, true));
                assert!(crate::target::stamp_passed(cell, at << 8, false));
            }
            let (fence, _) = parked.push(false).unwrap();
            let done = fence::m5_render_stamp(read(&ta), read(&fs), u64::from(at));
            assert_eq!(parked.retire_hardirq(done, 0), 0);
            assert_eq!(parked.retire_hardirq(u64::from(read(&fs) >> 8), 0), 0);
            assert!(!shim::fence_is_signaled(fence.raw()));
            assert_eq!(parked.retire_hardirq(u64::from(at.wrapping_add(1) & 0xff_ffff), 0), 1);
        }
    }
    /// What others keep of a queue, its render marks, WorkNode leases and firmware waits, goes by
    /// its own stamps and fences, which a park leaves as they are.
    #[test]
    fn test_parked_queue_settles_for_others() {
        let slot =
            Arc::pin_init(StampSlot::new_with_base(1, 40, core::ptr::null_mut()), GFP_KERNEL)
                .unwrap();
        let (comp, retired) = (1u32.to_le(), || [slot.retired_lockless(), u64::MAX]);
        let (mut log, mut wns) = (RenderLog::new().unwrap(), crate::vm::WnTable::new());
        let (mut waits, mut wn_next) = (FwWaits::new(), 0x40u32);
        /* One render before the park and one after it, on a graph that is far behind. */
        for seq in [1u64, 2] {
            let (fence, stamp) = slot.push(false).unwrap();
            log.note(RenderMark { seq, kick: seq * 0x100, stamp, pair: 0, initbm: false });
            let (idx, _) = wns.claim_for(1, &mut wn_next).unwrap();
            wns.set_lease_for_test(idx, crate::vm::WnLease {
                slot: core::ptr::from_ref(&*slot), stamp, comp: core::ptr::from_ref(&comp),
                min_comp: 1, open: false,
            });
            fence::export_source(&fence, fence::FwSource {
                qid: 70, ts: seq, render: true, vm: 7, gen: 1, has_host_ts: false,
            });
            assert!(waits.adopt(&fence, 7, false));
            let (other, _) = wns.claim_for(1, &mut wn_next).unwrap();
            assert!(wns.has_lease_for_test(idx) && waits.settled(true, 0, 1));
            assert!(waits.has_pending());
            assert_eq!(log.latest_pair(seq, retired()), Some(0));

            assert_eq!(slot.retire_hardirq(stamp, 1), 1);
            assert!(carry_stamp(&slot, 7, &[]));
            wns.release(other);
            let (other, _) = wns.claim_for(1, &mut wn_next).unwrap();
            wns.release(other);
            assert!(!wns.has_lease_for_test(idx) && waits.settled(true, 0, 1));
            assert!(!waits.has_pending());
            assert_eq!(log.latest_pair(seq, retired()), None);
        }
    }
    #[test]
    fn test_context_gives_back_qids() {
        let qids = CtxQids::new();
        for qid in [40, 64, 65, u32::MAX] { qids.note(qid); }
        let all = (1u128 << 40) | (1 << 64) | (1 << 65);
        assert_eq!((qids.named(), qids.held()), (all, all));
        /* Another context's work on a QID given back is not this context's own, but the QID's
         * record may still name its page. */
        for qid in [64, 65, u32::MAX] { qids.give_back(qid); }
        assert_eq!((qids.named(), qids.held()), (all, 1 << 40));
        qids.note(65);
        assert_eq!((qids.named(), qids.held()), (all, (1 << 40) | (1 << 65)));
    }
    #[test]
    fn test_kill_waits_for_the_next_owner_of_a_qid() {
        let bit = |qid: u32| 1u128 << qid;
        let masks = crate::fw::QuarantinedKillMasks {
            ignore_slots: bit(40) | bit(64) | bit(65), before: 10, ..Default::default()
        };
        /* A graph in quarantine that is done, or whose own kill is held, doesn't hold a kill. */
        for qids in [bit(40), bit(64) | bit(65), bit(65)] {
            assert!(masks.skips(0, qids, 9));
            /* Such a graph gave its QIDs back since, and their next owner runs. */
            for reg_gen in [10, 11] { assert!(!masks.skips(0, qids, reg_gen)); }
        }
        assert!(!masks.skips(0, bit(41), 9));
        /* The context's own list is read with the slots locked, so it holds for every slot. */
        for reg_gen in [9, 10] {
            assert!(masks.skips(bit(41), bit(41), reg_gen));
            assert!(masks.skips(bit(67), bit(66) | bit(67), reg_gen));
        }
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
        let (saved, ts_pending) = collect_non_m5_render_producers(
            &comp_slot, None, &fw_waits, &rend_slot, false, s_rend,
            Some(local_comp.clone()), None,
        );
        assert!(!ts_pending);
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
        let (saved2, ts_pending2) = collect_non_m5_render_producers(
            &comp_slot, None, &fw_waits2, &rend_slot, false, s_rend2, None, None,
        );
        assert!(!ts_pending2);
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
        let (saved3, ts_pending3) = collect_non_m5_render_producers(
            &comp_slot, Some(&other_slot), &fw_waits3, &rend_slot, true, s_rend3,
            None, Some(s_other),
        );
        assert!(!ts_pending3);
        assert_eq!(saved3[0].as_ref().map(|f| f.raw()), Some(foreign3.raw()));
        assert_eq!(saved3[1].as_ref().map(|f| f.raw()), Some(other_f.raw()));

        let (local_comp2, _) = comp_slot.push(true).unwrap();
        let (rend_f4, s_rend4) = rend_slot.push(false).unwrap();
        let (saved4, ts_pending4) = collect_non_m5_render_producers(
            &comp_slot, Some(&other_slot), &fw_waits3, &rend_slot, true, s_rend4,
            Some(local_comp2.clone()), Some(s_other),
        );
        assert!(!ts_pending4);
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
    #[test]
    fn test_m5_dep_same_pair() {
        let mark = |seq: u64, pair: u8| RenderMark {
            seq,
            kick: seq * 0x100,
            stamp: seq,
            pair,
            initbm: false,
        };
        let live_all = [0u64; RENDER_PAIRS_MAX];
        let mut log = RenderLog::new().expect("render log");
        assert_eq!(log.latest_pair(0, live_all), None);
        assert_eq!(log.latest_pair(1, live_all), None);
        log.note(mark(10, 0));
        log.note(mark(12, 1));
        log.note(mark(15, 0));
        assert_eq!(log.latest_pair(0, live_all), None);
        assert_eq!(log.latest_pair(9, live_all), None);
        assert_eq!(log.latest_pair(10, live_all), Some(0));
        assert_eq!(log.latest_pair(11, live_all), Some(0));
        assert_eq!(log.latest_pair(12, live_all), Some(1));
        assert_eq!(log.latest_pair(14, live_all), Some(1));
        assert_eq!(log.latest_pair(15, live_all), Some(0));
        assert_eq!(log.latest_pair(20, live_all), Some(0));
        // Retired newest mark is skipped in favor of the newest still-live mark;
        // once the entire prefix retires, latest_pair returns None.
        assert_eq!(log.latest_pair(12, [0, 12]), Some(0));
        assert_eq!(log.latest_pair(12, [10, 12]), None);
        assert_eq!(log.latest_pair(15, [15, 0]), Some(1));
        assert_eq!(log.latest_pair(15, [15, 12]), None);
        log.clear_pair(0);
        assert_eq!(log.latest_pair(10, live_all), None);
        assert_eq!(log.latest_pair(12, live_all), Some(1));

        let mut wrap_log = RenderLog::new().expect("wrap render log");
        let total = (RENDER_LOG as u64) + 12;
        for s in 1..=total {
            wrap_log.note(mark(s, (s & 1) as u8));
        }
        assert_eq!(wrap_log.latest_pair(12, live_all), None);
        assert_eq!(wrap_log.latest_pair(13, live_all), Some(1));
        assert_eq!(wrap_log.latest_pair(total, live_all), Some((total & 1) as usize));

        let d = render_depth(true, 2);
        assert_eq!(d, 32);
        let mk = |rseq: u64, ta_prior: u64, frag_prior: u64, att: Option<u64>| {
            let mut c = DecodedCmd::zeroed();
            c.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
            c.rseq = rseq;
            c.render.ta_prior_render = ta_prior;
            c.render.frag_prior_render = frag_prior;
            if let Some(a) = att {
                c.attachments.ranges[0] = (a, a + 0x1000);
                c.attachments.count = 1;
            }
            c
        };

        // Sustained pair 0 (in_flight 2..=d-1) with idle pair 1:
        // non-M5 flips to pair 1 once in_flight > RENDER_SIBLING_BACKLOG;
        // M5 keeps dependent renders on pair 0, keeping other_busy == false
        // so promote_frag_compute_to_ta stays false.
        let mut dep_log = RenderLog::new().expect("dep log");
        dep_log.note(mark(10, 0));
        let sustained = [(2usize, 10u64, true), (0usize, 9u64, true)];
        let near_full = [(d - 1, 10u64, true), (0usize, 9u64, true)];
        let dep_frag = mk(11, 0, 1, Some(0x10_0000));
        let dep_no_att = mk(11, 0, 1, None);
        let dep_both = mk(11, 1, 1, Some(0x10_0000));
        let dep_ta = mk(11, 1, 0, Some(0x10_0000));
        assert_eq!(m5_dep_render_join(false, &dep_log, live_all, &dep_frag, None), None);
        assert_eq!(m5_dep_render_join(false, &dep_log, live_all, &dep_frag, Some(1)), Some(1));
        assert_eq!(render_pair(&sustained, d, None, false), 1);
        for dep in [&dep_frag, &dep_no_att, &dep_both, &dep_ta] {
            let join = m5_dep_render_join(true, &dep_log, live_all, dep, None);
            assert_eq!(join, Some(0));
            assert_eq!(render_pair(&sustained, d, join, false), 0);
            assert_eq!(render_pair(&near_full, d, join, false), 0);
        }
        // Pair 1 stayed idle (other_busy == false): fragment compute waits are not promoted to TA.
        let other_busy_stayed = sustained[1].0 > 0;
        assert!(!other_busy_stayed);
        assert!(!promote_frag_compute_to_ta(true, 2, other_busy_stayed));
        assert!(promote_frag_compute_to_ta(true, 2, true));

        // Capacity saturation at render_depth falls back cleanly to sibling pair 1, and a
        // subsequent render depending on that overflowed render stays on pair 1. When both
        // pairs are full or only one pair is usable, render_pair falls back without starvation.
        let full = [(d, 10u64, true), (0usize, 9u64, true)];
        let overflow_pair = render_pair(&full, d, Some(0), false);
        assert_eq!(overflow_pair, 1);
        let both_full = [(d, 10u64, true), (d, 11u64, true)];
        assert_eq!(render_pair(&both_full, d, Some(0), false), 0);
        assert_eq!(render_pair(&full[..1], d, Some(1), false), 0);
        dep_log.note(mark(11, overflow_pair as u8));
        let after_overflow = mk(12, 0, 1, Some(0x20_0000));
        assert_eq!(m5_dep_render_join(true, &dep_log, live_all, &after_overflow, None), Some(1));
        assert_eq!(render_pair(&[(d, 10u64, true), (1usize, 11u64, true)], d, Some(1), false), 1);

        // Retired newest mark on pair 1 (render 11 retired, render 10 still live on pair 0):
        // dependent render 12 (frag_prior = 1, target = 11) joins live pair 0 instead of
        // moving to idle pair 1; once both retire, join returns None for normal placement.
        let retired_p1 = [0u64, 11u64];
        let retired_both = [10u64, 11u64];
        assert_eq!(m5_dep_render_join(true, &dep_log, retired_p1, &after_overflow, None), Some(0));
        assert_eq!(
            render_pair(&[(1usize, 10u64, true), (0usize, 11u64, true)], d, Some(0), false),
            0,
        );
        assert_eq!(m5_dep_render_join(true, &dep_log, retired_both, &after_overflow, None), None);

        // back > 1 (target = 11 on pair 1) steers to pair 1 while still giving live attachment
        // overlap priority; truly independent (ta == 0 && frag == 0) returns None on M5 too.
        dep_log.note(mark(12, 0));
        let dep_frag_back2 = mk(13, 0, 2, Some(0x20_0000));
        let dep_ta_back2 = mk(13, 2, 0, Some(0x20_0000));
        let indep = mk(13, 0, 0, Some(0x30_0000));
        assert_eq!(m5_dep_render_join(true, &dep_log, live_all, &dep_frag_back2, None), Some(1));
        assert_eq!(m5_dep_render_join(true, &dep_log, live_all, &dep_ta_back2, None), Some(1));
        assert_eq!(m5_dep_render_join(true, &dep_log, live_all, &dep_frag_back2, Some(0)), Some(0));
        assert_eq!(m5_dep_render_join(false, &dep_log, live_all, &dep_frag_back2, None), None);
        assert_eq!(m5_dep_render_join(true, &dep_log, live_all, &indep, None), None);
        assert_eq!(m5_dep_render_join(true, &dep_log, live_all, &indep, Some(0)), Some(0));
        assert_eq!(
            render_pair(
                &sustained,
                d,
                m5_dep_render_join(true, &dep_log, live_all, &indep, None),
                false,
            ),
            1,
        );

        // Shared-prefix dependent burst (prior = 1 + i after rseq = 10):
        // when prefix rseq = 10 is still live, non-M5 spreads [0, 1, 0, 1, 0, 1] while M5
        // keeps all on pair 0; when prefix rseq = 10 has already retired, M5 spreads too.
        let mut burst = KVec::new();
        for i in 0..6u64 {
            assert!(
                burst.push(mk(11 + i, 0, 1 + i, Some(0x10_0000 + i * 0x10000)), GFP_KERNEL).is_ok()
            );
        }
        for (is_m5, retired, want_picked, want_counts) in [
            (false, live_all, [0, 1, 0, 1, 0, 1], (3usize, 3usize)),
            (true, live_all, [0, 0, 0, 0, 0, 0], (6usize, 0usize)),
            (true, [10u64, 0u64], [0, 1, 0, 1, 0, 1], (3usize, 3usize)),
        ] {
            let mut b_log = RenderLog::new().expect("burst log");
            b_log.note(mark(10, 0));
            let (mut bpairs, mut bseq, mut picked) = ([(0usize, 0u64, true); 2], 0u64, [0usize; 6]);
            for ci in 0..6usize {
                let is_burst = independent_render_burst(&burst, ci);
                assert!(is_burst);
                let join = m5_dep_render_join(is_m5, &b_log, retired, &burst[ci], None);
                let p = render_pair(&bpairs, d, join, is_burst);
                picked[ci] = p;
                bseq += 1;
                bpairs[p].0 += 1;
                bpairs[p].1 = bseq;
                b_log.note(mark(burst[ci].rseq, p as u8));
            }
            assert_eq!(picked, want_picked);
            assert_eq!((bpairs[0].0, bpairs[1].0), want_counts);
        }

        // Truly independent burst (ta == 0 && frag == 0) spreads across pairs 0 and 1 on M5.
        let mut indep_burst = KVec::new();
        for i in 0..6u64 {
            assert!(
                indep_burst
                    .push(mk(11 + i, 0, 0, Some(0x40_0000 + i * 0x10000)), GFP_KERNEL)
                    .is_ok()
            );
        }
        let mut i_log = RenderLog::new().expect("indep log");
        i_log.note(mark(10, 0));
        let (mut ipairs, mut iseq, mut picked) = ([(0usize, 0u64, true); 2], 0u64, [0usize; 6]);
        for ci in 0..6usize {
            let is_burst = independent_render_burst(&indep_burst, ci);
            assert!(is_burst);
            let join = m5_dep_render_join(true, &i_log, live_all, &indep_burst[ci], None);
            assert_eq!(join, None);
            let p = render_pair(&ipairs, d, join, is_burst);
            picked[ci] = p;
            iseq += 1;
            ipairs[p].0 += 1;
            ipairs[p].1 = iseq;
            i_log.note(mark(indep_burst[ci].rseq, p as u8));
        }
        assert_eq!(picked, [0, 1, 0, 1, 0, 1]);
        assert_eq!((ipairs[0].0, ipairs[1].0), (3, 3));

        // m5_same_pair_order keeps TA-over-3D overlap (ta_wait_ts == None, class 1, aux == 0)
        // across deep same-pair dependent chains, and gates TA when ta_prior_render != 0.
        for ord in 1u64..(d as u64) {
            let prev_ts = ord * 0x10;
            let f_ord = m5_same_pair_order(
                ord, prev_ts, true, 0, 1, false, Through::Nothing, Through::Newest, 0,
            );
            assert_eq!(f_ord.ta_wait_ts, None);
            assert!(f_ord.skip_same_pair_hazard_ta);
            assert_eq!(f_ord.fs_parent_class, 1);
            assert_eq!(f_ord.fs_aux_control, 0);
        }
        let ta_ord = m5_same_pair_order(
            5, 0x50, true, 1, 1, false, Through::Newest, Through::Newest, 0,
        );
        assert_eq!(ta_ord.ta_wait_ts, Some(0x50));
        assert_eq!(ta_ord.fs_parent_class, 1);
        assert_eq!(ta_ord.fs_aux_control, 0);
        let ta_only = m5_same_pair_order(
            5, 0x50, true, 1, 0, false, Through::Newest, Through::Nothing, 0,
        );
        assert_eq!(ta_only.ta_wait_ts, Some(0x50));
        assert_eq!(ta_only.fs_parent_class, 1);
        assert_eq!(ta_only.fs_aux_control, 0);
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
    #[test]
    fn test_timeline_node_opt_with_attach() {
        let hal200_spec = crate::chip::lookup_by_id(0x6041).unwrap();
        let m5_spec = crate::chip::lookup_by_id(0x6050).unwrap();
        assert!(!Queue::needs_timeline_inner_chain(hal200_spec));
        assert!(Queue::needs_timeline_inner_chain(m5_spec));

        let timeline = SyncObj::new_kunit().unwrap();
        let mut completed_no_chain = 0u64;
        // SAFETY: `&raw mut completed_no_chain` outlives `ptl_no_chain` until `detach()`.
        let ptl_no_chain =
            unsafe { shim::ProgressTimeline::new(&raw mut completed_no_chain) }.unwrap();
        let mut outputs_hal200 = KickOutputs::default();
        outputs_hal200.stack[0] = Some((
            timeline.clone(),
            uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_CUMULATIVE,
            1,
            Some(FenceChain::new().unwrap()),
        ));
        outputs_hal200.len = 1;
        outputs_hal200.anchor = Some(OutputAnchor {
            index: 0,
            scope: None,
            anchor_out: None,
            tl_node: Some(
                shim::TimelineNode::new_opt(Queue::needs_timeline_inner_chain(hal200_spec))
                    .unwrap(),
            ),
        });
        assert!(outputs_hal200
            .attach(shim::fence_stub(), Some(&ptl_no_chain), false, false, None)
            .is_ok());
        let head1 = timeline.fence_get().unwrap();
        assert!(ptl_no_chain.scope_prev(&head1).is_none());
        ptl_no_chain.detach();
        assert_eq!(completed_no_chain, 1);

        // M5 n == 0 kick: `prepare_outputs` allocates `TimelineNode::new_opt(true)` while
        // `kick_outputs` passes `track_waiters = false` because no real hardware leaves exist.
        let mut completed_m5_empty = 0u64;
        // SAFETY: `&raw mut completed_m5_empty` outlives `ptl_m5` until `detach()`.
        let ptl_m5 = unsafe { shim::ProgressTimeline::new(&raw mut completed_m5_empty) }.unwrap();
        let mut outputs_m5 = KickOutputs::default();
        outputs_m5.stack[0] = Some((
            timeline.clone(),
            uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_CUMULATIVE,
            2,
            Some(FenceChain::new().unwrap()),
        ));
        outputs_m5.len = 1;
        outputs_m5.anchor = Some(OutputAnchor {
            index: 0,
            scope: None,
            anchor_out: Some(shim::OutFence::new().unwrap()),
            tl_node: Some(
                shim::TimelineNode::new_opt(Queue::needs_timeline_inner_chain(m5_spec)).unwrap(),
            ),
        });
        assert!(outputs_m5
            .attach(shim::fence_stub(), Some(&ptl_m5), false, false, None)
            .is_ok());
        let head2 = timeline.fence_get().unwrap();
        assert!(ptl_m5.scope_prev(&head2).is_some());
        ptl_m5.detach();
        assert_eq!(completed_m5_empty, 2);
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
        // HAL200 (J700 MacBook Neo): 32 base TVB blocks (4 MiB), 36 x 64 KiB target records
        // (2.25 MiB), 36 x 96 KiB state slots (3.375 MiB), 512 KiB default TPC.
        let g17p_pb = cmd::PbLayout::new(false, 8 << 30);
        let g17p_r = SksmRenderLayout::new(g17p_pb, 0);
        assert_eq!(g17p_r.tvb_geometry(), (32, 0x20000, 0x28000));
        assert_eq!(g17p_r.tvb_bytes(), 4 << 20);
        assert_eq!(g17p_r.target_bytes(), 512 << 10);
        assert_eq!(g17p_r.range(RendObj::TargetRec).1, 36 * 0x1_0000);
        assert_eq!(g17p_r.pinned_bytes(), 57_632 * 1024);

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
    fn test_g17p_render_slots_match_pb_scratch_and_retained() {
        let slots = sksm_render_slots(false);
        assert_eq!(slots, SKSM_G17P_PB_SCRATCH_SLOTS);
        assert_eq!(render_depth(false, 1), slots);
        assert_eq!(render_depth(false, 2), 32);
        assert_eq!(RETAINED[RETAINED_RENDER], slots);
        assert_eq!(
            crate::target::Growth {
                stride: Some(DEFAULT_RECORD_STRIDE),
                geometry: None,
            }
            .bytes_with(false, true),
            (slots as u64) * DEFAULT_RECORD_STRIDE
        );

        let pb_layout = cmd::PbLayout::new_for(false, 24 << 30, true).with_wide_render_pool(true);
        let lay = SksmRenderLayout::new_for_compact_hal(pb_layout, false, true, false, 0);
        let (scratch_gva, _) = lay.range(RendObj::PbScratch);
        let (metrics_gva, _) = lay.range(RendObj::Metrics);
        let (desc_gva, desc_bytes) = lay.range(RendObj::Descriptors);
        let (ta_gva, _) = lay.range(RendObj::TaKickRing);
        assert_eq!(desc_bytes, (slots as u64) * (SKSM_RENDER_DESC_STRIDE as u64));
        assert!(desc_gva + desc_bytes <= ta_gva + crate::target::G17P_WIDE_RENDER_CTRL_STRIDE);

        let non_wide = SksmRenderLayout::new(cmd::PbLayout::new(false, 8 << 30), 0);
        let (nw_desc_gva, nw_desc_bytes) = non_wide.range(RendObj::Descriptors);
        let (nw_pool_gva, nw_pool_bytes) = non_wide.range(RendObj::Pool);
        assert!(nw_pool_bytes > 0 && nw_desc_gva + nw_desc_bytes <= nw_pool_gva);

        let mut pb_buf = KVVec::new();
        pb_buf.resize(pb_layout.bytes(), 0u8, GFP_KERNEL).unwrap();
        let (tvb_blocks, _, tvb_stride) = lay.tvb_geometry();
        let tvb_gva = lay.range(RendObj::Tvb).0;
        let mut block_gvas = [0u64; 48];
        for (i, bva) in block_gvas.iter_mut().take(tvb_blocks).enumerate() {
            *bva = tvb_gva + (i as u64) * tvb_stride;
        }
        cmd::encode_sksm_pb_graph(
            &mut pb_buf,
            pb_layout,
            0xffff_fe00_1000_0000,
            lay.range(RendObj::PbPageList).0,
            metrics_gva,
            0xffff_fe00_2000_0000,
            &block_gvas[..tvb_blocks],
            scratch_gva,
            lay.range(RendObj::PbDiscard).0,
            2,
        );

        // Scene 0 stays unallocated (`generation == 0`); slots 0..36 map to scenes 1..=36.
        let scene0_gen = u64::from_le_bytes(pb_buf[0x3804c..0x38054].try_into().unwrap());
        assert_eq!(scene0_gen, 0);

        let mut seen_scratch = [false; SKSM_G17P_PB_SCRATCH_SLOTS];
        let mut seen_metric = [0u64; SKSM_G17P_PB_SCRATCH_SLOTS];
        let mut seen_retained = [false; SKSM_G17P_PB_SCRATCH_SLOTS];
        let scratch_base = scratch_gva - 0x10_0000_0000;
        for rslot in 0..slots {
            let scene_idx = SKSM_PB_FIRST_SCENE + rslot;
            assert!(scene_idx > 0 && scene_idx < SKSM_PB_SCENES);
            let (pm_scratch, pm_metric) = cmd::sksm_scene_registers(
                false,
                scene_idx,
                scratch_gva,
                metrics_gva,
                SKSM_G17P_PB_SCRATCH_SLOTS,
                0x20,
                4,
            );
            let scene_off = 0x38000 + scene_idx * cmd::SKSM_PB_SCENE_BYTES;
            let pb_scene_metric = u64::from_le_bytes(
                pb_buf[scene_off..scene_off + 0x08].try_into().unwrap(),
            );
            assert_eq!(pb_scene_metric, metrics_gva + (scene_idx * 4) as u64);
            let pb_scene_scratch = u64::from_le_bytes(
                pb_buf[scene_off + 0x28..scene_off + 0x30].try_into().unwrap(),
            );
            assert_eq!(pm_scratch, pb_scene_scratch);
            let idx = ((pm_scratch - scratch_base) / 0x20) as usize;
            assert!(idx < SKSM_G17P_PB_SCRATCH_SLOTS && !seen_scratch[idx]);
            seen_scratch[idx] = true;
            assert!(!seen_metric[..rslot].contains(&pm_metric));
            seen_metric[rslot] = pm_metric;
            let ret_idx = retained_index(RETAINED_RENDER, (rslot + 1) as u64);
            assert!(ret_idx < slots && !seen_retained[ret_idx]);
            seen_retained[ret_idx] = true;
        }
        assert!(seen_scratch.iter().all(|&s| s));
        assert!(seen_retained.iter().all(|&s| s));
        // Slot 35 (scene 36) wraps cleanly onto scratch slot 0 without touching scene 0.
        assert_eq!(
            cmd::sksm_scene_registers(
                false,
                SKSM_PB_FIRST_SCENE + 35,
                scratch_gva,
                metrics_gva,
                SKSM_G17P_PB_SCRATCH_SLOTS,
                0x20,
                4,
            )
            .0,
            scratch_base
        );
        // Dual-pair sibling retained ring stays 32-deep with zero collisions.
        let mut seen_sib = [false; 32];
        for i in 0..32usize {
            let idx = retained_index(RETAINED_SIBLING, (i + 1) as u64);
            assert!(idx < 32 && !seen_sib[idx]);
            seen_sib[idx] = true;
        }
        assert!(seen_sib.iter().all(|&s| s));

        // Dual-pair HAL200 (`render_pairs == 2`) uses admission depth 32 (floor 16, backlog
        // threshold > 32, window-full edge guard `31 + 1 >= 32` reachable), while single-pair
        // G17P (`render_pairs == 1`) uses admission depth 36 (floor 18, edge guard `35 + 1 >= 36`).
        assert!(!submit_sksm::sksm_render_ta_notify(false, 2, 8, 16, 16, 0));
        assert!(submit_sksm::sksm_render_ta_notify(false, 2, 8, 16, 17, 0));
        assert!(submit_sksm::sksm_render_ta_notify(false, 2, 8, 30, 2, 3));
        assert!(submit_sksm::sksm_render_ta_notify(false, 2, 9, 31, 17, 0));

        assert!(!submit_sksm::sksm_render_ta_notify(false, 1, 8, 16, 17, 0));
        assert!(!submit_sksm::sksm_render_ta_notify(false, 1, 8, 18, 18, 0));
        assert!(submit_sksm::sksm_render_ta_notify(false, 1, 8, 18, 19, 0));
        assert!(!submit_sksm::sksm_render_ta_notify(false, 1, 9, 31, 19, 0));
        assert!(submit_sksm::sksm_render_ta_notify(false, 1, 9, 35, 19, 0));
        assert!(submit_sksm::sksm_render_ta_notify(true, 2, 9, 1, 1, 0));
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

    #[test]
    fn test_sksm_wn_share_backlog() {
        assert_eq!(backlog_wn_batch_cap(true, LANE_RENDER, 1), 8);
        assert_eq!(backlog_wn_batch_cap(true, LANE_RENDER, 2), 16);
        assert_eq!(backlog_wn_batch_cap(true, LANE_RENDER, 4), BACKLOG_WN_BATCH_CAP);
        assert_eq!(backlog_wn_batch_cap(true, LANE_COMPUTE, 2), 8);
        assert_eq!(backlog_wn_batch_cap(false, LANE_RENDER, 1), 4);
        assert_eq!(backlog_wn_batch_cap(false, LANE_RENDER, 2), 8);
        assert_eq!(backlog_wn_batch_cap(false, LANE_COMPUTE, 2), 4);

        // Chaining gate closes on every required boundary: replay, ts_writes, doorbell already
        // flushed, outputs (host timestamps), untaken fw_waits, batch cap, zero cap, or empty.
        assert!(backlog_wn_chain_allowed(false, false, true, false, false, 0, 8, true));
        assert!(!backlog_wn_chain_allowed(true, false, true, false, false, 0, 8, true));
        assert!(!backlog_wn_chain_allowed(false, true, true, false, false, 0, 8, true));
        assert!(!backlog_wn_chain_allowed(false, false, false, false, false, 0, 8, true));
        assert!(!backlog_wn_chain_allowed(false, false, true, true, false, 0, 8, true));
        assert!(!backlog_wn_chain_allowed(false, false, true, false, true, 0, 8, true));
        assert!(!backlog_wn_chain_allowed(false, false, true, false, false, 7, 8, true));
        assert!(!backlog_wn_chain_allowed(false, false, true, false, false, 0, 0, true));
        assert!(!backlog_wn_chain_allowed(false, false, true, false, false, 0, 8, false));

        // Simulate 20 consecutive single-render backlog items on the same M5 context using real
        // WnTable, WnWords, StampSlot, and completion counters, verifying:
        // 1. 20 renders consume 3 WNs on 1 pair (and 4 WNs across 2 alternating pairs) instead of 20.
        // 2. Open WnShare closes before doorbell flush and on context/rgen/output/query boundaries.
        // 3. Zero premature WN recycling while open OR while stamp/comp are incomplete.
        // 4. Per-context non-wrapping 64-word window is preserved when extending/reclaiming leases.
        let mut table = crate::vm::WnTable::new();
        let ctx_words = WnWords::new();
        let slot = Arc::pin_init(StampSlot::new(45, core::ptr::null_mut()), GFP_KERNEL).unwrap();
        let comps: [AtomicU32; crate::vm::SKSM_WN_COUNT] =
            [const { AtomicU32::new(0) }; crate::vm::SKSM_WN_COUNT];
        let limit = wn_batch_limit(true);
        assert_eq!(limit, 8);

        struct SimShare {
            idx: usize,
            rgen: u64,
            ctx_va: u64,
            len: usize,
            kicks: u32,
            outputs: bool,
        }

        let mut open: Option<SimShare> = None;
        let mut wns_claimed = 0usize;
        let mut last_stamps = [0u64; crate::vm::SKSM_WN_COUNT];
        let mut min_comps = [0u32; crate::vm::SKSM_WN_COUNT];
        let mut claimed_idxs = KVec::new();
        assert!(claimed_idxs.reserve(8, GFP_KERNEL).is_ok());

        let cap = backlog_wn_batch_cap(true, LANE_RENDER, 1);
        let mut batch_len = 0usize;
        let mut db_rings = 0usize;

        for i in 0..20usize {
            let (_f, stamp) = slot.push(false).unwrap();
            let reuse = open.take().filter(|s| {
                s.rgen == 1
                    && s.ctx_va == 0x1000
                    && !wn_split_before(s.len, limit, s.outputs, false)
            });
            if let Some(mut s) = reuse {
                s.len += 1;
                s.kicks += RENDER_WN_KICKS;
                table.extend_lease_for_test(s.idx, stamp, s.kicks);
                last_stamps[s.idx] = stamp;
                min_comps[s.idx] = s.kicks;
                open = Some(s);
            } else {
                let (idx, _word) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
                comps[idx].store(0, Ordering::Release);
                table.set_lease_for_test(
                    idx,
                    crate::vm::WnLease {
                        slot: core::ptr::from_ref(&*slot),
                        stamp,
                        comp: comps[idx].as_ptr().cast_const(),
                        min_comp: RENDER_WN_KICKS,
                        open: true,
                    },
                );
                last_stamps[idx] = stamp;
                min_comps[idx] = RENDER_WN_KICKS;
                assert!(claimed_idxs.push(idx, GFP_KERNEL).is_ok());
                wns_claimed += 1;
                open = Some(SimShare {
                    idx,
                    rgen: 1,
                    ctx_va: 0x1000,
                    len: 1,
                    kicks: RENDER_WN_KICKS,
                    outputs: false,
                });
            }

            let more = i + 1 < 20;
            if !backlog_wn_chain_allowed(false, false, true, false, false, batch_len, cap, more) {
                // Close open WnShare BEFORE doorbell flush.
                if let Some(s) = open.take() {
                    assert!(table.lease_open_for_test(s.idx));
                    table.close_lease_for_test(s.idx);
                    assert!(!table.lease_open_for_test(s.idx));
                }
                db_rings += 1;
                batch_len = 0;
            } else {
                batch_len += 1;
            }
        }

        // 20 consecutive renders consumed 3 WNs and 3 doorbell flushes instead of 20.
        assert_eq!(wns_claimed, 3);
        assert_eq!(db_rings, 3);
        assert!(open.is_none());
        assert_eq!(table.claimed_count_for_test(), 3);

        // Verify zero premature recycling:
        // 1) Even if stamps retire, comp < min_comp keeps all 3 WNs claimed.
        let idx0 = claimed_idxs[0];
        let idx1 = claimed_idxs[1];
        let idx2 = claimed_idxs[2];
        assert_eq!(slot.retire_hardirq(last_stamps[idx0], 1), 8);
        comps[idx0].store((min_comps[idx0] - 1).to_le(), Ordering::Release);
        let (probe_idx, _) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
        assert!(table.is_claimed_for_test(idx0));
        table.release(probe_idx);

        // 2) Once BOTH stamp retired AND comp == min_comp, idx0 is safely reclaimed.
        comps[idx0].store(min_comps[idx0].to_le(), Ordering::Release);
        let (probe_idx2, _) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
        assert!(!table.is_claimed_for_test(idx0));
        assert!(table.is_claimed_for_test(idx1));
        assert!(table.is_claimed_for_test(idx2));
        table.release(probe_idx2);

        // 3) While a lease is STILL open (open == true), even stamp retired + comp >= min_comp
        //    MUST NOT reclaim it (prevents premature reuse while sharing).
        let (_f_open, st_open) = slot.push(false).unwrap();
        let (open_idx, _) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
        comps[open_idx].store(RENDER_WN_KICKS.to_le(), Ordering::Release);
        table.set_lease_for_test(
            open_idx,
            crate::vm::WnLease {
                slot: core::ptr::from_ref(&*slot),
                stamp: st_open,
                comp: comps[open_idx].as_ptr().cast_const(),
                min_comp: RENDER_WN_KICKS,
                open: true,
            },
        );
        assert_eq!(slot.retire_hardirq(st_open, 2), 13);
        let (probe_idx3, _) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
        assert!(table.is_claimed_for_test(open_idx));
        table.release(probe_idx3);

        // Closing the lease allows immediate clean reclamation on next claim.
        table.close_lease_for_test(open_idx);
        comps[idx1].store(min_comps[idx1].to_le(), Ordering::Release);
        comps[idx2].store(min_comps[idx2].to_le(), Ordering::Release);
        let (probe_idx4, _) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
        assert!(!table.is_claimed_for_test(open_idx));
        assert!(!table.is_claimed_for_test(idx1));
        assert!(!table.is_claimed_for_test(idx2));
        table.release(probe_idx4);
        assert_eq!(table.claimed_count_for_test(), 0);

        // 4) Dual-pair alternating render batching: 20 renders across 2 pairs with cap 16
        //    consume 4 WNs (2 per batch) and 2 doorbell flushes.
        let mut pair_open: [Option<SimShare>; 2] = [None, None];
        let mut pair_claimed = 0usize;
        let mut pair_rings = 0usize;
        let mut pair_batch = 0usize;
        let pair_cap = backlog_wn_batch_cap(true, LANE_RENDER, 2);
        assert_eq!(pair_cap, 16);
        let mut pair_idxs = KVec::new();
        assert!(pair_idxs.reserve(8, GFP_KERNEL).is_ok());

        for i in 0..20usize {
            let p = i & 1;
            let ctx_va = if p == 0 { 0x2000 } else { 0x3000 };
            let (_f, stamp) = slot.push(false).unwrap();
            let reuse = pair_open[p].take().filter(|s| {
                s.rgen == 1
                    && s.ctx_va == ctx_va
                    && !wn_split_before(s.len, limit, s.outputs, false)
            });
            if let Some(mut s) = reuse {
                s.len += 1;
                s.kicks += RENDER_WN_KICKS;
                table.extend_lease_for_test(s.idx, stamp, s.kicks);
                last_stamps[s.idx] = stamp;
                min_comps[s.idx] = s.kicks;
                pair_open[p] = Some(s);
            } else {
                let (idx, _word) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
                comps[idx].store(0, Ordering::Release);
                table.set_lease_for_test(
                    idx,
                    crate::vm::WnLease {
                        slot: core::ptr::from_ref(&*slot),
                        stamp,
                        comp: comps[idx].as_ptr().cast_const(),
                        min_comp: RENDER_WN_KICKS,
                        open: true,
                    },
                );
                last_stamps[idx] = stamp;
                min_comps[idx] = RENDER_WN_KICKS;
                assert!(pair_idxs.push(idx, GFP_KERNEL).is_ok());
                pair_claimed += 1;
                pair_open[p] = Some(SimShare {
                    idx,
                    rgen: 1,
                    ctx_va,
                    len: 1,
                    kicks: RENDER_WN_KICKS,
                    outputs: false,
                });
            }
            let more = i + 1 < 20;
            if !backlog_wn_chain_allowed(false, false, true, false, false, pair_batch, pair_cap, more)
            {
                for s in pair_open.iter_mut() {
                    if let Some(open_s) = s.take() {
                        table.close_lease_for_test(open_s.idx);
                    }
                }
                pair_rings += 1;
                pair_batch = 0;
            } else {
                pair_batch += 1;
            }
        }
        assert_eq!(pair_claimed, 4);
        assert_eq!(pair_rings, 2);
        let mut max_stamp = 0u64;
        for &idx in pair_idxs.iter() {
            max_stamp = max_stamp.max(last_stamps[idx]);
            comps[idx].store(min_comps[idx].to_le(), Ordering::Release);
        }
        assert_eq!(slot.retire_hardirq(max_stamp, 3), 20);
        let (probe_idx5, _) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
        table.release(probe_idx5);
        assert_eq!(table.claimed_count_for_test(), 0);

        // 5) Boundary checks: outputs (timestamps), query_access, and batch limit all split.
        assert!(wn_split_before(1, limit, true, false));
        assert!(wn_split_before(1, limit, false, true));
        assert!(wn_split_before(limit, limit, false, false));
        assert!(!wn_split_before(limit - 1, limit, false, false));
    }

    #[test]
    fn test_sksm_wn_close_on_doorbell_rings_and_fast_claim() {
        // 1) DeferredDoorbell ring counter and post-submit SharedWn close predicate cover:
        //    - deferred publish (stays open)
        //    - immediate publish with defer=false or hold=None (closes)
        //    - internal publish() flush on priority change or 2-key overflow (closes even while
        //      the new key remains pending!)
        //    - internal db.flush() (v26b123 mailbox register / m5_pair_busy) followed by deferred
        //      publish (closes because rings() advanced)
        //    - m5_pair_busy direct KSM advance on empty db (`note_hw_ring`) with or without
        //      subsequent deferred fallback publish (closes).
        let mut st = DeferredDoorbell::<()>::new();
        let k_rend = DoorbellKey { compute: false, dm: 2, prio: 2 };
        let k_comp = DoorbellKey { compute: true, dm: 2, prio: 2 };
        let k_dm0 = DoorbellKey { compute: false, dm: 0, prio: 2 };
        let k_dm1 = DoorbellKey { compute: false, dm: 1, prio: 2 };
        let k_hi = DoorbellKey { compute: false, dm: 2, prio: 3 };
        let mut rang_cnt = 0u32;

        // Deferred publish: no ring, pending stays true -> SharedWn stays open.
        let r0 = st.rings();
        assert!(st.publish(k_rend, Some(()), |_| { rang_cnt += 1; Ok(()) }).is_ok());
        assert_eq!(st.rings(), r0);
        assert_eq!(rang_cnt, 0);
        assert!(st.is_pending());
        assert!(!should_close_shared_wns_after_submit(r0, st.rings(), st.is_pending()));

        // Same-message deferred publish coalesces with zero rings -> SharedWn stays open.
        let r1 = st.rings();
        assert!(st.publish(k_comp, Some(()), |_| { rang_cnt += 1; Ok(()) }).is_ok());
        assert_eq!(st.rings(), r1);
        assert_eq!(rang_cnt, 0);
        assert!(!should_close_shared_wns_after_submit(r1, st.rings(), st.is_pending()));

        // Distinct dm at same prio fits in 2-slot buffer without ringing -> stays open.
        let r2 = st.rings();
        assert!(st.publish(k_dm0, Some(()), |_| { rang_cnt += 1; Ok(()) }).is_ok());
        assert_eq!(st.rings(), r2);
        assert_eq!(rang_cnt, 0);
        assert!(!should_close_shared_wns_after_submit(r2, st.rings(), st.is_pending()));

        // 3rd distinct key overflows 2-key buffer -> internal flush rings prior 2 keys while
        // deferring k_dm1 (`is_pending() == true`). Must close SharedWns because rings() moved!
        let r3 = st.rings();
        assert!(st.publish(k_dm1, Some(()), |_| { rang_cnt += 1; Ok(()) }).is_ok());
        assert_eq!(rang_cnt, 2);
        assert_eq!(st.rings(), r3.wrapping_add(2));
        assert!(st.is_pending());
        assert!(should_close_shared_wns_after_submit(r3, st.rings(), st.is_pending()));

        // Priority transition flushes pending key internally while deferring k_hi -> must close!
        let r4 = st.rings();
        assert!(st.publish(k_hi, Some(()), |_| { rang_cnt += 1; Ok(()) }).is_ok());
        assert_eq!(rang_cnt, 3);
        assert_eq!(st.rings(), r4.wrapping_add(1));
        assert!(st.is_pending());
        assert!(should_close_shared_wns_after_submit(r4, st.rings(), st.is_pending()));

        // Immediate publish (`hold == None`, modeling `defer == false` or `port.hold() == None`):
        // rings pending + new key, `!is_pending()` -> must close!
        let r5 = st.rings();
        assert!(st.publish(k_rend, None, |_| { rang_cnt += 1; Ok(()) }).is_ok());
        assert_eq!(rang_cnt, 5);
        assert_eq!(st.rings(), r5.wrapping_add(2));
        assert!(!st.is_pending());
        assert!(should_close_shared_wns_after_submit(r5, st.rings(), st.is_pending()));

        // Immediate publish on empty doorbell (`hold == None`) -> rings 1, `!is_pending()` -> close!
        let r6 = st.rings();
        assert!(st.publish(k_rend, None, |_| { rang_cnt += 1; Ok(()) }).is_ok());
        assert_eq!(rang_cnt, 6);
        assert_eq!(st.rings(), r6.wrapping_add(1));
        assert!(!st.is_pending());
        assert!(should_close_shared_wns_after_submit(r6, st.rings(), st.is_pending()));

        // Internal `db.flush()` mid-submit (v26b123 register or m5_pair_busy) followed by a
        // deferred publish of the current command -> rings() advanced, so even with
        // `is_pending() == true`, SharedWns MUST close!
        assert!(st.publish(k_rend, Some(()), |_| { rang_cnt += 1; Ok(()) }).is_ok());
        let r7 = st.rings();
        assert!(st.flush(|_| { rang_cnt += 1; Ok(()) }).is_ok());
        assert!(st.publish(k_comp, Some(()), |_| { rang_cnt += 1; Ok(()) }).is_ok());
        assert_eq!(rang_cnt, 7);
        assert_eq!(st.rings(), r7.wrapping_add(1));
        assert!(st.is_pending());
        assert!(should_close_shared_wns_after_submit(r7, st.rings(), st.is_pending()));
        assert!(st.flush(|_| { rang_cnt += 1; Ok(()) }).is_ok());
        assert!(!st.is_pending());

        // `m5_pair_busy` on an empty doorbell: `db.flush()` rings 0, `db.note_hw_ring()` marks
        // the direct KSM advance so both `try_advance == true` (`!is_pending()`) and
        // `try_advance == false` + deferred fallback (`is_pending() == true`) close SharedWns.
        let r8 = st.rings();
        assert!(st.flush(|_| { rang_cnt += 1; Ok(()) }).is_ok());
        st.note_hw_ring();
        assert!(should_close_shared_wns_after_submit(r8, st.rings(), st.is_pending()));
        assert!(st.publish(k_rend, Some(()), |_| { rang_cnt += 1; Ok(()) }).is_ok());
        assert!(st.is_pending());
        assert!(should_close_shared_wns_after_submit(r8, st.rings(), st.is_pending()));
        assert!(st.flush(|_| { rang_cnt += 1; Ok(()) }).is_ok());

        // 2) Fast-path `claim_with` lease-close discipline on real WnTable:
        //    - Engine switch (render -> compute) closes `other` before fast-path claim, allowing
        //      completed opposite-engine leases to be reclaimed immediately.
        //    - Active slot split closes its old lease before fast-path claim while preserving
        //      same-generation peer slots (dual-pair alternating P0 -> P1 -> P0 -> P1).
        //    - Reset-generation change or query_access closes peer slots before fast-path claim.
        let mut table = crate::vm::WnTable::new();
        let ctx_words = WnWords::new();
        let slot = Arc::pin_init(StampSlot::new(46, core::ptr::null_mut()), GFP_KERNEL).unwrap();
        let comps: [AtomicU32; crate::vm::SKSM_WN_COUNT] =
            [const { AtomicU32::new(0) }; crate::vm::SKSM_WN_COUNT];

        struct TrackedOpen {
            idx: usize,
            rgen: u64,
            ctx_va: u64,
            len: usize,
            outputs: bool,
        }

        let open_lease = |table: &mut crate::vm::WnTable, idx: usize, stamp: u64, kicks: u32| {
            comps[idx].store(0, Ordering::Release);
            table.set_lease_for_test(
                idx,
                crate::vm::WnLease {
                    slot: core::ptr::from_ref(&*slot),
                    stamp,
                    comp: comps[idx].as_ptr().cast_const(),
                    min_comp: kicks,
                    open: true,
                },
            );
        };

        // Open render pair 0 & pair 1 at rgen=1; complete pair 0's stamp + comp.
        let (_f0, st0) = slot.push(false).unwrap();
        let (p0_idx, _) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
        open_lease(&mut table, p0_idx, st0, RENDER_WN_KICKS);
        let (_f1, st1) = slot.push(false).unwrap();
        let (p1_idx, _) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
        open_lease(&mut table, p1_idx, st1, RENDER_WN_KICKS);

        let mut rend_open = [
            Some(TrackedOpen { idx: p0_idx, rgen: 1, ctx_va: 0x1000, len: 8, outputs: false }),
            Some(TrackedOpen { idx: p1_idx, rgen: 1, ctx_va: 0x2000, len: 1, outputs: false }),
        ];
        let mut comp_open: [Option<TrackedOpen>; 1] = [None];

        // Retire st0 and mark p0_idx completed on hardware.
        assert_eq!(slot.retire_hardirq(st0, 1), 1);
        comps[p0_idx].store(RENDER_WN_KICKS.to_le(), Ordering::Release);

        // Next render on pair 0 splits (len == 8 == limit): pair 0's old lease closes BEFORE
        // fast-path claim_with, so p0_idx is immediately reclaimed while pair 1 stays open!
        let split_p0 = rend_open[0].take().filter(|s| {
            s.rgen == 1 && s.ctx_va == 0x1000 && !wn_split_before(s.len, 8, s.outputs, false)
        });
        assert!(split_p0.is_none());
        table.close_lease_for_test(p0_idx);
        assert!(!table.lease_open_for_test(p0_idx));
        assert!(table.lease_open_for_test(p1_idx));
        let (p0_new, _) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
        assert!(!table.is_claimed_for_test(p0_idx));
        assert!(table.is_claimed_for_test(p1_idx));
        let (_f2, st2) = slot.push(false).unwrap();
        open_lease(&mut table, p0_new, st2, RENDER_WN_KICKS);
        rend_open[0] = Some(TrackedOpen {
            idx: p0_new, rgen: 1, ctx_va: 0x1000, len: 1, outputs: false,
        });

        // Retire st1 + st2 and mark both render WNs completed on hardware.
        assert_eq!(slot.retire_hardirq(st2, 2), 2);
        comps[p1_idx].store(RENDER_WN_KICKS.to_le(), Ordering::Release);
        comps[p0_new].store(RENDER_WN_KICKS.to_le(), Ordering::Release);

        // Switch engine to compute (`other = rend_open`): closing `other` before fast-path
        // claim_with marks both render leases `open == false` and reclaims them immediately.
        for s in rend_open.iter_mut() {
            if let Some(old) = s.take() {
                table.close_lease_for_test(old.idx);
            }
        }
        assert!(!table.lease_open_for_test(p1_idx));
        assert!(!table.lease_open_for_test(p0_new));
        let (c0_idx, _) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
        assert!(!table.is_claimed_for_test(p1_idx));
        assert!(!table.is_claimed_for_test(p0_new));
        let (_f3, st3) = slot.push(false).unwrap();
        open_lease(&mut table, c0_idx, st3, COMPUTE_WN_KICKS);
        comp_open[0] = Some(TrackedOpen {
            idx: c0_idx, rgen: 1, ctx_va: 0x3000, len: 1, outputs: false,
        });

        // Query-access or rgen-change split closes peer slots before fast-path claim_with.
        assert_eq!(slot.retire_hardirq(st3, 3), 1);
        comps[c0_idx].store(COMPUTE_WN_KICKS.to_le(), Ordering::Release);
        for s in comp_open.iter_mut() {
            if s.as_ref().is_some_and(|o| o.rgen != 2) {
                if let Some(old) = s.take() {
                    table.close_lease_for_test(old.idx);
                }
            }
        }
        assert!(!table.lease_open_for_test(c0_idx));
        let (c1_idx, _) = ctx_words.claim_with(|o, next| table.claim_for(o, next)).unwrap();
        assert!(!table.is_claimed_for_test(c0_idx));
        table.release(c1_idx);
        assert_eq!(table.claimed_count_for_test(), 0);
    }
}
