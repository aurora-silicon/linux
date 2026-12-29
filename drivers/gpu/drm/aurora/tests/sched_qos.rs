// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests: Admission control, QoS, priorities, fairness, doorbells, and TX coalescing.

#[kernel::macros::kunit_tests(aurora_gpu_sched_qos)]
mod suite {
    use super::super::helpers::*;
    use crate::*;
    use kernel::init::InPlaceInit;
    use kernel::prelude::*;
    use kernel::uapi;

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

    fn qos_row(t: &[u8], q: usize) -> [u8; 2] { ok!(ok!(t.get(q * 8..q * 8 + 2)).try_into()) }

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
    fn test_kick_parts_share_waits() {
        use kernel::dma_fence::RawDmaFence;
        let wait = ok!(shim::OutFence::new()).defer();
        let bad = ok!(shim::OutFence::new()).defer();
        let input = ok!(shim::OutFence::new()).defer();
        let (mut waits, mut inputs) = (KVec::new(), KVec::new());
        ok!(waits.push(bad.clone(), GFP_KERNEL));
        ok!(waits.push(wait.clone(), GFP_KERNEL));
        ok!(inputs.push(input.clone(), GFP_KERNEL));
        let budget = ok!(queue::QueueBudget::new());
        let parts = ok!(queue::KickParts::new(1000, waits, inputs, &budget));
        // Charged once, however many parts there are, and until the last one is gone.
        let part = || queue::PartForTest::new(&parts, &budget);
        let (mut a, mut b, mut c) = (part(), part(), part());
        eqs!(budget.used() => 3);
        eqs!(a.wait().map(|f| f.raw()) => Some(wait.raw()),
            b.wait().map(|f| f.raw()) => Some(wait.raw()));
        shim::out_resolve(&wait, &[], None);
        eqs!(a.wait().map(|f| f.raw()) => Some(bad.raw()));
        checks!(!a.failed());
        // The first part takes the failed wait off the list. The second still fails.
        shim::out_resolve(&bad, &[], Some(ECANCELED));
        checks!(a.wait().is_none(), a.failed(), !b.failed());
        checks!(b.wait().is_none(), b.failed());
        // Each part gets the inputs still pending for itself, once.
        eqs!(ok!(a.take_inputs()) => 1, ok!(a.take_inputs()) => 1, ok!(b.take_inputs()) => 1);
        shim::out_resolve(&input, &[], None);
        eqs!(ok!(c.take_inputs()) => 0);
        checks!(c.failed());
        drop((a, b, parts));
        eqs!(budget.used() => 3);
        drop(c);
        eqs!(budget.used() => 0);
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
    fn test_wn_share_rule() {
        use crate::queue::{wn_batch_limit, wn_split_before as split};
        eqs!(wn_batch_limit(true) => 8, wn_batch_limit(false) => 4);
        checks!(
            !split(0, 8, true, true), !split(7, 8, false, false), split(8, 8, false, false),
            split(1, 8, true, false), split(1, 8, false, true),
        );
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
    fn test_classic_render_tx_coalesce_and_comp_bar() {
        use queue::{
            can_coalesce_classic_render, may_defer_classic_doorbell as defer,
            resolve_classic_comp_bar, ClassicRenderSubmit, ComputeLog, ComputeMark,
            CLASSIC_RENDER_COALESCE_MAX_CMDS as WAVE_MAX,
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

        // Warm 14-pass chain from idle crossing 256-entry ring wraparound: zero solo pass-0 wave,
        // 2 TX records total enqueued on the tail pass while both doorbells defer until unlock.
        let mb_warm = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb_warm), FakeQueueLock::lock(&mb_warm));
            let (mut ta_h, mut fs_h) = (250u16, 252u16);
            for pass in 0..14usize {
                ta_h = (ta_h + 3) & 0xff;
                fs_h = (fs_h + 2) & 0xff;
                let next = (pass + 1 < 14).then_some(&rc);
                let d = defer(pass > 0, false, false, next, true);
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

        // Warm 56-pass multi-chunk render stream across a 32-command KICK_BATCH boundary:
        // splits strictly at WAVE_MAX = 24 (`24 + 24 + 8`), ringing Wave 1 immediately at pass 24,
        // staying open across chunk boundary 32, ringing Wave 2 at pass 48, and flushing the
        // 8-pass tail on unlock.
        eqs!(WAVE_MAX => 24);
        let mb_wave = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb_wave), FakeQueueLock::lock(&mb_wave));
            let (mut ta_h, mut fs_h) = (0u16, 0u16);
            for pass in 0..56usize {
                ta_h = (ta_h + 1) & 0xff;
                fs_h = (fs_h + 2) & 0xff;
                let in_chunk_end = pass == 31 || pass == 55;
                let drained = pass >= 32;
                let next = (!in_chunk_end).then_some(&rc);
                let mid_wave_more = !drained && next.is_none();
                let d = mid_wave_more || defer(pass > 0, false, false, next, drained);
                let coalesce = d && (next.is_some() || mid_wave_more);
                db.publish_classic_render(
                    mk(fs_h, ta_h, false, 1, 2, (pass + 1) as u64), 1, 0, coalesce, d, false,
                );
                if pass == 22 {
                    eqs!(mb_wave.tx_len.get() => 0, mb_wave.rh() => (0, 1));
                    checks!(db.has_classic_render_pending());
                } else if pass == 23 {
                    // Wave 1 (24 passes) emitted and rung immediately.
                    eqs!(mb_wave.tx_len.get() => 2, mb_wave.rh() => (2, 0));
                    checks!(!db.has_classic_render_pending());
                } else if pass == 31 {
                    // Wave 2 stays open across chunk boundary 32 with 8 passes buffered.
                    eqs!(mb_wave.tx_len.get() => 2, mb_wave.rh() => (2, 1));
                    checks!(db.has_classic_render_pending());
                } else if pass == 47 {
                    // Wave 2 (24 passes) emitted and rung immediately.
                    eqs!(mb_wave.tx_len.get() => 4, mb_wave.rh() => (4, 0));
                    checks!(!db.has_classic_render_pending());
                }
            }
            // Tail Wave 3 (8 passes) enqueued on pass 55, doorbells deferred until unlock.
            eqs!(mb_wave.tx_len.get() => 6, mb_wave.rh() => (4, 1));
            queue::unlock_then_ring(g, &mut db);
            eqs!(
                mb_wave.tx_len.get() => 6,
                mb_wave.rh() => (6, 0),
                mb_wave.tx_rec(0) => Some((1, 0x1000, 48, 0x71, false)),
                mb_wave.tx_rec(1) => Some((0, 0x2000, 24, 0x70, false)),
                mb_wave.tx_rec(2) => Some((1, 0x1000, 96, 0x71, false)),
                mb_wave.tx_rec(3) => Some((0, 0x2000, 48, 0x70, false)),
                mb_wave.tx_rec(4) => Some((1, 0x1000, 112, 0x71, false)),
                mb_wave.tx_rec(5) => Some((0, 0x2000, 56, 0x70, false))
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
            resolve_classic_comp_bar(&log, 3, 0, true, pipe, 1) => Some((0x5000, 0x0300, 15, 3)),
            resolve_classic_comp_bar(&log, 2, 0, true, pipe, 2) => None,
            resolve_classic_comp_bar(&log, 3, 0, false, pipe, 0) => None
        );
        // Age out seq 1..5 past COMPUTE_LOG (128): older target falls back to pipe.last_target.
        for seq in 6..=140u64 {
            log.note(ComputeMark { seq, kick: seq, stamp: seq * 0x100, ch: 0 });
        }
        eqs!(
            resolve_classic_comp_bar(&log, 2, 0, true, Some((0x5000, 0x8c00, 15)), 100)
                => Some((0x5000, 0x8c00, 15, u64::MAX)),
            resolve_classic_comp_bar(&log, 135, 0, true, Some((0x5000, 0x8c00, 15)), 100)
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

    /// `SignalBatch` defers `dma_fence_signal` and `SksmQos::complete` until `flush()`,
    /// and cleanly splits bursts larger than `SIGNAL_BATCH_SIZE` across multiple passes.
    #[test]
    fn test_signal_batch_defers_signaling_and_qos() {
        use fence::{FwTimes, SignalBatch, SIGNAL_BATCH_SIZE};
        use kernel::dma_fence::RawDmaFence;
        use qos::{QosOwner, SksmQos};

        let qos = ok!(kernel::sync::Arc::pin_init(SksmQos::new(), GFP_KERNEL));
        let mut table = kbuf!(0x1000);
        qos.set_table(table.as_mut_ptr());
        let slot = stamp_slot!(44);
        let owner = [QosOwner { qid: 44, qos: 44, dm: 2 }];

        let ticks = [100u64, 250, 0, 0];
        let mut prep = ok!(slot.prepare(true));
        let (f1, s1) = ok!(slot.push_full(&mut prep, None, FwTimes::M5Compute([100, 250])));
        checks!(qos.publish(&owner, 0x1234_0000, 3, 0x2000), slot.set_qos(s1, &qos, &owner));
        let mut prep2 = ok!(slot.prepare(true));
        let (f2, s2) = ok!(slot.push_full(&mut prep2, None, FwTimes::M5Render(ticks.as_ptr())));
        checks!(qos.publish(&owner, 0x1234_0000, 3, 0x2000), slot.set_qos(s2, &qos, &owner));

        let mut batch = SignalBatch::new();
        let mut passes = 0u32;
        let (retired, more) = slot.retire_hardirq_into(s2, 1, &mut batch, |_, _, _| {
            passes += 1;
        });
        /* Slot ring retired and fw_times consumed, but neither fences nor QoS flushed yet. */
        eqs!(
            retired => 2, more => false, passes => 2, slot.in_flight() => 0,
            batch.len() => 2, batch.qos_len() => 2,
            qos_row(&table, 44) => [44, 3],
        );
        checks!(!shim::fence_is_signaled(f1.raw()), !shim::fence_is_signaled(f2.raw()));

        /* Flushing strictly outside slot locks completes QoS and signals all fences. */
        batch.flush();
        eqs!(batch.len() => 0, batch.qos_len() => 0, qos_row(&table, 44) => [0xff, 0]);
        checks!(shim::fence_is_signaled(f1.raw()), shim::fence_is_signaled(f2.raw()));

        /* Burst exceeding SIGNAL_BATCH_SIZE splits cleanly across two flushes. */
        let total = SIGNAL_BATCH_SIZE + 8;
        let mut fences = ok!(KVec::with_capacity(total, GFP_KERNEL));
        let mut last_s = 0u64;
        for _ in 0..total {
            let (f, s) = ok!(slot.push(true));
            ok!(fences.push(f, GFP_KERNEL));
            last_s = s;
        }
        let (r1, more1) = slot.retire_hardirq_into(last_s, 2, &mut batch, |_, _, _| {});
        eqs!(r1 as usize => SIGNAL_BATCH_SIZE, more1 => true, batch.len() => SIGNAL_BATCH_SIZE);
        checks!(batch.is_full());
        batch.flush();
        let (r2, more2) = slot.retire_hardirq_into(last_s, 2, &mut batch, |_, _, _| {});
        eqs!(r2 as usize => 8, more2 => false, batch.len() => 8, slot.in_flight() => 0);
        batch.flush();
        checks!(fences.iter().all(|f| shim::fence_is_signaled(f.raw())));
    }

    #[test]
    fn test_classic_two_channel_compute_fanout() {
        use queue::{
            classic_compute_wants_sibling as wants_sib, pick_classic_compute_channel as pick,
        };

        /* G16G and G15G expose two VM compute pipes / channels; multi-cluster G15 keeps one. */
        for id in [0x8132u32, 0x8122] {
            let spec = ok!(chip::lookup_by_id(id));
            eqs!(spec.vm_compute_pipes => 2, spec.compute_channels() => 2);
            checks!(spec.is_classic(), !spec.shares_vm_compute_pipe());
        }
        for id in [0x6030u32, 0x6031, 0x6032, 0x6034] {
            let spec = ok!(chip::lookup_by_id(id));
            eqs!(spec.vm_compute_pipes => 1, spec.compute_channels() => 1);
            checks!(spec.is_classic(), spec.shares_vm_compute_pipe());
        }

        let mut indep = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        indep.compute.prior_compute = 0;
        let mut dep = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        dep.compute.prior_compute = 1;

        /* Idle ch 0 always starts on ch 0 (even if ch 1 has older order); once ch 0 is busy,
         * other dispatches balance by (in_flight, comp_order, idx). */
        eqs!(
            pick(2, true, &indep, false, false, &[(0, 0), (0, 0)]) => 0,
            pick(2, true, &indep, false, false, &[(0, 9), (0, 1)]) => 0,
            pick(2, true, &indep, false, false, &[(0, 9), (1, 1)]) => 0,
            pick(2, true, &indep, false, false, &[(1, 1), (0, 0)]) => 1,
            pick(2, true, &indep, false, false, &[(1, 1), (1, 2)]) => 0,
            pick(2, true, &indep, false, false, &[(2, 3), (1, 2)]) => 1,
            pick(2, true, &indep, false, false, &[(1, 4), (1, 2)]) => 1,
            /* RT, dependent dispatches, untaken primary fw_wait, missing sibling, and 1-pipe
             * Classic parts all remain on channel 0. */
            pick(2, true, &indep, true, false, &[(2, 3), (0, 0)]) => 0,
            pick(2, true, &dep, false, false, &[(2, 3), (0, 0)]) => 0,
            pick(2, true, &indep, false, true, &[(2, 3), (0, 0)]) => 0,
            pick(2, false, &indep, false, false, &[(2, 3), (0, 0)]) => 0,
            pick(1, true, &indep, false, false, &[(2, 3), (0, 0)]) => 0
        );

        /* Lazy sibling demand: zero overhead for 1-pipe, render-only, SCS-containing batch
         * (matches kick_core's batch-folded classic_rt pinning to ch 0), single idle dispatch, or
         * sequential stream. A burst or busy primary opens the second channel. */
        checks!(
            !wants_sib(1, false, false, 1, true, true, true),
            !wants_sib(2, true, false, 1, true, true, true),
            !wants_sib(2, false, true, 1, true, true, true),
            !wants_sib(2, false, false, 0, false, false, false),
            !wants_sib(2, false, false, 0, false, true, false),
            !wants_sib(2, false, false, 1, false, false, false),
            wants_sib(2, false, false, 0, false, true, true),
            wants_sib(2, false, false, 1, false, true, false),
            wants_sib(2, false, false, 0, true, true, false)
        );
    }

    #[test]
    fn test_classic_exact_prior_compute_fanout() {
        use queue::{
            classic_compute_prior_can_fan_out as can_fan_out,
            pick_classic_compute_channel_for as pick_for,
            ComputeLog, ComputeMark,
        };

        let mut log = ok!(ComputeLog::new());
        let mut cmd = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        cmd.cseq = 3;
        cmd.compute.prior_compute = 0;
        checks!(can_fan_out(&cmd, &log, 10, 0, 0));
        cmd.compute.prior_compute = 1;
        checks!(!can_fan_out(&cmd, &log, 10, 0, 0));

        /* cseq 1 on ch 1, cseq 2 on ch 0: cseq 3 with prior_compute = 2 targets cseq <= 1
         * (Nothing on ch 0), so it can fan out onto ch 1. */
        log.note(ComputeMark { seq: 1, kick: 5, stamp: 0x0500, ch: 1 });
        log.note(ComputeMark { seq: 2, kick: 10, stamp: 0x0a00, ch: 0 });
        cmd.compute.prior_compute = 2;
        checks!(can_fan_out(&cmd, &log, 10, 0, 0));

        /* cseq 3 on ch 0 (kick 11) and cseq 4 on ch 0 (kick 12): cseq 5 with prior_compute = 2
         * targets cseq <= 3 (kick 11 < ch0_newest 12), so ch 1 can run behind kick 11 while
         * overlapping kick 12 on ch 0. */
        log.note(ComputeMark { seq: 3, kick: 11, stamp: 0x0b00, ch: 0 });
        log.note(ComputeMark { seq: 4, kick: 12, stamp: 0x0c00, ch: 0 });
        cmd.cseq = 5;
        cmd.compute.prior_compute = 2;
        checks!(can_fan_out(&cmd, &log, 12, 0, 0));

        /* When the target mark IS ch 0's newest kick (11), keep on ch 0 while unretired and
         * unwaited, and allow fan-out once retired OR already waited by ch 1. */
        checks!(
            !can_fan_out(&cmd, &log, 11, 10, 10),
            can_fan_out(&cmd, &log, 11, 11, 0),
            can_fan_out(&cmd, &log, 11, 0, 11)
        );

        /* Log eviction returning CompThrough::Newest conservatively refuses fan-out. */
        log.note(ComputeMark { seq: 200, kick: 90, stamp: 0x5a00, ch: 1 });
        cmd.cseq = 202;
        cmd.compute.prior_compute = 2;
        checks!(!can_fan_out(&cmd, &log, 90, 0, 0));

        /* pick_classic_compute_channel_for routes prior_can_fan_out to the less-loaded ch 1. */
        let chans = [(2, 2), (0, 0)];
        eqs!(
            pick_for(2, true, true, false, false, &chans) => 1,
            pick_for(2, true, false, false, false, &chans) => 0
        );
    }

    #[test]
    fn test_classic_cross_channel_and_render_barriers() {
        use queue::{
            resolve_classic_comp_bar as comp_bar_ch,
            resolve_classic_cross_channel_bar as cross_bar,
            ComputeLog, ComputeMark, FwWaits,
        };

        let mut log = ok!(ComputeLog::new());
        /* Interleave dispatches across ch 0 (ev 15) and ch 1 (ev 16). */
        log.note(ComputeMark { seq: 1, kick: 1, stamp: 0x0100, ch: 0 });
        log.note(ComputeMark { seq: 2, kick: 1, stamp: 0x0100, ch: 1 });
        log.note(ComputeMark { seq: 3, kick: 2, stamp: 0x0200, ch: 0 });
        log.note(ComputeMark { seq: 4, kick: 2, stamp: 0x0200, ch: 1 });
        log.note(ComputeMark { seq: 5, kick: 3, stamp: 0x0300, ch: 1 });

        let p0 = Some((0x5000u64, 0x0200u32, 15u32));
        let p1 = Some((0x6000u64, 0x0300u32, 16u32));
        let x1 = Some((0x6000u64, 0x0300u32, 16u32, 3u64));

        /* Cross-channel compute barriers: prior == 0 emits none; prior == 1 waits for newest on
         * other channel; prior > 1 resolves exact count-back on other channel; retired and
         * already-waited kicks are elided. */
        eqs!(
            cross_bar(&log, 6, 0, 1, true, x1, 0, 0) => None,
            cross_bar(&log, 6, 1, 1, false, x1, 0, 0) => None,
            cross_bar(&log, 6, 1, 1, true, x1, 0, 0) => Some((0x6000, 0x0300, 16, 3)),
            /* seq 6 with prior_compute = 2 targets seq <= 4 -> ch 1 kick 2 (not kick 3!). */
            cross_bar(&log, 6, 2, 1, true, x1, 0, 0) => Some((0x6000, 0x0200, 16, 2)),
            /* seq 6 with prior_compute = 4 targets seq <= 2 -> ch 1 kick 1. */
            cross_bar(&log, 6, 4, 1, true, x1, 0, 0) => Some((0x6000, 0x0100, 16, 1)),
            /* seq 6 with prior_compute = 5 targets seq <= 1 -> ch 1 has no mark -> None. */
            cross_bar(&log, 6, 5, 1, true, x1, 0, 0) => None,
            /* Retired or previously waited floor suppresses redundant barriers. */
            cross_bar(&log, 6, 2, 1, true, x1, 2, 0) => None,
            cross_bar(&log, 6, 2, 1, true, x1, 0, 2) => None,
            cross_bar(&log, 6, 1, 1, true, x1, 0, 2) => Some((0x6000, 0x0300, 16, 3)),
            cross_bar(&log, 6, 1, 1, true, x1, 0, 3) => None
        );

        /* Render waiting on both ch 0 and ch 1 compute (TA and FS exact count-back + retirement),
         * plus worst-case TA/FS/compute ring-entry budgets for 2 compute channels. */
        eqs!(
            comp_bar_ch(&log, 4, 0, true, p0, 0) => Some((0x5000, 0x0200, 15, 2)),
            comp_bar_ch(&log, 4, 1, true, p1, 0) => Some((0x6000, 0x0200, 16, 2)),
            comp_bar_ch(&log, 5, 1, true, p1, 0) => Some((0x6000, 0x0300, 16, 3)),
            comp_bar_ch(&log, 5, 1, true, p1, 2) => Some((0x6000, 0x0300, 16, 3)),
            comp_bar_ch(&log, 5, 1, true, p1, 3) => None,
            comp_bar_ch(&log, 1, 1, true, p1, 0) => None
        );
        checks!(
            /* TA can fit FS, two compute barriers, CT or InitBM, and the work record. */
            1 + chip::CLASSIC_VM_COMPUTE_PIPES + 1 + 1 <= vm::CLASSIC_MAX_TA_RING_ENTRIES as usize,
            /* FS: comp_bars(2) + fs_prior(1) + scene_close(1) + fs_work(1) == 5. */
            chip::CLASSIC_VM_COMPUTE_PIPES + 1 + 1 + 1 <= vm::CLASSIC_MAX_FS_RING_ENTRIES as usize,
            /* Compute: up to 2 barriers (prior_render + cross_chan, or foreign) + work(1) == 3. */
            2 + 1 <= fw::CLASSIC_MAX_COMP_RING_ENTRIES as usize
        );

        /* FwWaits per-channel tracking: after ch 0 takes an external wait, primary_pending clears
         * so ch 1 can fan out, while ch 1 still sees the untaken source until ch 1 takes it too;
         * a reset generation bump invalidates taken state. */
        let ext_slot = stamp_slot!(30);
        let (ext_f, ext_s) = ok!(ext_slot.push(true));
        fence::export_source(
            &ext_f,
            fence::FwSource {
                qid: 22, ts: 0x0100, render: false, vm: 7, gen: 1, has_host_ts: false,
            },
        );
        let mut fw_w = FwWaits::new();
        checks!(fw_w.adopt(&ext_f, 7, false), fw_w.primary_pending(1));
        checks!(fw_w.settled(true, 0, 1), !fw_w.is_taken(true, 0, 1), !fw_w.is_taken(true, 1, 1));
        let mut srcs = [None, None];
        eqs!(fw_w.peek_classic_sources(true, 0, Some(15), &mut srcs) => 1);
        fw_w.mark_classic_taken(true, 0);
        checks!(
            fw_w.is_taken(true, 0, 1),
            !fw_w.is_taken(true, 0, 2),
            !fw_w.is_taken(true, 1, 1),
            !fw_w.primary_pending(1)
        );
        eqs!(
            fw_w.peek_classic_sources(true, 0, Some(15), &mut srcs) => 0,
            fw_w.peek_classic_sources(true, 1, Some(16), &mut srcs) => 1
        );
        fw_w.mark_classic_taken(true, 1);
        checks!(fw_w.is_taken(true, 1, 1), !fw_w.is_taken(true, 1, 2));
        eqs!(fw_w.peek_classic_sources(true, 1, Some(16), &mut srcs) => 0);
        eqs!(ext_slot.retire_hardirq(ext_s, 1) => 1);
    }

    #[test]
    fn test_classic_channel_isolation_and_scratch_slots() {
        use kernel::dma_fence::RawDmaFence;
        use queue::OwnCompute;

        let slot0 = stamp_slot!(15);
        let slot1 = stamp_slot!(16);
        let mut prep0 = ok!(slot0.prepare(true));
        let mut prep1 = ok!(slot1.prepare(true));
        checks!(slot0.fence_context() != slot1.fence_context());

        let (f0, s0) = ok!(slot0.push_full(&mut prep0, None, fence::FwTimes::None));
        let (f1, s1) = ok!(slot1.push_full(&mut prep1, None, fence::FwTimes::None));
        let mut own = [OwnCompute::default(); chip::CLASSIC_VM_COMPUTE_PIPES];
        own[0].publish(s0, true);
        own[1].publish(s1, false);

        eqs!(
            ok!(own[0].pending(&slot0)).raw() => f0.raw(),
            ok!(own[0].timestamps_writer(&slot0)).raw() => f0.raw(),
            ok!(own[1].pending(&slot1)).raw() => f1.raw()
        );
        checks!(own[1].timestamps_writer(&slot1).is_none());

        /* Retiring ch 0 leaves ch 1 pending and isolated. */
        eqs!(slot0.retire_hardirq(s0, 1) => 1);
        checks!(
            own[0].pending(&slot0).is_none(),
            own[0].timestamps_writer(&slot0).is_none(),
            own[1].pending(&slot1).is_some()
        );
        eqs!(slot1.retire_hardirq(s1, 1) => 1);
        checks!(own[1].pending(&slot1).is_none());

        /* Two distinct Classic compute channels claim distinct VM compute scratch slots. */
        let pipe0 = shim::fence_context_seqno(f0.raw()).0;
        let pipe1 = shim::fence_context_seqno(f1.raw()).0;
        checks!(pipe0 != pipe1);
        let mut slots = [(0u64, false); 2];
        let a = ok!(vm::pick_classic_compute_scratch(&slots, pipe0));
        slots[a] = (pipe0, true);
        let b = ok!(vm::pick_classic_compute_scratch(&slots, pipe1));
        checks!(a != b);
        /* A third concurrent pipe fails cleanly with None until one slot retires. */
        slots[b] = (pipe1, true);
        checks!(vm::pick_classic_compute_scratch(&slots, pipe0.wrapping_add(99)).is_none());
        /* Same pipe reuses its already-bound busy slot without spilling. */
        eqs!(vm::pick_classic_compute_scratch(&slots, pipe0) => Some(a));
        eqs!(vm::pick_classic_compute_scratch(&slots, pipe1) => Some(b));
    }
}
