// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests: Power management, governors, CLPC, thermal, OPP, and telemetry.

#[kernel::macros::kunit_tests(aurora_gpu_power)]
mod suite {
    use super::super::helpers::*;
    use crate::*;
    use kernel::init::InPlaceInit;
    use kernel::prelude::*;
    use t6040_v26b123 as v;

    type M5Tables = (
        [u64; 14], [[u32; chip::M5_PERF_TABLES]; 14], [[u32; chip::M5_PERF_TABLES]; 14],
        [u64; 14], [[u32; chip::M5_PERF_TABLES]; 14],
    );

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
    fn test_g17p_render_power_on_worker() {
        use queue::{g17p_render_power_waits as w, prepare_on_worker as k};
        checks!(w(None, 2, false), w(Some(1), 2, false), k(!w(None, 2, false), true),
            !k(!w(None, 2, false), false), !w(Some(2), 2, false), !k(!w(Some(2), 2, false), true),
            w(Some(2), 2, true), k(!w(Some(2), 2, true), true));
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
            state_frequency, AgxStats, PSTATE_GATED, PSTATE_VALID, STATS_STALE, STATS_UNAVAILABLE,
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
        /* fdinfo prints the clock of the same view. */
        let clock = |st: &AgxStats, live| state_frequency(table, st.classic_view(table, live));
        eqs!(clock(&classic, 2) => Some((Some(680_000_000), 680_000_000)));
        eqs!(clock(&classic, 3) => Some((None, 680_000_000)));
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
        eqs!(clock(&classic, 2) => Some((Some(310_000_000), 680_000_000)));
        let _ = classic.pstate_epoch.note_record(0, [0x1b, 2, 0, 2], 2);
        eqs!(classic.classic_snapshot(0, table, 2, None).pstate_status => STATS_UNAVAILABLE);
        eqs!(clock(&classic, 2) => Some((None, 680_000_000)));

        let _ = classic.pstate_epoch.end_epoch(true);
        eqs!(clock(&classic, 0) => Some((Some(0), 680_000_000)));
        /* Gated: neither a stale live sample nor a late report brings the clock back. */
        eqs!(clock(&classic, 2) => Some((Some(0), 680_000_000)));
        classic.gate();
        eqs!(clock(&classic, 2) => Some((Some(0), 680_000_000)));
        let _ = classic.pstate_epoch.note_record(0, [0x1b, 2, 0, 2], 2);
        eqs!(clock(&classic, 2) => Some((Some(0), 680_000_000)));
        eqs!(classic.classic_snapshot(0, table, 2, None).achieved_frequency_hz => 0);
        let _ = classic.pstate_epoch.end_epoch(false);
        classic.invalidate();
        /* Powered up again: no report yet, so the live state counts. */
        eqs!(clock(&classic, 2) => Some((Some(680_000_000), 680_000_000)));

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
    fn test_stage_a_eligibility() {
        use sleep::{FabricSnapshot, StageAController, StageAQuiescence};
        let quiet = StageAQuiescence { healthy: true, ..Default::default() };
        let (classic, neo) = (ok!(chip::lookup_by_id(0x8132)), ok!(chip::lookup_by_id(0x8140)));
        let mut ctl = StageAController::new();
        assert_eq!(ctl.arm(ctl.can_restart(classic), quiet, 0), Err(EOPNOTSUPP));
        checks!(ctl.arm(ctl.can_restart(neo), quiet, 0).is_ok()); ok!(ctl.cancel());
        for id in [0x8122, 0x6031] {
            checks!(ctl.arm(ctl.can_restart(ok!(chip::lookup_by_id(id))), quiet, 0).is_ok());
            ok!(ctl.cancel());
        }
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

    /// Commit-stopped GPUs (including M5 T8142/T6050 and Tier 3 M1/M2) stay parked across
    /// consecutive dark wakes and restart cleanly on normal wake or refused re-sleep, while
    /// pinning closed if a dark-wake re-sleep wake error hits `park_failed()`.
    #[test]
    fn test_dark_wake_resleep_keep_parked_paths() {
        use sleep::{CompleteAction as CA, PrepareAction as PA, StageAController as Ctl};
        use sleep::{StageAQuiescence as Q, StageAState as St};

        for id in [0x8103, 0x8112, 0x8122, 0x8132, 0x8140, 0x6040, 0x6050, 0x8142] {
            let spec = ok!(chip::lookup_by_id(id));
            assert_eq!(spec.sleep_stop, chip::SleepStop::Commit);
        }
        assert_eq!(ok!(chip::lookup_by_id(0x6030)).sleep_stop, chip::SleepStop::Prepare);

        let live = Q { open_files: 2, live_vms: 1, healthy: true, ..Default::default() };

        // (a) Dark wake -> KeepParked -> second consecutive dark wake -> KeepParked -> normal wake.
        let mut ctl = Ctl::new();
        eqs!(
            ctl.begin_prepare_live(true, live, 10, true) => Ok(PA::ArmCommitStop { generation: 1 }),
            ctl.on_complete(true, true, true, 11, true) => CA::DeferDarkWake,
            ctl.begin_prepare_live(true, live, 11, true) => Ok(PA::KeepParked),
            ctl.on_complete(false, false, true, 12, true) => CA::DeferDarkWake,
            ctl.begin_prepare_live(true, live, 12, true) => Ok(PA::KeepParked),
            ctl.on_complete(false, false, true, 13, false) => CA::WarmRestart { generation: 1 },
        );
        ctl.finish_restart(true);
        eqs!(ctl.state() => St::Running, ctl.restart_count() => 1);
        checks!(ctl.allows_open());

        // (b) Dark wake -> KeepParked -> re-sleep refused by another device -> WarmRestart or stay
        // parked if PM core keeps dark_wake set.
        let mut refused = Ctl::new();
        eqs!(
            refused.begin_prepare_live(true, live, 20, true)
                => Ok(PA::ArmCommitStop { generation: 1 }),
            refused.on_complete(true, true, true, 21, true) => CA::DeferDarkWake,
            refused.begin_prepare_live(true, live, 21, true) => Ok(PA::KeepParked),
        );
        let mut refused_dark = refused;
        eqs!(
            refused_dark.on_complete(false, false, false, 21, true) => CA::DeferDarkWake,
            refused_dark.begin_prepare_live(true, live, 21, true) => Ok(PA::KeepParked),
            refused_dark.on_complete(false, false, false, 21, false)
                => CA::WarmRestart { generation: 1 },
        );
        eqs!(
            refused.on_complete(false, false, false, 21, false)
                => CA::WarmRestart { generation: 1 },
        );
        refused.finish_restart(true);
        eqs!(refused.state() => St::Running, refused.restart_count() => 1);

        // (c) Dark wake -> re-sleep wake error pins closed and refuses further deep sleeps.
        let mut wake_err = Ctl::new();
        eqs!(
            wake_err.begin_prepare_live(true, live, 30, true)
                => Ok(PA::ArmCommitStop { generation: 1 }),
            wake_err.on_complete(true, true, true, 31, true) => CA::DeferDarkWake,
            wake_err.begin_prepare_live(true, live, 31, true) => Ok(PA::KeepParked),
        );
        wake_err.park_failed();
        checks!(
            matches!(wake_err.state(), St::FailedPinned { reason: "park_failed" }),
            !wake_err.allows_open(),
            !wake_err.is_parked(),
        );
        eqs!(wake_err.begin_prepare_live(true, live, 32, true) => Err(EBUSY));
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
                sleep::supported(t8122), sleep::supported(t6031),
                sleep::supported(t6040), !sleep::supported(t6041),
                sleep::supported(t6030));
        let mut t6040_dual = *t6040;
        t6040_dual.flags |= CHIP_F_DUAL_ASC;
        checks!(!sleep::supported(&t6040_dual));
        let mut t6030_no_sram = *t6030;
        t6030_no_sram.sleep_sram = None;
        let mut t6031_no_sram = *t6031;
        t6031_no_sram.sleep_sram = None;
        checks!(!sleep::supported(&t6030_no_sram), !sleep::supported(&t6031_no_sram));
        // The other multi-cluster G15 parts have no SleepSram window. T6032 is dual-die and its
        // DT has neither a sleep controller nor a GPU PMP report entry.
        for id in [0x6032, 0x6034] {
            let spec = ok!(chip::lookup_by_id(id));
            checks!(!sleep::supported(spec), !sleep::live_clients_supported(spec),
                    sleep::policy_flags(spec) & sleep::SLEEP_F_COMMIT_SRAM == 0);
        }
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
            sleep::policy_flags(t6031) =>
                sleep::SLEEP_F_CLASSIC | sleep::SLEEP_F_STRICT_RAISE_POLL
                    | sleep::SLEEP_F_COMMIT_SRAM,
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
    fn test_stage_b_mmio_bounds() {
        let (classic, dual) = (ok!(chip::lookup_by_id(0x8132)), ok!(chip::lookup_by_id(0x8140)));
        let (t8122, t6031) = (ok!(chip::lookup_by_id(0x8122)), ok!(chip::lookup_by_id(0x6031)));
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
                sleep::mmio_supported(t8122, asc, 0), !sleep::mmio_supported(t8122, asc - 1, fab),
                sleep::mmio_supported(t6031, asc, 0xd8_0000),
                !sleep::mmio_supported(t6031, asc, 0xd7_fff8),
                !sleep::mmio_supported(t6031, asc - 1, 0xd8_0000));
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
                sleep::live_clients_supported(ok!(chip::lookup_by_id(0x6031))),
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
        };
        let mut opps = ok!(KVVec::from_elem(v::V26b123Opp::default(), 16, GFP_KERNEL));
        for (i, o) in opps.iter_mut().enumerate() {
            o.cells = 2; o.freq_hz = i as u64 * 100_000_000;
            if i != 0 {
                o.volt_uv[0] = 600_000 + i as u32 * 25_000;
                o.volt_uv[1] = 605_000 + i as u32 * 25_000;
            }
        }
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

        // Pure-compute waiter lifts M5 effort independently and decays after EFFORT_IDLE_HOLD_NS.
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

        // Active-work keepalive preserves FULL_EFFORT across long (> 20 ms / > 50 ms) in-flight
        // passes after linger windows expire, while keeping light unwaited passes at 0.
        let t3 = t2 + 200_000_000;
        e.note_bound(false);
        e.note_waiters(t3, (0, 3));
        e.note_compute_waiters(t3, (0, 1));
        let light = m5_submission_effort(true, &e);
        assert_eq!(light, 0);
        e.note_published(light);
        assert_eq!(e.keepalive_effort(), 0);
        // Host waiter boost mid-pass lifts and latches FULL_EFFORT for subsequent keepalives.
        e.note_waiters(t3 + 25_000_000, (0, 4));
        assert_eq!(e.keepalive_effort(), FULL_EFFORT);
        e.note_waiters(t3 + 25_000_000 + EFFORT_IDLE_HOLD_NS, (0, 4));
        assert_eq!(m5_submission_effort(true, &e), 0);
        assert_eq!(e.keepalive_effort(), FULL_EFFORT);
        // Bound pass keeps FULL_EFFORT on keepalive after FeedDetector linger drops.
        e.note_bound(true);
        let heavy = m5_submission_effort(true, &e);
        assert_eq!(heavy, FULL_EFFORT);
        e.note_published(heavy);
        e.note_bound(false);
        assert_eq!(e.keepalive_effort(), FULL_EFFORT);
        // Next light submission clears the latch cleanly.
        let next_light = m5_submission_effort(true, &e);
        assert_eq!(next_light, 0);
        e.note_published(next_light);
        assert_eq!(e.keepalive_effort(), 0);
        // Reset also clears the active-run latch.
        e.note_published(FULL_EFFORT);
        e.reset();
        assert_eq!(e.keepalive_effort(), 0);
    }

    #[test]
    fn test_m5_demand_effort_sustained_and_sub60_hold() {
        use power::{m5_submission_effort, M5Effort, EFFORT_IDLE_HOLD_NS, FULL_EFFORT};

        const HZ: u64 = 24_000_000;
        const US: u64 = HZ / 1_000_000;

        // Hold window bridges 30 FPS (33.3 ms) and 60 FPS (16.7 ms) once-per-frame waits
        // without exceeding AURORA_CLPC_IDLE_MS (50 ms).
        assert!(EFFORT_IDLE_HOLD_NS >= 33_333_334);
        assert!(EFFORT_IDLE_HOLD_NS < 50_000_000);

        let mut e = M5Effort::new();
        let t0 = 1_000_000_000u64;
        assert!(e.note_waiters(t0, (1, 1)));
        assert!(!e.note_waiters(t0 + 33_333_333, (0, 1)));
        assert_eq!(m5_submission_effort(true, &e), FULL_EFFORT);
        assert!(e.note_waiters(t0 + EFFORT_IDLE_HOLD_NS, (0, 1)));
        assert_eq!(m5_submission_effort(true, &e), 0);

        // Sustained single-context stream in the turnaround/refill-exposed regime sets
        // wanted() while skipping bound_until; sustained() must still keep M5 at FULL_EFFORT.
        let exposed = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut t = 100_000u64;
        let mut now = 2_000_000_000u64;
        for _ in 0..16 {
            exposed.note(3, t, t + 400 * US, now);
            t += 1000 * US;
            now += 1_000_000;
        }
        let last_now = now - 1_000_000;
        assert!(exposed.wanted(last_now));
        assert!(!exposed.bound(last_now));
        assert!(exposed.sustained(last_now));
        assert!(e.note_bound(exposed.sustained(last_now)));
        assert_eq!(m5_submission_effort(true, &e), FULL_EFFORT);
        assert!(exposed.sustained(last_now + fw::FeedDetector::FEED_LINGER_NS - 1));
        assert!(!exposed.sustained(last_now + fw::FeedDetector::FEED_LINGER_NS));
        assert!(e.note_bound(exposed.sustained(last_now + fw::FeedDetector::FEED_LINGER_NS)));
        assert_eq!(m5_submission_effort(true, &e), 0);

        // Sustained GPU-bound stream sets bound() while leaving wanted() false.
        let bound = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut t = 100_000u64;
        let mut now = 3_000_000_000u64;
        for _ in 0..16 {
            bound.note(5, t, t + 950 * US, now);
            t += 1000 * US;
            now += 1_000_000;
        }
        let last_now = now - 1_000_000;
        assert!(!bound.wanted(last_now));
        assert!(bound.bound(last_now));
        assert!(bound.sustained(last_now));
        assert!(e.note_bound(bound.sustained(last_now)));
        assert_eq!(m5_submission_effort(true, &e), FULL_EFFORT);
        assert!(e.note_bound(false));

        // Paced 60 Hz desktop compositing (gap >= 2 ms) leaves sustained() false -> effort 0.
        let paced = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut t = 100_000u64;
        let mut now = 4_000_000_000u64;
        for _ in 0..16 {
            paced.note(1, t, t + 500 * US, now);
            t += 16_667 * US;
            now += 16_667_000;
        }
        let last_now = now - 16_667_000;
        assert!(!paced.sustained(last_now));
        assert!(!e.note_bound(paced.sustained(last_now)));
        assert_eq!(m5_submission_effort(true, &e), 0);

        // Short single-context burst (< 8 ms min run) leaves sustained() false -> effort 0.
        let burst = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut t = 100_000u64;
        let mut now = 5_000_000_000u64;
        for _ in 0..8 {
            burst.note(2, t, t + 200 * US, now);
            t += 400 * US;
            now += 400_000;
        }
        let last_now = now - 400_000;
        assert!(!burst.sustained(last_now));
        assert_eq!(m5_submission_effort(true, &e), 0);
    }

    #[test]
    fn test_clpc_busy_share_honest_exec() {
        use fence::{FwTimes, COMMAND_TIMESTAMP_HZ as HZ};
        use power::{
            ClpcBusyAction as A, ClpcBusyShare, CLPC_BUSY_IDLE_RESET_NS as IDLE_RST,
            CLPC_BUSY_LONG_NS as LONG_NS, CLPC_BUSY_WINDOW_NS as WIN,
        };
        const T0: u64 = 4_000_000_000;
        const US_TICKS: u64 = HZ / 1_000_000;

        // (a) Paced light video: 24 frames over 200 ms, each paying 2x wake+queue overhead
        // (1620 us wall busy per 8333 us frame -> ~194 permille wall) with 500 us real GPU
        // execution per frame (12 ms / 200 ms -> 60 permille exec). Honest share must report
        // ~60 permille rather than inflated ~200 permille wall time.
        let det = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut s = ClpcBusyShare::new();
        let mut t = T0;
        let mut hw = 10_000_000u64;
        let mut got = None;
        for _ in 0..24 {
            if let Some(act) = s.on_publish(t) { got = Some(act); }
            det.note_pass(1, hw, hw + 500 * US_TICKS, t + 1_620_000, true);
            let (exec_ns, unmeasured) = det.take_clpc_exec();
            s.record_exec(exec_ns, unmeasured);
            if let Some(act) = s.on_drain(t + 1_620_000) { got = Some(act); }
            hw += 8_333 * US_TICKS;
            t += 8_333_333;
        }
        let act = got.or_else(|| s.on_service(T0 + WIN, false));
        eqs!(act => Some(A::Set(60)));

        // Overlapping in-order passes accumulate union (end - eff_start) without double-counting.
        let det_ov = ok!(fw::FeedDetector::new_boxed(HZ));
        det_ov.note_pass(1, 1000 * US_TICKS, 1600 * US_TICKS, T0, true); // +600 us
        det_ov.note_pass(2, 1300 * US_TICKS, 1900 * US_TICKS, T0 + 1, true); // +300 us
        eqs!(det_ov.take_clpc_exec() => (900_000, false));
        eqs!(det_ov.take_clpc_exec() => (0, false));

        // Out-of-order retirements across QIDs (QID 1 newer [3.0, 3.3] ms before QID 2 older
        // [0.5, 3.2] ms with end <= global_prev, QID 1 [3.0, 3.3] ms before QID 2 [0.5, 3.4] ms
        // with end > global_prev && start < prev_start, and disjoint QID 1 [2.0, 2.2] ms before
        // QID 2 [1.0, 1.2] ms) must NOT poison unmeasured_pass and must conservatively accumulate
        // measured execution time (never under-counting; ClpcBusyShare clamps to wall).
        let det_ooo_end = ok!(fw::FeedDetector::new_boxed(HZ));
        det_ooo_end.note_pass(1, 3000 * US_TICKS, 3300 * US_TICKS, T0, true);
        det_ooo_end.note_pass(2, 500 * US_TICKS, 3200 * US_TICKS, T0 + 1, true);
        let (exec_end, unm_end) = det_ooo_end.take_clpc_exec();
        eqs!(exec_end => 3_000_000, unm_end => false);
        let mut s_ooo_end = ClpcBusyShare::new();
        eqs!(s_ooo_end.on_publish(T0) => None);
        s_ooo_end.record_exec(exec_end, unm_end);
        eqs!(s_ooo_end.on_drain(T0 + 40_000_000) => None);
        eqs!(s_ooo_end.on_publish(T0 + 100_000_000) => None);
        eqs!(s_ooo_end.on_drain(T0 + 140_000_000) => None); // 80 ms / 200 ms = 400 permille wall
        eqs!(s_ooo_end.on_service(T0 + WIN, false) => Some(A::Set(15)));

        let det_ooo_start = ok!(fw::FeedDetector::new_boxed(HZ));
        det_ooo_start.note_pass(1, 3000 * US_TICKS, 3300 * US_TICKS, T0, true);
        det_ooo_start.note_pass(2, 500 * US_TICKS, 3400 * US_TICKS, T0 + 1, true);
        let (exec_start, unm_start) = det_ooo_start.take_clpc_exec();
        eqs!(exec_start => 3_200_000, unm_start => false);
        let mut s_ooo_start = ClpcBusyShare::new();
        eqs!(s_ooo_start.on_publish(T0) => None);
        s_ooo_start.record_exec(exec_start, unm_start);
        eqs!(s_ooo_start.on_drain(T0 + 40_000_000) => None);
        eqs!(s_ooo_start.on_publish(T0 + 100_000_000) => None);
        eqs!(s_ooo_start.on_drain(T0 + 140_000_000) => None);
        eqs!(s_ooo_start.on_service(T0 + WIN, false) => Some(A::Set(16)));

        // Multi-client disjoint QID-order out-of-order retirement (QID 1 newer before QID 2 older),
        // exact overlap (conservative sum clamped to wall), and end <= start edge cases.
        let det_qid = ok!(fw::FeedDetector::new_boxed(HZ));
        det_qid.note_pass(1, 2000 * US_TICKS, 2200 * US_TICKS, T0, true); // +200 us
        det_qid.note_pass(2, 1000 * US_TICKS, 1200 * US_TICKS, T0 + 1, true); // +200 us
        eqs!(det_qid.take_clpc_exec() => (400_000, false));
        det_qid.note_pass(1, 3000 * US_TICKS, 3200 * US_TICKS, T0 + 2, true); // +200 us
        det_qid.note_pass(2, 3000 * US_TICKS, 3200 * US_TICKS, T0 + 3, true); // exact overlap
        det_qid.note_pass(1, 4000 * US_TICKS, 4000 * US_TICKS, T0 + 4, true); // end == start
        det_qid.note_pass(1, 4500 * US_TICKS, 4200 * US_TICKS, T0 + 5, true); // end < start
        eqs!(det_qid.take_clpc_exec() => (400_000, false));

        // (b) StampSlot::retire_hardirq_with_feed flags measured=true with HW timestamps
        // and measured=false when HW timestamps are missing (synthetic, zero gpu_ts, or failed).
        let (_usage, slot) = c4_usage_slot!();
        let det_slot = ok!(fw::FeedDetector::new_boxed(HZ));
        let hw_ticks = [2000 * US_TICKS, 2500 * US_TICKS];
        let (_, st_hw) = ok!(c4_slot_push(&slot, false, FwTimes::G17pRender(hw_ticks.as_ptr())));
        eqs!(slot.retire_hardirq_with_feed(st_hw, 3000 * US_TICKS, |a, b, m| {
            det_slot.note_pass(1, a, b, T0, m);
        }) => 1);
        eqs!(det_slot.take_clpc_exec() => (500_000, false));

        let (_, st_syn) = ok!(c4_slot_push(&slot, false, FwTimes::None));
        eqs!(slot.retire_hardirq_with_feed(st_syn, 4000 * US_TICKS, |a, b, m| {
            det_slot.note_pass(1, a, b, T0 + 1_000_000, m);
        }) => 1);
        eqs!(det_slot.take_clpc_exec() => (0, true));

        let (_, st_zero) = ok!(c4_slot_push(&slot, false, FwTimes::None));
        eqs!(slot.retire_hardirq_with_feed(st_zero, 0, |a, b, m| {
            det_slot.note_pass(1, a, b, T0 + 2_000_000, m);
        }) => 1);
        eqs!(det_slot.take_clpc_exec() => (0, true));

        let fail_ticks = [2000 * US_TICKS, 2000 * US_TICKS];
        let (_, st_fail) =
            ok!(c4_slot_push(&slot, false, FwTimes::G17pRender(fail_ticks.as_ptr())));
        eqs!(slot.retire_hardirq_with_feed(st_fail, 5000 * US_TICKS, |a, b, m| {
            det_slot.note_pass(1, a, b, T0 + 3_000_000, m);
        }) => 1);
        eqs!(det_slot.take_clpc_exec() => (0, true));

        // Unmeasured pass forces wall fallback for that window, then next measured window
        // returns to honest exec share.
        let mut s_unm = ClpcBusyShare::new();
        eqs!(s_unm.on_publish(T0) => None);
        s_unm.record_exec(5_000_000, false);
        eqs!(s_unm.on_drain(T0 + 20_000_000) => None);
        eqs!(s_unm.on_publish(T0 + 110_000_000) => None);
        s_unm.record_exec(5_000_000, false); // total 10 ms -> 50 permille exec
        s_unm.record_exec(0, true); // synthetic/unmeasured pass in same window
        eqs!(s_unm.on_drain(T0 + 130_000_000) => None); // total 40 ms -> 200 permille wall
        eqs!(s_unm.on_service(T0 + WIN, false) => Some(A::Set(200)));
        // Next window has only measured passes -> reports honest exec (50 permille).
        let t2 = T0 + WIN + 10_000_000;
        eqs!(s_unm.on_publish(t2) => None);
        s_unm.record_exec(5_000_000, false);
        eqs!(s_unm.on_drain(t2 + 20_000_000) => None);
        eqs!(s_unm.on_publish(t2 + 110_000_000) => None);
        s_unm.record_exec(5_000_000, false);
        eqs!(s_unm.on_drain(t2 + 130_000_000) => None);
        eqs!(s_unm.on_service(T0 + 2 * WIN, false) => Some(A::Set(50)));

        // (c) Wall >= 750 permille guard: 550 and 749 permille wall keep honest exec, while
        // 750 and 800 permille wall fall back to wall.
        let mut s_550 = ClpcBusyShare::new();
        eqs!(s_550.on_publish(T0) => None);
        eqs!(s_550.on_drain(T0 + 35_000_000) => None);
        eqs!(s_550.on_publish(T0 + 60_000_000) => None);
        eqs!(s_550.on_drain(T0 + 95_000_000) => None);
        eqs!(s_550.on_publish(T0 + 120_000_000) => None);
        s_550.record_exec(10_000_000, false); // 50 permille exec
        // total wall = 110_000_000 ns -> 550 permille (< 750 guard)
        eqs!(s_550.on_drain(T0 + 160_000_000) => None);
        eqs!(s_550.on_service(T0 + WIN, false) => Some(A::Set(50)));

        let mut s_749 = ClpcBusyShare::new();
        eqs!(s_749.on_publish(T0) => None);
        eqs!(s_749.on_drain(T0 + 49_933_333) => None);
        eqs!(s_749.on_publish(T0 + 60_000_000) => None);
        eqs!(s_749.on_drain(T0 + 109_933_333) => None);
        eqs!(s_749.on_publish(T0 + 120_000_000) => None);
        s_749.record_exec(20_000_000, false); // 100 permille exec
        // total wall = 149_800_000 ns -> 749 permille
        eqs!(s_749.on_drain(T0 + 169_933_334) => None);
        eqs!(s_749.on_service(T0 + WIN, false) => Some(A::Set(100)));

        let mut s_750 = ClpcBusyShare::new();
        eqs!(s_750.on_publish(T0) => None);
        eqs!(s_750.on_drain(T0 + 45_000_000) => None);
        eqs!(s_750.on_publish(T0 + 50_000_000) => None);
        eqs!(s_750.on_drain(T0 + 95_000_000) => None);
        eqs!(s_750.on_publish(T0 + 100_000_000) => None);
        eqs!(s_750.on_drain(T0 + 145_000_000) => None);
        eqs!(s_750.on_publish(T0 + 150_000_000) => None);
        s_750.record_exec(20_000_000, false); // 100 permille exec
        // total wall = 150_000_000 ns -> 750 permille (each run < 50 ms LONG_NS)
        eqs!(s_750.on_drain(T0 + 165_000_000) => None);
        eqs!(s_750.on_service(T0 + WIN, false) => Some(A::Set(750)));

        let mut s_800 = ClpcBusyShare::new();
        eqs!(s_800.on_publish(T0) => None);
        eqs!(s_800.on_drain(T0 + 40_000_000) => None);
        eqs!(s_800.on_publish(T0 + 50_000_000) => None);
        eqs!(s_800.on_drain(T0 + 90_000_000) => None);
        eqs!(s_800.on_publish(T0 + 100_000_000) => None);
        eqs!(s_800.on_drain(T0 + 140_000_000) => None);
        eqs!(s_800.on_publish(T0 + 150_000_000) => None);
        s_800.record_exec(10_000_000, false); // 50 permille exec
        // total wall = 160_000_000 ns -> 800 permille (each run 40 ms < 50 ms LONG_NS)
        eqs!(s_800.on_drain(T0 + 190_000_000) => None);
        eqs!(s_800.on_service(T0 + WIN, false) => Some(A::Set(800)));

        // Long run (>= 50 ms) always reports 1000 even if measured exec was small, and
        // high-duty partial window (>= 800 permille wall over >= 50 ms) still fast-lifts to 1000.
        let mut s_long = ClpcBusyShare::new();
        eqs!(s_long.on_publish(T0) => None);
        s_long.record_exec(2_000_000, false);
        eqs!(s_long.on_service(T0 + WIN, true) => Some(A::Set(1000)));

        let mut s_lift = ClpcBusyShare::new();
        eqs!(s_lift.on_publish(T0) => None);
        s_lift.record_exec(5_000_000, false);
        eqs!(s_lift.on_drain(T0 + 10_000_000) => None);
        eqs!(s_lift.on_publish(T0 + 105_000_000) => None);
        s_lift.record_exec(5_000_000, false);
        eqs!(s_lift.on_drain(T0 + 115_000_000) => None);
        eqs!(s_lift.on_service(T0 + WIN, false) => Some(A::Set(50)));
        let tl = T0 + WIN + 1_000_000;
        eqs!(s_lift.on_publish(tl) => None);
        s_lift.record_exec(5_000_000, false);
        eqs!(s_lift.on_drain(tl + 25_000_000) => None);
        eqs!(s_lift.on_publish(tl + 27_000_000) => None);
        eqs!(s_lift.on_service(tl + LONG_NS, true) => Some(A::Set(1000)));

        // Straddling in-flight pass at window close is counted so active work is not
        // under-reported, and stale idle reset clears prior exec/unmeasured state.
        let mut s_inf = ClpcBusyShare::new();
        eqs!(s_inf.on_publish(T0) => None);
        s_inf.record_exec(1_000_000, false);
        eqs!(s_inf.on_drain(T0 + 2_000_000) => None);
        eqs!(s_inf.on_publish(T0 + 90_000_000) => None);
        eqs!(s_inf.on_drain(T0 + 91_000_000) => None);
        eqs!(s_inf.on_publish(T0 + 165_000_000) => None);
        // 35 ms still in flight at window close: exec_ns = 1 + 35 = 36 ms -> 180 permille.
        eqs!(s_inf.on_service(T0 + WIN, true) => Some(A::Set(180)));
        eqs!(s_inf.on_drain(T0 + WIN + 5_000_000) => None);
        s_inf.record_exec(1_000_000, true);
        let t_post = T0 + WIN + 5_000_000 + IDLE_RST;
        eqs!(s_inf.on_publish(t_post) => Some(A::Clear));
        s_inf.record_exec(2_000_000, false);
        eqs!(s_inf.on_drain(t_post + 10_000_000) => None);
        eqs!(s_inf.on_publish(t_post + 105_000_000) => None);
        s_inf.record_exec(2_000_000, false);
        eqs!(s_inf.on_drain(t_post + 115_000_000) => None);
        eqs!(s_inf.on_service(t_post + WIN, false) => Some(A::Set(20)));
    }

    #[test]
    fn test_clpc_busy_next_check_and_sksm_schedule() {
        use power::{
            sksm_clpc_schedule, ClassicPowerSchedule as S, ClpcBusyAction as A, ClpcBusyShare,
            CLPC_BUSY_IDLE_RESET_NS as IDLE_RST, CLPC_BUSY_LONG_NS as LONG_NS,
            CLPC_BUSY_WINDOW_NS as WIN,
        };
        const T0: u64 = 4_000_000_000;
        const MS: u64 = 1_000_000;

        // 1. Light 60 Hz paced workload (2 ms busy every 16 ms) while below_top:
        //    next_check() must NOT collapse to 1 ms during [LONG_NS, WIN).
        let mut s = ClpcBusyShare::new();
        eqs!(s.on_publish(T0) => None);
        eqs!(s.on_drain(T0 + 2 * MS) => None);
        eqs!(s.on_publish(T0 + 100 * MS) => None);
        eqs!(s.on_drain(T0 + 102 * MS) => None);
        eqs!(s.on_publish(T0 + 180 * MS) => None);
        eqs!(s.on_drain(T0 + 182 * MS) => None);
        eqs!(s.on_service(T0 + WIN, false) => Some(A::Set(30)));
        // Now below_top == true in new window starting at T0 + WIN.
        let w1 = T0 + WIN;
        let mut wakeups = 0u32;
        let mut t = w1 + 16 * MS;
        for _ in 0..10 {
            eqs!(s.on_publish(t) => None);
            let nxt = s.next_check(t).unwrap();
            let win_rem = (w1 + WIN).saturating_sub(t).max(MS);
            // Must equal min(win_rem, LONG_NS) — never a spurious 1 ms spin-poll.
            eqs!(nxt => win_rem.min(LONG_NS));
            checks!(nxt >= 20 * MS || win_rem < 20 * MS);
            eqs!(s.on_drain(t + 2 * MS) => None);
            wakeups += 1;
            t += 16 * MS;
        }
        eqs!(wakeups => 10);

        // 2. Exact high_duty earliest-lift math boundaries:
        //    (a) elapsed = 50 ms, busy = 35 ms (70%): exact lift dt = 25 ms -> at 75 ms, 60/75 = 800 permille.
        let mut s_hd = ClpcBusyShare::new();
        eqs!(s_hd.on_publish(T0) => None);
        eqs!(s_hd.on_drain(T0 + 10 * MS) => None);
        eqs!(s_hd.on_publish(T0 + 105 * MS) => None);
        eqs!(s_hd.on_drain(T0 + 110 * MS) => None);
        eqs!(s_hd.on_service(T0 + WIN, false) => Some(A::Set(75)));
        let w = T0 + WIN;
        eqs!(s_hd.on_publish(w) => None);
        eqs!(s_hd.on_drain(w + 35 * MS) => None);
        eqs!(s_hd.on_publish(w + 50 * MS) => None);
        eqs!(s_hd.next_check(w + 50 * MS) => Some(25 * MS));
        // 1 ns before exact lift: must NOT lift yet.
        eqs!(s_hd.on_service(w + 75 * MS - 1, true) => None);
        // At exact lift timestamp: lifts immediately to 1000.
        eqs!(s_hd.on_service(w + 75 * MS, true) => Some(A::Set(1000)));

        //    (b) elapsed = 40 ms, busy = 35 ms (87.5%): duty already >= 800, waits only 10 ms to reach LONG_NS.
        let mut s_early = ClpcBusyShare::new();
        eqs!(s_early.on_publish(T0) => None);
        eqs!(s_early.on_drain(T0 + 10 * MS) => None);
        eqs!(s_early.on_publish(T0 + 105 * MS) => None);
        eqs!(s_early.on_drain(T0 + 110 * MS) => None);
        eqs!(s_early.on_service(T0 + WIN, false) => Some(A::Set(75)));
        eqs!(s_early.on_publish(w) => None);
        eqs!(s_early.on_drain(w + 35 * MS) => None);
        eqs!(s_early.on_publish(w + 40 * MS) => None);
        eqs!(s_early.next_check(w + 40 * MS) => Some(10 * MS));
        eqs!(s_early.on_service(w + 50 * MS, true) => Some(A::Set(1000)));

        //    (c) Overflow/saturation safety near u64::MAX: at elapsed = 10 ms, busy = 0,
        //    high_duty reaches 800 permille after exactly 40 ms (40 / 50 = 800) < LONG_NS (50 ms).
        let mut s_max = ClpcBusyShare::new();
        let big = u64::MAX - 300 * MS;
        eqs!(s_max.on_publish(big) => None);
        eqs!(s_max.on_drain(big + 5 * MS) => None);
        eqs!(s_max.on_publish(big + 100 * MS) => None);
        eqs!(s_max.on_drain(big + 105 * MS) => None);
        eqs!(s_max.on_publish(big + 180 * MS) => None);
        eqs!(s_max.on_drain(big + 185 * MS) => None);
        eqs!(s_max.on_service(big + WIN, false) => Some(A::Set(75)));
        eqs!(s_max.on_publish(big + WIN + 10 * MS) => None);
        eqs!(s_max.next_check(big + WIN + 10 * MS) => Some(40 * MS));
        //    When elapsed >= WIN (both at the exact boundary and at u64::MAX), next_check()
        //    short-circuits to 1 ms cleanly without overflow.
        let mut s_over = ClpcBusyShare::new();
        eqs!(s_over.on_publish(T0) => None);
        eqs!(s_over.on_drain(T0 + 5 * MS) => None);
        eqs!(s_over.on_publish(T0 + 100 * MS) => None);
        eqs!(s_over.on_drain(T0 + 105 * MS) => None);
        eqs!(s_over.on_publish(T0 + 180 * MS) => None);
        eqs!(s_over.on_drain(T0 + 185 * MS) => None);
        eqs!(s_over.on_service(T0 + WIN, false) => Some(A::Set(75)));
        eqs!(s_over.on_publish(w + 10 * MS) => None);
        eqs!(s_over.next_check(w + WIN) => Some(MS));
        eqs!(s_over.next_check(u64::MAX) => Some(MS));

        // 3. sksm_clpc_schedule() stale-deadline pull-forward and steady-state non-thrashing:
        //    (a) Cold idle -> first arm.
        eqs!(sksm_clpc_schedule(None, T0, Some(WIN), false) => (S::ArmMs(200), Some(T0 + WIN)));
        //    (b) Drain wants IDLE_RST (100 ms) while 200 ms window timer is pending -> ModMs(100).
        eqs!(
            sksm_clpc_schedule(Some(T0 + WIN), T0 + 10 * MS, Some(IDLE_RST), false)
                => (S::ModMs(100), Some(T0 + 110 * MS))
        );
        //    (c) Heavy burst publishes while below_top with 100 ms idle timer pending -> ModMs(50).
        eqs!(
            sksm_clpc_schedule(Some(T0 + 110 * MS), T0 + 20 * MS, Some(LONG_NS), false)
                => (S::ModMs(50), Some(T0 + 70 * MS))
        );
        //    (d) Steady-state follow-up submit whose deadline is >= pending future timer -> None.
        eqs!(
            sksm_clpc_schedule(Some(T0 + 70 * MS), T0 + 25 * MS, Some(LONG_NS), false)
                => (S::None, Some(T0 + 70 * MS))
        );
        //    (e) Deadline already reached/passed (now >= cur) -> ArmMs guarantees fresh backing.
        eqs!(
            sksm_clpc_schedule(Some(T0 + 70 * MS), T0 + 70 * MS, Some(WIN), false)
                => (S::ArmMs(200), Some(T0 + 270 * MS))
        );
        //    (f) Service firing 1 ms early (jiffy slack: cur > now) MUST still re-arm, never None.
        eqs!(
            sksm_clpc_schedule(Some(T0 + 70 * MS), T0 + 69 * MS, Some(MS), true)
                => (S::ArmMs(1), Some(T0 + 70 * MS))
        );
        //    (g) Service seeing genuine idle clear (next = None) clears tracked deadline.
        eqs!(sksm_clpc_schedule(Some(T0 + 70 * MS), T0 + 70 * MS, None, true) => (S::None, None));

        // 4. Contrasting adversarial stress: 1000 rapid back-to-back submits in steady state
        //    must produce zero ModMs churn and still lift in <= LONG_NS after a light window.
        let mut s_adv = ClpcBusyShare::new();
        let mut armed: Option<u64> = None;
        let mut mod_count = 0u32;
        let mut arm_count = 0u32;
        // Put s_adv into below_top with an armed 100 ms idle timer.
        eqs!(s_adv.on_publish(T0) => None);
        eqs!(s_adv.on_drain(T0 + 5 * MS) => None);
        eqs!(s_adv.on_publish(T0 + 100 * MS) => None);
        eqs!(s_adv.on_drain(T0 + 105 * MS) => None);
        eqs!(s_adv.on_service(T0 + WIN, false) => Some(A::Set(50)));
        let (sc0, d0) = sksm_clpc_schedule(armed, T0 + WIN, s_adv.next_check(T0 + WIN), true);
        eqs!(sc0 => S::ArmMs(5)); // 105 + 100 - 200 = 5 ms to idle reset
        armed = d0;
        // Sudden heavy gaming burst starts 1 ms later: 1000 rapid submits over 50 ms (every 50 us).
        let burst_t0 = T0 + WIN + MS;
        let mut lifted_at = None;
        for i in 0..1000u64 {
            let now = burst_t0 + i * 50_000;
            if let Some(A::Set(1000)) = s_adv.on_publish(now) {
                lifted_at = Some(now);
            }
            let (sc, nd) = sksm_clpc_schedule(armed, now, s_adv.next_check(now), false);
            match sc {
                S::ModMs(_) => mod_count += 1,
                S::ArmMs(_) => arm_count += 1,
                S::None => {}
            }
            armed = nd;
        }
        // Exactly at burst_t0 + LONG_NS, on_publish or service lifts with 0 ms added latency.
        let lift_end = burst_t0 + LONG_NS;
        let final_act = lifted_at.map(|_| A::Set(1000)).or_else(|| s_adv.on_service(lift_end, true));
        eqs!(final_act => Some(A::Set(1000)));
        // Zero ModMs thrashing during the 1000-submit burst (deadline already earlier than 50 ms).
        eqs!(mod_count => 0);
        checks!(arm_count <= 2);

        // 5. Sub-millisecond phase-wobble adversarial test: rapid 50 us submits starting at an
        //    unaligned 50 us phase while armed is already set to the same window-close / lift
        //    deadline must produce ZERO redundant ModMs calls.
        let mut s_phase = ClpcBusyShare::new();
        let p0 = T0 + 50_000; // 0.05 ms phase past integer ms
        eqs!(s_phase.on_publish(p0) => None);
        let (sc_init, mut armed_p) = sksm_clpc_schedule(None, p0, s_phase.next_check(p0), false);
        eqs!(sc_init => S::ArmMs(200));
        let mut wobble_mods = 0u32;
        let mut wobble_arms = 0u32;
        for i in 1..1000u64 {
            let now = p0 + i * 50_000;
            let _ = s_phase.on_publish(now);
            let (sc, nd) = sksm_clpc_schedule(armed_p, now, s_phase.next_check(now), false);
            match sc {
                S::ModMs(_) => wobble_mods += 1,
                S::ArmMs(_) => wobble_arms += 1,
                S::None => {}
            }
            armed_p = nd;
        }
        eqs!(wobble_mods => 0);
        eqs!(wobble_arms => 0);

        // Same phase-wobble check while below_top on a lift deadline (50 ms).
        let mut s_lift_phase = ClpcBusyShare::new();
        eqs!(s_lift_phase.on_publish(p0) => None);
        eqs!(s_lift_phase.on_drain(p0 + 5 * MS) => None);
        eqs!(s_lift_phase.on_publish(p0 + 100 * MS) => None);
        eqs!(s_lift_phase.on_drain(p0 + 105 * MS) => None);
        eqs!(s_lift_phase.on_service(p0 + WIN, false) => Some(A::Set(50)));
        let lp0 = p0 + WIN + 50_000;
        eqs!(s_lift_phase.on_publish(lp0) => None);
        let (sc_l0, mut armed_l) =
            sksm_clpc_schedule(Some(lp0 + IDLE_RST), lp0, s_lift_phase.next_check(lp0), false);
        eqs!(sc_l0 => S::ModMs(50)); // Exactly ONE ModMs pulls 100 ms idle timer forward to 50 ms.
        let mut lift_wobble_mods = 0u32;
        for i in 1..900u64 {
            let now = lp0 + i * 50_000; // 45 ms span at 50 us spacing
            let _ = s_lift_phase.on_publish(now);
            let (sc, nd) =
                sksm_clpc_schedule(armed_l, now, s_lift_phase.next_check(now), false);
            if matches!(sc, S::ModMs(_)) {
                lift_wobble_mods += 1;
            }
            armed_l = nd;
        }
        eqs!(lift_wobble_mods => 0);

        // 6. SKSM active-work CLPC keepalive caps busy deadlines at SKSM_CLPC_KEEPALIVE_NS
        //    (25 ms, half of AURORA_CLPC_IDLE_MS = 50 ms) while leaving idle deadlines unchanged
        //    so idle wakeups drop to 0 Hz once drained and cleared.
        use power::{sksm_clpc_next_check, SKSM_CLPC_KEEPALIVE_NS as KEEPALIVE_NS};
        eqs!(
            KEEPALIVE_NS => 25 * MS,
            sksm_clpc_next_check(Some(WIN), true) => Some(KEEPALIVE_NS),
            sksm_clpc_next_check(Some(10 * MS), true) => Some(10 * MS),
            sksm_clpc_next_check(None, true) => Some(KEEPALIVE_NS),
            sksm_clpc_next_check(Some(IDLE_RST), false) => Some(IDLE_RST),
            sksm_clpc_next_check(None, false) => None
        );
        // A single 80 ms pass refreshes at 25 ms, 50 ms, 75 ms, then drains cleanly to 0 Hz.
        let mut s_ka = ClpcBusyShare::new();
        eqs!(s_ka.on_publish(T0) => None);
        let (sc_k0, mut ka_armed) = sksm_clpc_schedule(
            None, T0, sksm_clpc_next_check(s_ka.next_check(T0), true), false,
        );
        eqs!(sc_k0 => S::ArmMs(25), ka_armed => Some(T0 + KEEPALIVE_NS));
        // Rapid submits within the 25 ms window must not thrash ModMs.
        for i in 1..200u64 {
            let now = T0 + i * 100_000;
            let _ = s_ka.on_publish(now);
            let (sc, nd) = sksm_clpc_schedule(
                ka_armed, now, sksm_clpc_next_check(s_ka.next_check(now), true), false,
            );
            eqs!(sc => S::None);
            ka_armed = nd;
        }
        // Service ticks at 25 ms, 50 ms, 75 ms keep re-arming 25 ms while active.
        for step in 1..=3u64 {
            let now = T0 + step * KEEPALIVE_NS;
            let _ = s_ka.on_service(now, true);
            let (sc, nd) = sksm_clpc_schedule(
                ka_armed, now, sksm_clpc_next_check(s_ka.next_check(now), true), true,
            );
            eqs!(sc => S::ArmMs(25), nd => Some(now + KEEPALIVE_NS));
            ka_armed = nd;
        }
        // Drain at 80 ms, then idle service past IDLE_RST drops to None (0 Hz).
        eqs!(s_ka.on_drain(T0 + 80 * MS) => None);
        let idle_clear = T0 + 80 * MS + IDLE_RST;
        eqs!(s_ka.on_service(idle_clear, false) => Some(A::Clear));
        eqs!(
            sksm_clpc_schedule(
                ka_armed, idle_clear, sksm_clpc_next_check(s_ka.next_check(idle_clear), false),
                true,
            ) => (S::None, None)
        );
    }

    #[test]
    fn test_feed_detector_ultra_light_duty_and_hysteresis() {
        const HZ: u64 = fence::COMMAND_TIMESTAMP_HZ;
        const US: u64 = HZ / 1_000_000;

        // (a) Ultra-light 8%, 9.1%, and 11.8% 120 Hz scrolling (LIGHT) plus 15.5% and 19.6%
        // stretched 338 MHz scrolling (ULTRA_LIGHT) stay completely unboosted on every pass,
        // both from a fresh detector and immediately after paced 120 Hz frames (which must not
        // pollute the run-scoped global duty gate with stale paced busy history).
        for &precede_paced in &[false, true] {
            for &(pass_us, gap_us, ultra_light) in &[
                (130u64, 1_495u64, false),
                (150, 1_500, false),
                (200, 1_500, false),
                (274, 1_500, true),
                (366, 1_500, true),
            ] {
                let det = ok!(fw::FeedDetector::new_boxed(HZ));
                let mut t = 1_000_000u64;
                let mut now = 1_000_000_000u64;
                if precede_paced {
                    for _ in 0..30 {
                        let end_ns = now + pass_us * 1_000;
                        det.note_with_tier(1, t, t + pass_us * US, end_ns, ultra_light);
                        checks!(!det.force_full_effort(end_ns));
                        t += 8_333 * US;
                        now += 8_333_000;
                    }
                }
                for _ in 0..100 {
                    let end_ns = now + pass_us * 1_000;
                    det.note_with_tier(1, t, t + pass_us * US, end_ns, ultra_light);
                    checks!(
                        !det.wanted(end_ns),
                        !det.bound(end_ns),
                        !det.sustained(end_ns),
                        !det.force_full_effort(end_ns)
                    );
                    t += (pass_us + gap_us) * US;
                    now += (pass_us + gap_us) * 1_000;
                }
            }
        }

        // (b) CPU-starved depth-1 streams at 15%, 20% (50/200 us), 23.5% (200/650 us),
        // 24.8% (300/910 us), and 40% (400/600 us) keep 100% boost.
        for &(pass_us, gap_us) in &[
            (150u64, 850u64),
            (50, 200),
            (200, 650),
            (300, 910),
            (400, 600),
        ] {
            let det = ok!(fw::FeedDetector::new_boxed(HZ));
            let mut t = 1_000_000u64;
            let mut now = 2_000_000_000u64;
            let mut wanted_hits = 0u32;
            let mut full_hits = 0u32;
            let mut samples = 0u32;
            for k in 0..160u32 {
                let end_ns = now + pass_us * 1_000;
                det.note(2, t, t + pass_us * US, end_ns);
                if k >= 40 {
                    if det.wanted(end_ns) { wanted_hits += 1; }
                    if det.force_full_effort(end_ns) { full_hits += 1; }
                    samples += 1;
                }
                t += (pass_us + gap_us) * US;
                now += (pass_us + gap_us) * 1_000;
            }
            eqs!(wanted_hits => samples, full_hits => samples);
        }

        // (c) Closed-loop 3-clock T6041 feedback (338 MHz ULTRA_LIGHT, 618 MHz LIGHT, 1578 MHz
        // FULL; 200 ms CLPC exec window with <160/<60 enter and >=120/>=450 exit) must have
        // 0 oscillations after settle and 0 spurious boosts on 150/1500 and 200/1500 us scrolls
        // even when starting in ULTRA_LIGHT.
        for &start_tier in &[0u8, 1, 2] {
            for &(pass_full_us, gap_us, expect_full, expect_tier) in &[
                (30u64, 1_500u64, false, 2u8),
                (55, 1_500, false, 1),
                (59, 1_500, false, 1),
                (78, 1_500, false, 1),
                (110, 890, true, 0),
                (130, 870, true, 0),
                (150, 850, true, 0),
                (200, 800, true, 0),
                (240, 760, true, 0),
            ] {
                let det = ok!(fw::FeedDetector::new_boxed(HZ));
                let mut t_us = 1_000u64;
                let mut tier = start_tier;
                let mut win_start_us = t_us;
                let mut win_exec_us = 0u64;
                let mut win_max_run_us = 0u64;
                let mut win_forced_full = false;
                let mut last_full: Option<bool> = None;
                let mut last_tier: Option<u8> = None;
                let mut transitions_after_settle = 0u32;
                let mut scroll_boosts = 0u32;
                let settle_us = 700_000u64;
                let end_us = 3_000_000u64;
                while t_us < end_us {
                    let now_ns = t_us * 1_000;
                    let ff = det.force_full_effort(now_ns);
                    if ff {
                        win_forced_full = true;
                        if !expect_full {
                            scroll_boosts += 1;
                        }
                    }
                    let eff_tier = if ff { 0u8 } else { tier };
                    let full = eff_tier == 0;
                    if t_us >= settle_us
                        && (last_full.is_some_and(|prev| prev != full)
                            || last_tier.is_some_and(|prev| prev != eff_tier))
                    {
                        transitions_after_settle += 1;
                    }
                    last_full = Some(full);
                    last_tier = Some(eff_tier);
                    let freq = match eff_tier {
                        0 => 1578u64,
                        1 => 618,
                        _ => 338,
                    };
                    let q_us = (pass_full_us * 1578).div_ceil(freq);
                    let start = t_us * US;
                    let end = (t_us + q_us) * US;
                    det.note_with_tier(3, start, end, (t_us + q_us) * 1_000, eff_tier == 2);
                    win_exec_us += q_us;
                    win_max_run_us = win_max_run_us.max(q_us);
                    t_us += q_us + gap_us;
                    if t_us - win_start_us >= 200_000 {
                        let share = win_exec_us * 1_000 / (t_us - win_start_us);
                        let graded = !ff && !win_forced_full;
                        if share >= 450 {
                            tier = 0;
                        } else if !graded {
                            if tier == 2 || share < 160 {
                                tier = 1;
                            }
                        } else if tier == 2 {
                            if win_max_run_us >= 8_000 {
                                tier = 0;
                            } else if share >= 120 || win_max_run_us >= 4_000 {
                                tier = 1;
                            }
                        } else if tier == 1 {
                            if share < 60 && win_max_run_us < 2_000 {
                                tier = 2;
                            }
                        } else if share < 160 {
                            tier = 1;
                        }
                        win_forced_full = ff;
                        win_start_us = t_us;
                        win_exec_us = 0;
                        win_max_run_us = 0;
                    }
                }
                eqs!(
                    transitions_after_settle => 0,
                    scroll_boosts => 0,
                    last_full => Some(expect_full),
                    last_tier => Some(expect_tier)
                );
            }
        }
    }

    #[test]
    fn test_feed_detector_duty_ooo_multictx_and_transitions() {
        const HZ: u64 = fence::COMMAND_TIMESTAMP_HZ;
        const US: u64 = HZ / 1_000_000;

        // (d) Out-of-order compute + render retirement keeps duty credit on both
        // end <= global_prev and start < prev_start paths.
        for &(r_start, r_end, c_start, c_end) in &[
            (450u64, 610u64, 0u64, 600u64),
            (590, 610, 0, 600),
            (450, 600, 0, 610),
            (550, 600, 0, 610),
        ] {
            let det = ok!(fw::FeedDetector::new_boxed(HZ));
            let mut t_us = 1_000u64;
            let mut wanted_hits = 0u32;
            let mut full_hits = 0u32;
            let mut samples = 0u32;
            for k in 0..80u32 {
                let now_ns = (t_us + 620) * 1_000;
                det.note(1, (t_us + r_start) * US, (t_us + r_end) * US, now_ns);
                det.note(1, (t_us + c_start) * US, (t_us + c_end) * US, now_ns);
                if k >= 20 {
                    if det.wanted(now_ns) { wanted_hits += 1; }
                    if det.force_full_effort(now_ns) { full_hits += 1; }
                    samples += 1;
                }
                t_us += 1_000;
            }
            eqs!(wanted_hits => samples, full_hits => samples);
        }

        // (e) Shared GPU: 3 interleaved contexts at 16.7% each (50% global) and 8.3% each
        // (25% global) both keep 100% boost via global-or-context duty acceptance.
        for &(nctx, pass_us, period_us) in &[(3u32, 300u64, 600u64), (3, 150, 600)] {
            let det = ok!(fw::FeedDetector::new_boxed(HZ));
            let mut t_us = 1_000u64;
            let mut wanted_hits = 0u32;
            let mut full_hits = 0u32;
            let mut samples = 0u32;
            for k in 0..160u32 {
                let end_ns = (t_us + pass_us) * 1_000;
                det.note(k % nctx, t_us * US, (t_us + pass_us) * US, end_ns);
                if k >= 40 {
                    if det.wanted(end_ns) { wanted_hits += 1; }
                    if det.force_full_effort(end_ns) { full_hits += 1; }
                    samples += 1;
                }
                t_us += period_us;
            }
            eqs!(wanted_hits => samples, full_hits => samples);
        }

        // (f) Scroll (9.1%) -> game transition engages within <= 10 ms across start phases.
        for &game_pass_us in &[150u64, 200, 250, 400] {
            for scroll_passes in [20u32, 23, 27, 31, 35] {
                let det = ok!(fw::FeedDetector::new_boxed(HZ));
                let mut t_us = 1_000u64;
                for _ in 0..scroll_passes {
                    det.note(6, t_us * US, (t_us + 150) * US, (t_us + 150) * 1_000);
                    t_us += 1_650;
                }
                checks!(!det.force_full_effort((t_us - 1_500) * 1_000));
                let t0_ns = t_us * 1_000;
                let mut wanted_lat_ns = None;
                let mut full_lat_ns = None;
                for _ in 0..20 {
                    let end_ns = (t_us + game_pass_us) * 1_000;
                    det.note(6, t_us * US, (t_us + game_pass_us) * US, end_ns);
                    if full_lat_ns.is_none() && det.force_full_effort(end_ns) {
                        full_lat_ns = Some(end_ns - t0_ns);
                    }
                    if wanted_lat_ns.is_none() && det.wanted(end_ns) {
                        wanted_lat_ns = Some(end_ns - t0_ns);
                        break;
                    }
                    t_us += 1_000;
                }
                checks!(
                    full_lat_ns.is_some_and(|ns| ns <= 10_000_000),
                    wanted_lat_ns.is_some_and(|ns| ns <= 10_000_000)
                );
            }
        }

        // Heavy-to-light decay: 200 ms of 50% duty followed continuously by clock-scaled
        // scroll (58/1500 us @ full clock -> 150/1500 us @ light clock) releases cleanly,
        // and a brief >= 2 ms paced gap clears duty_hold so a subsequent 9.1% scroll cannot latch.
        let dec = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut t_us = 1_000u64;
        for _ in 0..200 {
            dec.note(7, t_us * US, (t_us + 500) * US, (t_us + 500) * 1_000);
            t_us += 1_000;
        }
        checks!(dec.wanted((t_us - 500) * 1_000), dec.force_full_effort((t_us - 500) * 1_000));
        for _ in 0..160 {
            let full = dec.force_full_effort(t_us * 1_000);
            let q_us = if full { 58 } else { 150 };
            dec.note(7, t_us * US, (t_us + q_us) * US, (t_us + q_us) * 1_000);
            t_us += q_us + 1_500;
        }
        let end_ns = (t_us - 1_500) * 1_000;
        checks!(!dec.wanted(end_ns), !dec.sustained(end_ns), !dec.force_full_effort(end_ns));

        // Brief 3 ms paced pause after boosted run clears duty_hold before a 9.1% scroll.
        let gap_dec = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut gt_us = 1_000u64;
        for _ in 0..40 {
            gap_dec.note(7, gt_us * US, (gt_us + 400) * US, (gt_us + 400) * 1_000);
            gt_us += 1_000;
        }
        checks!(gap_dec.force_full_effort((gt_us - 600) * 1_000));
        gt_us += 3_000;
        for _ in 0..40 {
            gap_dec.note(7, gt_us * US, (gt_us + 150) * US, (gt_us + 150) * 1_000);
            gt_us += 1_650;
        }
        let gend_ns = (gt_us - 1_500) * 1_000;
        checks!(
            !gap_dec.wanted(gend_ns),
            !gap_dec.sustained(gend_ns),
            !gap_dec.force_full_effort(gend_ns)
        );

        // (g) Nested out-of-order passes must not double-count duty or inflate EWMA busy:
        // outer-retires-first 9.1% union (outer 150 us + nested 120 us every 1650 us) and
        // inner-retires-first two-context 9.1% union (context B 135..147 us retires first,
        // then context A 0..150 us retires second) both stay unboosted on every pass.
        let nest_light = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut nt_us = 1_000u64;
        for _ in 0..80 {
            let end_ns = (nt_us + 150) * 1_000;
            nest_light.note(1, nt_us * US, (nt_us + 150) * US, end_ns);
            nest_light.note(2, (nt_us + 15) * US, (nt_us + 135) * US, end_ns);
            checks!(!nest_light.force_full_effort(end_ns));
            nt_us += 1_650;
        }

        let inner_first = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut it_us = 1_000u64;
        for _ in 0..100 {
            inner_first.note(2, (it_us + 135) * US, (it_us + 147) * US, (it_us + 147) * 1_000);
            let end_ns = (it_us + 150) * 1_000;
            inner_first.note(1, it_us * US, (it_us + 150) * US, end_ns);
            checks!(
                !inner_first.wanted(end_ns),
                !inner_first.sustained(end_ns),
                !inner_first.force_full_effort(end_ns)
            );
            it_us += 1_650;
        }

        // Nested out-of-order pass on a 4 ms + 25% idle (1333 us gap) stream must not inflate
        // EWMA busy and falsely flip wanted() into gpu_bound().
        let nest_bound = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut bt_us = 1_000u64;
        for _ in 0..40 {
            let end_ns = (bt_us + 4_000) * 1_000;
            nest_bound.note(1, bt_us * US, (bt_us + 4_000) * US, end_ns);
            nest_bound.note(2, (bt_us + 200) * US, (bt_us + 3_800) * US, end_ns);
            bt_us += 5_333;
        }
        let bend_ns = (bt_us - 1_333) * 1_000;
        checks!(nest_bound.wanted(bend_ns), !nest_bound.gpu_bound(bend_ns));

        // Paced 120 Hz frames followed by 3-context shared GPU (25% global) still boosts 100%.
        let p_shared = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut ps_us = 1_000u64;
        for _ in 0..20 {
            p_shared.note(0, ps_us * US, (ps_us + 150) * US, (ps_us + 150) * 1_000);
            ps_us += 8_333;
        }
        for k in 0..80u32 {
            let end_ns = (ps_us + 150) * 1_000;
            p_shared.note(k % 3, ps_us * US, (ps_us + 150) * US, end_ns);
            ps_us += 600;
        }
        let ps_end = (ps_us - 450) * 1_000;
        checks!(p_shared.wanted(ps_end), p_shared.force_full_effort(ps_end));
    }

    #[test]
    fn test_feed_detector_120hz_burst_and_ultra_exit_inner_first() {
        const HZ: u64 = fence::COMMAND_TIMESTAMP_HZ;
        const US: u64 = HZ / 1_000_000;

        // (a) Real 120 Hz multi-pass compositor/browser frame burst: 10 overlapping passes
        // across two contexts spanning 562 us inside each 8333 us frame (~6.7% true union
        // duty, 7771 us idle gap). Even though intra-burst streak crosses STREAK_ON (8) with
        // 100% intra-burst duty and zero intra-burst idle, the sub-8 ms burst span must never
        // arm bound(), wanted(), sustained(), or force_full_effort() on any pass of any frame.
        const BURST_PASSES: [(u32, u64, u64); 10] = [
            (33, 0, 180),
            (33, 20, 210),
            (33, 45, 250),
            (33, 75, 295),
            (33, 110, 340),
            (33, 150, 385),
            (33, 195, 430),
            (33, 240, 475),
            (35, 290, 520),
            (35, 340, 562),
        ];
        let burst = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut f_us = 10_000u64;
        for _ in 0..24 {
            for &(ctx, s_off, e_off) in &BURST_PASSES {
                let end_ns = (f_us + e_off) * 1_000;
                burst.note(ctx, (f_us + s_off) * US, (f_us + e_off) * US, end_ns);
                checks!(
                    !burst.wanted(end_ns),
                    !burst.bound(end_ns),
                    !burst.sustained(end_ns),
                    !burst.force_full_effort(end_ns)
                );
            }
            f_us += 8_333;
        }

        // Contrast: genuine GPU-bound 120 Hz workload with >= 8 ms continuous run arms
        // bound() and force_full_effort() immediately on the first pass crossing 8 ms +
        // STREAK_ON, both for overlapping passes and for 120 Hz frames with < 2 ms gaps.
        let gpu_ov = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut ov_us = 10_000u64;
        for k in 0..10u32 {
            let end_ns = (ov_us + 1_100) * 1_000;
            gpu_ov.note(33 + (k & 1), ov_us * US, (ov_us + 1_100) * US, end_ns);
            if k == 8 {
                checks!(gpu_ov.bound(end_ns), gpu_ov.force_full_effort(end_ns));
            }
            ov_us += 900;
        }

        let gpu_120 = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut g_us = 10_000u64;
        for frame in 0..4u32 {
            for p in 0..8u64 {
                let s_us = g_us + p * 1_025;
                let e_us = s_us + 1_020;
                let end_ns = e_us * 1_000;
                gpu_120.note(33, s_us * US, e_us * US, end_ns);
            }
            let fend_ns = (g_us + 8_195) * 1_000;
            if frame >= 1 {
                checks!(gpu_120.bound(fend_ns), gpu_120.force_full_effort(fend_ns));
            }
            g_us += 8_333;
        }

        // (b) Inner-retires-first two-context ULTRA_LIGHT -> LIGHT exit: context B retires
        // first inside context A's span for 100 stretched 338 MHz cycles (ultra_light = true),
        // then switches immediately to 618 MHz timings (ultra_light = false) for both
        // 150/1500 us and 190/1500 us. Context A starts before B's ultra_exit timestamp and
        // must still reset its stretched history so no pass boosts on or after exit.
        for &(pass_light_us, gap_us) in &[(150u64, 1_500u64), (190, 1_500)] {
            let det = ok!(fw::FeedDetector::new_boxed(HZ));
            let pass_ultra_us = (pass_light_us * 618).div_ceil(338);
            let mut t_us = 10_000u64;
            for _ in 0..100 {
                let b_start = t_us + pass_ultra_us - 28;
                let b_end = t_us + pass_ultra_us - 6;
                det.note_with_tier(2, b_start * US, b_end * US, b_end * 1_000, true);
                checks!(
                    !det.wanted(b_end * 1_000),
                    !det.bound(b_end * 1_000),
                    !det.sustained(b_end * 1_000),
                    !det.force_full_effort(b_end * 1_000)
                );
                let a_end = t_us + pass_ultra_us;
                det.note_with_tier(1, t_us * US, a_end * US, a_end * 1_000, true);
                checks!(
                    !det.wanted(a_end * 1_000),
                    !det.bound(a_end * 1_000),
                    !det.sustained(a_end * 1_000),
                    !det.force_full_effort(a_end * 1_000)
                );
                t_us += pass_ultra_us + gap_us;
            }
            for _ in 0..100 {
                let b_start = t_us + pass_light_us - 15;
                let b_end = t_us + pass_light_us - 3;
                det.note_with_tier(2, b_start * US, b_end * US, b_end * 1_000, false);
                checks!(
                    !det.wanted(b_end * 1_000),
                    !det.bound(b_end * 1_000),
                    !det.sustained(b_end * 1_000),
                    !det.force_full_effort(b_end * 1_000)
                );
                let a_end = t_us + pass_light_us;
                det.note_with_tier(1, t_us * US, a_end * US, a_end * 1_000, false);
                checks!(
                    !det.wanted(a_end * 1_000),
                    !det.bound(a_end * 1_000),
                    !det.sustained(a_end * 1_000),
                    !det.force_full_effort(a_end * 1_000)
                );
                t_us += pass_light_us + gap_us;
            }
        }
    }

    #[test]
    fn test_feed_detector_same_context_overlap_cycle_alignment() {
        const HZ: u64 = fence::COMMAND_TIMESTAMP_HZ;
        const US: u64 = HZ / 1_000_000;

        // Same-context overlapping scroll cases that previously over-counted N+1 busy bursts
        // over N periods in the per-context sliding window:
        // (1) [0, 100] + [50, 190] every 1690 us in LIGHT (11.2% true duty < 12%),
        // (2) inner-first [175, 187] then [0, 190] every 1690 us in LIGHT (11.2% < 12%),
        // (3) [0, 200] + [100, 366] every 1866 us in ULTRA_LIGHT (19.6% < 20%).
        let cases: &[([(u64, u64); 2], u64, bool)] = &[
            ([(0, 100), (50, 190)], 1_690, false),
            ([(175, 187), (0, 190)], 1_690, false),
            ([(0, 200), (100, 366)], 1_866, true),
        ];
        for &(passes, period_us, ultra_light) in cases {
            let det = ok!(fw::FeedDetector::new_boxed(HZ));
            let mut t_us = 10_000u64;
            for _ in 0..100 {
                for &(s_off, e_off) in &passes {
                    let end_ns = (t_us + e_off) * 1_000;
                    det.note_with_tier(
                        33,
                        (t_us + s_off) * US,
                        (t_us + e_off) * US,
                        end_ns,
                        ultra_light,
                    );
                    checks!(
                        !det.wanted(end_ns),
                        !det.bound(end_ns),
                        !det.sustained(end_ns),
                        !det.force_full_effort(end_ns)
                    );
                }
                t_us += period_us;
            }
        }

        // Positive control: continuous self-overlapping GPU-bound work on a single context
        // keeps ctx_lo <= rs and arms immediately once >= 8 ms and STREAK_ON are reached.
        let gpu_self_ov = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut ov_us = 10_000u64;
        for k in 0..24u32 {
            let end_ns = (ov_us + 1_100) * 1_000;
            gpu_self_ov.note(33, ov_us * US, (ov_us + 1_100) * US, end_ns);
            if k >= 8 {
                checks!(
                    gpu_self_ov.bound(end_ns),
                    gpu_self_ov.sustained(end_ns),
                    gpu_self_ov.force_full_effort(end_ns)
                );
            }
            ov_us += 900;
        }
    }

    #[test]
    fn test_feed_detector_halving_and_paced_gpu_bound_frames() {
        const HZ: u64 = fence::COMMAND_TIMESTAMP_HZ;
        const US: u64 = HZ / 1_000_000;

        // (a) 100% continuous overlapping GPU load past 16 ms halving after a ~9 ms low-duty
        // prefix (so cur_lo > new_rs after halving). Running 60 ms past BOUND_LINGER_NS (20 ms)
        // proves boost keeps refreshing across every halving without dropping mid-frame.
        let cont = ok!(fw::FeedDetector::new_boxed(HZ));
        let base = 10_000u64;
        for i in 0..5u64 {
            let s = base + i * 1_800;
            cont.note(1, s * US, (s + 150) * US, (s + 150) * 1_000);
        }
        let burst_s = base + 9_000;
        for k in 0..120u32 {
            let s = burst_s + u64::from(k) * 500;
            let e = s + 1_000;
            let end_ns = e * 1_000;
            cont.note(1, s * US, e * US, end_ns);
            if k >= 10 {
                checks!(cont.sustained(end_ns), cont.force_full_effort(end_ns));
            }
            if k >= 40 {
                checks!(cont.bound(end_ns));
            }
        }

        // (b) Heavy 60 fps frames: brief pre-pass + < 2 ms CPU gap + 13 ms continuous overlapping
        // GPU render (~79% GPU busy, paced VSync gap) must boost all 25/25 frames.
        for &(pre_us, gap_us, step_us, nctx) in &[
            (100u64, 1_100u64, 500u64, 1u32),
            (100, 1_500, 400, 2),
        ] {
            let det = ok!(fw::FeedDetector::new_boxed(HZ));
            let mut f_us = 10_000u64;
            let mut boosted = 0u32;
            let n_passes = (12_000 / step_us) + 1;
            for _ in 0..25u32 {
                det.note(1, f_us * US, (f_us + pre_us) * US, (f_us + pre_us) * 1_000);
                let r0 = f_us + pre_us + gap_us;
                let mut last_e = r0;
                for p in 0..n_passes {
                    let s = r0 + p * step_us;
                    let e = s + 1_000;
                    det.note(1 + (p as u32 % nctx), s * US, e * US, e * 1_000);
                    last_e = e;
                }
                let fend_ns = last_e * 1_000;
                if det.bound(fend_ns) && det.sustained(fend_ns) && det.force_full_effort(fend_ns) {
                    boosted += 1;
                }
                f_us += 16_667;
            }
            eqs!(boosted => 25);
        }

        // (c) 4.0-7.9 ms 60/120 fps GPU-bound frames with >= 2 ms VSync gaps keep 25/25 boosted
        // frames in both LIGHT and ULTRA_LIGHT tiers, and an 8.2 ms multi-context frame keeps
        // 25/25 boosted frames even though its final pass starts before 8000 us.
        for &(busy_us, period_us, passes) in &[
            (4_000u64, 8_333u64, 10u64),
            (5_000, 8_333, 10),
            (6_300, 8_333, 12),
            (4_000, 16_667, 10),
            (5_000, 16_667, 10),
            (7_900, 16_667, 16),
        ] {
            for &ultra_light in &[false, true] {
                let det = ok!(fw::FeedDetector::new_boxed(HZ));
                let mut f_us = 10_000u64;
                let mut boosted = 0u32;
                let pass_us = busy_us / passes;
                for _ in 0..25u32 {
                    let mut t = f_us;
                    for _ in 0..passes {
                        det.note_with_tier(
                            1, t * US, (t + pass_us) * US, (t + pass_us) * 1_000, ultra_light,
                        );
                        t += pass_us;
                    }
                    let fend_ns = t * 1_000;
                    if det.bound(fend_ns) && det.sustained(fend_ns) && det.gpu_bound(fend_ns) {
                        boosted += 1;
                    }
                    f_us += period_us;
                }
                eqs!(boosted => 25);
            }
        }

        let det_mc = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut mc_us = 10_000u64;
        let mut boosted_mc = 0u32;
        for _ in 0..25u32 {
            let mut t = mc_us;
            for p in 0..10u32 {
                det_mc.note(1 + (p & 1), t * US, (t + 820) * US, (t + 820) * 1_000);
                t += 820;
            }
            let fend_ns = t * 1_000;
            if det_mc.bound(fend_ns) && det_mc.sustained(fend_ns) && det_mc.gpu_bound(fend_ns) {
                boosted_mc += 1;
            }
            mc_us += 16_667;
        }
        eqs!(boosted_mc => 25);

        // Contrast: sparse 1.5 ms 10-pass desktop bursts at 60/120 Hz remain unboosted (0/25).
        for &(burst_us, period_us) in &[(562u64, 8_333u64), (1_500, 16_667)] {
            let sparse = ok!(fw::FeedDetector::new_boxed(HZ));
            let mut s_us = 10_000u64;
            for _ in 0..25u32 {
                let step = burst_us / 12;
                let dur = step * 3;
                for p in 0..10u64 {
                    let s = s_us + p * step;
                    let e = (s + dur).min(s_us + burst_us);
                    sparse.note(33 + (p as u32 & 1), s * US, e * US, e * 1_000);
                    checks!(
                        !sparse.wanted(e * 1_000),
                        !sparse.bound(e * 1_000),
                        !sparse.sustained(e * 1_000),
                        !sparse.force_full_effort(e * 1_000)
                    );
                }
                s_us += period_us;
            }
        }
    }

    #[test]
    fn test_feed_detector_ooo_interval_union_and_context_end() {
        const HZ: u64 = fence::COMMAND_TIMESTAMP_HZ;
        const US: u64 = HZ / 1_000_000;

        // (a) Late pre-idle OOO pass retiring after a >= 2 ms paced gap must not poison the busy
        // EWMA and falsely flip a subsequent refill-bound stream from wanted() into gpu_bound().
        let late = ok!(fw::FeedDetector::new_boxed(HZ));
        late.note(1, 1_000 * US, 1_200 * US, 1_200_000);
        // 130 ms paced gap, then a 25% refill-bound stream (250 us pass / 750 us gap).
        // Inject a 120 ms pre-idle OOO pass [1500, 121500] right after the first post-idle
        // pass so poisoning self.busy exceeds refill_bound and turnaround_exposed at STREAK_ON.
        let mut lt_us = 131_200u64;
        late.note(1, lt_us * US, (lt_us + 250) * US, (lt_us + 250) * 1_000);
        late.note(2, 1_500 * US, 121_500 * US, (lt_us + 260) * 1_000);
        lt_us += 1_000;
        for _ in 0..9u32 {
            late.note(1, lt_us * US, (lt_us + 250) * US, (lt_us + 250) * 1_000);
            lt_us += 1_000;
        }
        let lend_ns = (lt_us - 750) * 1_000;
        checks!(late.wanted(lend_ns), !late.gpu_bound(lend_ns));

        // (b) Disjoint OOO pass ([1000, 1200], [2000, 2200], then OOO [1300, 1400]) must preserve
        // the [1400, 2000] idle gap so subsequent work inside [1400, 2000] still gets duty credit.
        // Without gap preservation, [300, 900] would be dropped, leaving duty at 150/1750 (8.6%)
        // and failing to boost; with gap preservation, duty is 750/1750 (42.9%) and boosts.
        let disj = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut dt_us = 10_000u64;
        for _ in 0..24u32 {
            disj.note(1, dt_us * US, (dt_us + 50) * US, (dt_us + 50) * 1_000);
            let hi_end_ns = (dt_us + 1_650) * 1_000;
            disj.note(1, (dt_us + 1_600) * US, (dt_us + 1_650) * US, hi_end_ns);
            disj.note(1, (dt_us + 100) * US, (dt_us + 150) * US, hi_end_ns + 1_000);
            disj.note(1, (dt_us + 300) * US, (dt_us + 900) * US, hi_end_ns + 2_000);
            dt_us += 1_750;
        }
        let dend_ns = (dt_us - 100) * 1_000;
        checks!(disj.wanted(dend_ns), disj.force_full_effort(dend_ns));

        // Contrasting sparse disjoint OOO stream (50 + 50 + 50 = 150 us per 1750 us = 8.6% < 12%)
        // must stay unboosted.
        let disj_sparse = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut st_us = 10_000u64;
        for _ in 0..40u32 {
            disj_sparse.note(1, st_us * US, (st_us + 50) * US, (st_us + 50) * 1_000);
            let hi_end_ns = (st_us + 1_650) * 1_000;
            disj_sparse.note(1, (st_us + 1_600) * US, (st_us + 1_650) * US, hi_end_ns);
            disj_sparse.note(1, (st_us + 100) * US, (st_us + 150) * US, hi_end_ns + 1_000);
            checks!(
                !disj_sparse.wanted(hi_end_ns + 1_000),
                !disj_sparse.bound(hi_end_ns + 1_000),
                !disj_sparse.force_full_effort(hi_end_ns + 1_000)
            );
            st_us += 1_750;
        }

        // (c) prefix == 0 with start < old_covered_lo across an earlier idle gap ([1100, 2000])
        // must not pull covered_lo backward and zero global duty across BOUND_LINGER_NS (20 ms).
        // Rotating across 10 contexts keeps per-context streak < STREAK_ON so global duty decides.
        let pzero = ok!(fw::FeedDetector::new_boxed(HZ));
        pzero.note(1, 1_000 * US, 1_100 * US, 1_100_000);
        pzero.note(2, 2_000 * US, 3_000 * US, 3_000_000);
        pzero.note(3, 3_000 * US, 4_000 * US, 4_000_000);
        for k in 1..=50u64 {
            let e = 4_000 + k * 500;
            pzero.note(1 + (k as u32 % 10), 1_050 * US, e * US, e * 1_000);
            if k >= 12 {
                checks!(pzero.bound(e * 1_000), pzero.sustained(e * 1_000));
            }
        }

        // (d) On end <= global_prev, context_end[slot] must advance so a context running under a
        // longer concurrent context does not see stale gaps (>= 2 ms) and false ctx_paced resets.
        // Context 2 runs 200 us once every 3600 us (paced >= 2 ms, never arms alone) timed right
        // after ctx 1's k%3==1 pass so that pass retires with end <= global_prev. Context 1 runs
        // 400 us every 1200 us (800 us gap < 2 ms); a stale context_end[1] creates a 2000 us gap.
        let ctx_adv = ok!(fw::FeedDetector::new_boxed(HZ));
        let mut ct_us = 10_000u64;
        for k in 0..30u32 {
            if k % 3 == 1 {
                ctx_adv.note(2, (ct_us + 400) * US, (ct_us + 600) * US, (ct_us + 600) * 1_000);
            }
            let s = ct_us;
            let e = s + 400;
            let now_ns = if k % 3 == 1 { (ct_us + 600) * 1_000 } else { e * 1_000 };
            ctx_adv.note(1, s * US, e * US, now_ns);
            ct_us += 1_200;
        }
        let cend_ns = (ct_us - 800) * 1_000;
        checks!(ctx_adv.wanted(cend_ns), ctx_adv.sustained(cend_ns));

        // (e) Overlapping pass starting >= 2 ms earlier than a short pass that retired first
        // must still credit the contiguous [u_lo, covered_lo] busy prefix in both retire orders
        // (including when the long pass ends at or before global_prev).
        for &(period_us, short_s, short_e, long_e, tail_s) in &[
            (8_333u64, 3_200u64, 3_300u64, 3_500u64, 3_500u64), // 120 fps 4.5 ms
            (16_667u64, 6_400u64, 6_500u64, 6_800u64, 6_800u64), // 60 fps 7.8 ms
            (8_333u64, 3_200u64, 3_500u64, 3_470u64, 3_500u64), // 120 fps end <= global_prev
        ] {
            for &short_first in &[true, false] {
                let ov = ok!(fw::FeedDetector::new_boxed(HZ));
                let mut boosted = 0u32;
                let mut base_us = 20_000u64;
                for _ in 0..30u32 {
                    if short_first {
                        ov.note(
                            2,
                            (base_us + short_s) * US,
                            (base_us + short_e) * US,
                            (base_us + short_e) * 1_000,
                        );
                        ov.note(
                            1,
                            base_us * US,
                            (base_us + long_e) * US,
                            (base_us + short_e.max(long_e)) * 1_000,
                        );
                    } else {
                        ov.note(
                            1,
                            base_us * US,
                            (base_us + long_e) * US,
                            (base_us + long_e) * 1_000,
                        );
                        ov.note(
                            2,
                            (base_us + short_s) * US,
                            (base_us + short_e) * US,
                            (base_us + short_e.max(long_e)) * 1_000,
                        );
                    }
                    let mut last_ns = (base_us + short_e.max(long_e)) * 1_000;
                    for k in 0..10u64 {
                        let ts = base_us + tail_s + k * 100;
                        let te = ts + 100;
                        last_ns = te * 1_000;
                        ov.note(1, ts * US, te * US, last_ns);
                    }
                    if ov.bound(last_ns) && ov.sustained(last_ns) && ov.gpu_bound(last_ns) {
                        boosted += 1;
                    }
                    base_us += period_us;
                }
                eqs!(boosted => 30);
            }
        }
    }

    #[test]
    fn test_sksm_clpc_steady_until_fast_path() {
        use power::{
            sksm_clpc_schedule, sksm_clpc_steady_until, ClpcBusyAction as A, ClpcBusyShare,
            CLPC_BUSY_WINDOW_NS as WIN,
        };
        const T0: u64 = 10_000_000_000;
        const MS: u64 = 1_000_000;

        let mut s = ClpcBusyShare::new();
        eqs!(sksm_clpc_steady_until(s.steady_until(), true) => 0);

        // Initial publish starts a busy window at top; steady fast path arms only once the
        // periodic service timer is armed.
        eqs!(s.on_publish(T0) => None);
        eqs!(sksm_clpc_steady_until(s.steady_until(), false) => 0);
        let (_, armed) = sksm_clpc_schedule(None, T0, s.next_check(T0), false);
        eqs!(sksm_clpc_steady_until(s.steady_until(), armed.is_some()) => T0 + WIN);

        // Window close at 100% busy (active) advances the steady deadline by another window;
        // an inactive service tick must not arm the fast path.
        eqs!(s.on_service(T0 + WIN, true) => Some(A::Set(1000)));
        eqs!(sksm_clpc_steady_until(s.steady_until(), true) => T0 + 2 * WIN);
        eqs!(sksm_clpc_steady_until(s.steady_until(), false) => 0);

        // Drain clears busy_since -> steady_until() drops to None -> 0. Keep the idle tail
        // below `CLPC_BUSY_IDLE_RESET_NS` (100 ms) so the window closes below top (55% busy)
        // instead of clearing on idle.
        eqs!(s.on_drain(T0 + WIN + 110 * MS) => None);
        eqs!(sksm_clpc_steady_until(s.steady_until(), true) => 0);

        // A below-top window (55% busy) keeps steady_until() at None -> 0 so early-lift checks
        // still take the slow path until lifted back to top.
        eqs!(s.on_service(T0 + 2 * WIN, false) => Some(A::Set(550)));
        eqs!(s.on_publish(T0 + 2 * WIN + MS) => None);
        eqs!(sksm_clpc_steady_until(s.steady_until(), true) => 0);

        // Clear drops steady back to 0.
        s.clear_active();
        eqs!(sksm_clpc_steady_until(s.steady_until(), true) => 0);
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
                sksm_rings: empty(),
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
                TARGET, MAX_MW, MAX_MW, 70_000, clamped, 0, profile, temp, false, idle, now,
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

    /// When macsmc-hwmon owns an active macsmc_fans zone, M5ThermalState delegates chassis
    /// fan curves to macsmc-hwmon (releasing any prior GPU fan request once) while keeping
    /// the GPU power-budget PI controller and CLPC caps unchanged.
    #[test]
    fn test_m5_thermal_fans_managed_delegation() {
        use fw::{M5FanRequest, M5PowerProfile, M5ThermalState};

        const T: u64 = 1_000_000_000;
        const TARGET: Option<i32> = Some(100_000);
        const MAX_MW: u32 = 120_000;

        let mut st = M5ThermalState::new();
        /* Hot ticks across all profiles emit no fan request when macsmc_fans manages fans. */
        for (i, (profile, temp)) in [
            (M5PowerProfile::Performance, 94_000),
            (M5PowerProfile::Performance, 98_000),
            (M5PowerProfile::Balanced, 100_000),
            (M5PowerProfile::LowPower, 104_000),
        ]
        .iter()
        .enumerate()
        {
            let (bud, req) = st.step(
                TARGET, MAX_MW, MAX_MW, 80_000, false, 0, *profile, Some(*temp), true, false,
                (i as u64 + 1) * T,
            );
            eqs!(req => None);
            if *temp >= 96_000 {
                checks!(bud.is_some());
            }
        }
        checks!(!st.fans_active);

        /* Transition from unmanaged -> managed releases any prior GPU fan request once. */
        let mut st = M5ThermalState::new();
        let (_, req) = st.step(
            TARGET, MAX_MW, MAX_MW, 70_000, false, 0, M5PowerProfile::Performance, Some(96_000),
            false, false, T,
        );
        eqs!(req => Some(M5FanRequest { permille: 1000, immediate: false }));
        st.fans_active = true;
        st.fans_profile = Some(M5PowerProfile::Performance);

        let (_, req) = st.step(
            TARGET, MAX_MW, MAX_MW, 70_000, false, 0, M5PowerProfile::Performance, Some(98_000),
            true, false, 2 * T,
        );
        eqs!(req => Some(M5FanRequest { permille: 0, immediate: true }));
        st.fans_active = false;
        st.fans_profile = None;

        let (bud, req) = st.step(
            TARGET, MAX_MW, MAX_MW, 70_000, false, 0, M5PowerProfile::Performance, Some(98_000),
            true, false, 3 * T,
        );
        eqs!(req => None);
        checks!(bud.is_some());
        eqs!(st.desired_fan_target_offset_mc(true, false) => 0);

        /* SKSM emergency clamp produces a non-zero target offset hint while active & managed. */
        let (_, req) = st.step(
            TARGET, MAX_MW, MAX_MW, 70_000, true, 0, M5PowerProfile::Balanced, Some(98_000),
            true, false, 4 * T,
        );
        eqs!(req => None);
        eqs!(st.desired_fan_target_offset_mc(true, false) => 1_000);
        /* Idle or unmanaged clears the forwarded offset back to 0. */
        eqs!(st.desired_fan_target_offset_mc(true, true) => 0);
        eqs!(st.desired_fan_target_offset_mc(false, false) => 0);
    }

    /// The first engage takes off the power that is heating the die, never more than 2/5 of the
    /// draw, and a power reading between passes does not lower the draw.
    #[test]
    fn test_m5_thermal_cold_engage() {
        use fw::{M5PowerProfile::Performance, M5ThermalState};

        const T: u64 = 1_000_000_000;
        const MAX_MW: u32 = 196_098;

        /* Approach 96 C at `rise` mC/s for 30 s and return the first budget. Every eighth power
         * reading is the 80 W draw, the others are `low`. */
        let engage = |rise: i32, low: u32, peak: u32| {
            let mut st = M5ThermalState::new();
            let mut first = None;
            for i in 0..=30i32 {
                let power = if i % 8 == 0 { peak } else { low };
                first = st.step(
                    Some(100_000), MAX_MW, MAX_MW, power, false, 0, Performance,
                    Some(96_000 - (30 - i) * rise), false, false, (i as u64 + 1) * T,
                ).0;
                checks!(i == 30 || first.is_none());
            }
            first
        };
        eqs!(
            /* Barely rising: the budget starts at the draw. */
            engage(100, 2_000, 80_000) => Some(80_000),
            /* 1 C/s: 80 W - 18 W, + 6 W proportional, + 0.4 W integral, - 2 W for the rise. */
            engage(1_000, 2_000, 80_000) => Some(66_250),
            /* 3 C/s: the lowest start, 48 W + 6 W + 0.4 W - 6 W. */
            engage(3_000, 2_000, 80_000) => Some(48_250),
            /* No power reading: the lowest start of the 40 W minimum ceiling. */
            engage(100, 0, 0) => Some(30_000),
        );

        /* Engaging without a temperature history uses the lowest start too. */
        let mut st = M5ThermalState::new();
        eqs!(
            st.step(
                Some(100_000), MAX_MW, MAX_MW, 80_000, false, 0, Performance, Some(96_000), false,
                false, T,
            ).0 => Some(54_250),
        );
    }

    /// Closed loop on a one-pole die (0.56 C/W, 10 s) with the budget followed one tick late:
    /// strong cooling keeps most of the draw, and weak cooling still settles at the target.
    #[test]
    fn test_m5_thermal_closed_loop() {
        use fw::{M5PowerProfile::Performance, M5ThermalState};

        const MAX_MW: u32 = 196_098;
        const DRAW_MW: i64 = 80_000;

        /* (ambient mC, lowest budget allowed while the die settles, highest temperature). */
        for (ambient_mc, min_mw, peak_mc) in [
            (57_000i64, 66_000, 101_000),
            (75_000, 40_000, 102_000),
        ] {
            let mut st = M5ThermalState::new();
            let mut temp_mc = 60_000i64.max(ambient_mc);
            let (mut budget, mut power, mut lowest) = (i64::from(MAX_MW), DRAW_MW, DRAW_MW);
            for i in 1..=180u64 {
                let word = if i % 5 == 0 { power } else { power / 10 };
                let live = budget as u32;
                if let Some(mw) = st.step(
                    Some(100_000), live, MAX_MW, word as u32, false, 0, Performance,
                    Some(temp_mc as i32), false, false, i * 1_000_000_000,
                ).0 { budget = i64::from(mw); }
                temp_mc += (ambient_mc + power * 56 / 100 - temp_mc) / 10;
                power = budget.min(DRAW_MW);
                lowest = lowest.min(power);
                checks!(temp_mc <= peak_mc);
            }
            checks!(lowest >= min_mw, (99_000..=100_500).contains(&temp_mc));
        }
    }

    /// Re-engaging after learning a high budget under strong cooling must still respect the heat
    /// balance if cooling later weakens, and out-of-range power glitches must not poison the draw.
    #[test]
    fn test_m5_thermal_warm_reengage_weak_cooling() {
        use fw::{M5PowerProfile::{Balanced, Performance}, M5ThermalState};

        const T: u64 = 1_000_000_000;
        const MAX_MW: u32 = 196_098;
        let mut st = M5ThermalState::new();
        let mut now = 0u64;

        /* 1. Learn a high steady-state budget (~70 W) under strong cooling (Performance). */
        let mut temp_mc = 70_000i32;
        let mut budget_mw = 80_000i64;
        for _ in 0..90 {
            now += 1;
            let draw = budget_mw.min(80_000);
            let eq = 60_000 + (draw * 560 / 1000) as i32;
            temp_mc += (eq - temp_mc) / 10;
            if let Some(b) = st.step(
                Some(100_000), MAX_MW, MAX_MW, draw as u32, false, 0, Performance, Some(temp_mc),
                false, false, now * T,
            ).0 {
                budget_mw = i64::from(b);
            }
        }
        checks!(st.converged_mw() >= 65_000);

        /* 2. Go idle so the die cools and recent_power_mw clears. */
        now += 1;
        let _ = st.step(
            Some(100_000), MAX_MW, MAX_MW, 0, false, 0, Balanced, Some(75_000), false, true,
            now * T,
        );

        /* 3. Re-engage under much weaker cooling (75 C ambient, Balanced) with a bogus u32::MAX
         *    power glitch mixed in: heat-balance cap must prevent > 103 C overshoot. */
        temp_mc = 75_000;
        budget_mw = 80_000;
        let mut peak_mc = temp_mc;
        for i in 0..90 {
            now += 1;
            let draw = budget_mw.min(80_000);
            let eq = 75_000 + (draw * 560 / 1000) as i32;
            temp_mc += (eq - temp_mc) / 10;
            peak_mc = peak_mc.max(temp_mc);
            let reported = if i == 4 { u32::MAX } else { draw as u32 };
            if let Some(b) = st.step(
                Some(100_000), MAX_MW, MAX_MW, reported, false, 0, Balanced, Some(temp_mc), false,
                false, now * T,
            ).0 {
                budget_mw = i64::from(b);
            }
        }
        checks!(peak_mc <= 103_000, (99_000..=101_000).contains(&temp_mc));
    }

    /// J704 describes a low-power cap but no passive trip: the cap applies while the GPU is
    /// busy, no temperature engages the PI controller, and idle restores the maximum.
    #[test]
    fn test_m5_cap_without_passive_trip() {
        use fw::{M5PowerProfile::{Balanced, LowPower}, M5ThermalState};

        const T: u64 = 1_000_000_000;
        let max = ok!(chip::select_t8142_for_opp_count(14)).max_power_budget;
        let mut st = M5ThermalState::new();
        let mut step = |live, cap, profile, idle, now| {
            let (budget, fans) = st.step(
                None, live, max, 0, false, cap, profile, None, false, idle, now * T,
            );
            checks!(fans.is_none());
            budget
        };
        eqs!(
            step(max, 0, Balanced, false, 1) => None,
            step(max, 25_000, LowPower, false, 2) => Some(25_000),
            step(25_000, 25_000, LowPower, false, 3) => None,
            step(max, 25_000, LowPower, false, 4) => Some(25_000),
            step(25_000, 25_000, LowPower, true, 5) => Some(max),
            step(max, 25_000, LowPower, false, 6) => Some(25_000),
            step(25_000, 0, Balanced, false, 7) => Some(max),
            step(max, 0, Balanced, false, 8) => None,
            step(max, 7_875, LowPower, false, 9) => Some(7_750),
            step(7_750, 2_250, LowPower, false, 10) => Some(2_250),
        );
    }

    #[test]
    fn test_m5_thermal_feedback_loss() {
        use fw::{M5PowerProfile::{Balanced, LowPower, Performance}, M5ThermalState};

        const T: u64 = 1_000_000_000;
        const TARGET: Option<i32> = Some(100_000);
        const MAX: u32 = 345_262;

        // Lose just the temperature, or the whole provider including the passive trip.
        for missing in [TARGET, None] {
            let mut st = M5ThermalState::new();
            let mut step = |trip, temp, live, cap, profile, idle, tick: u64| {
                st.step(trip, live, MAX, 80_000, false, cap, profile, temp, true, idle, tick * T).0
            };
            let hot = ok!(step(TARGET, Some(105_000), MAX, 0, Balanced, false, 1));
            checks!(hot > 10_000 && hot < MAX);
            eqs!(
                // One miss holds the hot budget. Sustained loss applies the PI floor
                // and reasserts it if firmware rewrites the live word.
                step(missing, None, hot, 0, Balanced, false, 2) => None,
                step(missing, None, hot, 0, Balanced, false, 3) => Some(10_000),
                step(missing, None, MAX, 0, Balanced, false, 4) => Some(10_000),
                // A tighter CLPC cap takes effect immediately and stays until a good sample.
                step(missing, None, 10_000, 7_500, LowPower, false, 5) => Some(7_500),
                step(missing, None, 7_500, 0, Performance, false, 6) => None,
            );
            let recovered = ok!(step(TARGET, Some(98_000), 7_500, 0, Performance, false, 7));
            checks!(recovered > 10_000 && recovered < MAX);
            eqs!(
                step(missing, None, recovered, 0, Performance, false, 8) => None,
                step(TARGET, Some(60_000), recovered, 0, Performance, false, 9) => Some(MAX),
                // A cold die can heat up during a prolonged outage. Idle still releases.
                step(missing, None, MAX, 0, Performance, false, 10) => None,
                step(missing, None, MAX, 0, Performance, false, 11) => Some(10_000),
                step(None, None, 10_000, 0, Performance, true, 12) => Some(MAX),
                step(None, None, MAX, 0, Performance, false, 13) => None,
                step(None, None, MAX, 0, Performance, false, 14) => Some(10_000),
            );
        }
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
                TARGET, live, max_mw, 0, false, 0, M5PowerProfile::Balanced, Some(95_000), false,
                false, T,
            );
            eqs!(pub_mw => None);

            /* At engage (96 C): PI engages below max_mw in 250 mW steps. */
            let (pub_mw, _) = st.step(
                TARGET, live, max_mw, 0, false, 0, M5PowerProfile::Balanced, Some(96_000), false,
                false, 2 * T,
            );
            let engaged = ok!(pub_mw);
            checks!(engaged >= 10_000 && engaged < max_mw && engaged % 250 == 0);
            live = engaged;

            /* Sustained heat above target drives budget further down, never below 10 W floor. */
            let (pub_mw, _) = st.step(
                TARGET, live, max_mw, 0, false, 0, M5PowerProfile::Balanced, Some(103_000), false,
                false, 3 * T,
            );
            let hot = ok!(pub_mw);
            checks!(hot >= 10_000 && hot < engaged && hot % 250 == 0);
            live = hot;

            /* Firmware emergency clamp holds the live budget steady without releasing. */
            let (pub_mw, _) = st.step(
                TARGET, live, max_mw, 0, true, 0, M5PowerProfile::Balanced, Some(101_000), false,
                false, 4 * T,
            );
            eqs!(pub_mw => None);

            /* CLPC low-power cap below current budget clamps further. */
            let (pub_mw, _) = st.step(
                TARGET, live, max_mw, 0, false, 11_000, M5PowerProfile::LowPower, Some(92_000),
                false, false, 5 * T,
            );
            let capped = ok!(pub_mw);
            checks!(capped <= 11_000 && capped % 250 == 0);
            live = capped;

            /* Idle restores exact calibrated maximum budget. */
            let (pub_mw, _) = st.step(
                TARGET, live, max_mw, 0, false, 0, M5PowerProfile::Balanced, None, false, true,
                6 * T,
            );
            eqs!(pub_mw => Some(max_mw));
        }
    }

    /// Warm profile upgrades and light-to-heavy GPU transitions on M5 Pro/Max/Ultra must not
    /// stay trapped at a low 40 W ceiling once cooling or workload headroom increases.
    #[test]
    fn test_m5_thermal_ceiling_recovery() {
        use fw::{M5PowerProfile::{Balanced, LowPower, Performance}, M5ThermalState};

        const T: u64 = 1_000_000_000;
        const TARGET: Option<i32> = Some(100_000);
        const MAX_MW: u32 = 196_098;

        /* 1. Warm upgrade LowPower (25 W) -> Performance while temp = 98 C (< target):
         *    budget unlocks to MAX_MW immediately instead of re-latching a 40 W ceiling. */
        let mut st = M5ThermalState::new();
        let mut live = MAX_MW;
        for i in 1..=16u64 {
            if let Some(b) = st.step(
                TARGET, live, MAX_MW, 25_000, false, 30_000, LowPower, Some(98_000), false, false,
                i * T,
            ).0 {
                live = b;
            }
        }
        checks!(live <= 30_000);
        let (upg_pub, upg_fan) = st.step(
            TARGET, live, MAX_MW, 25_000, false, 0, Performance, Some(98_000), false, false, 17 * T,
        );
        eqs!(upg_pub => Some(MAX_MW));
        checks!(upg_fan.is_some_and(|f| f.permille == 1000));
        live = MAX_MW;
        /* Next tick sees the real heavy draw (110 W): ceiling reflects 110 W, not 40 W. */
        let (next_pub, _) = st.step(
            TARGET, live, MAX_MW, 110_000, false, 0, Performance, Some(98_000), false, false,
            18 * T,
        );
        let next_mw = ok!(next_pub);
        checks!(st.ceiling_mw() >= 110_000, next_mw >= 66_000);

        /* 2. Warm upgrade Balanced -> Performance while already above target (101 C):
         *    ceiling unlocks to MAX_MW (never trapped at 60 W), and cooling below target
         *    climbs smoothly past the old Balanced power. */
        let mut st = M5ThermalState::new();
        let mut live = MAX_MW;
        for i in 1..=20u64 {
            if let Some(b) = st.step(
                TARGET, live, MAX_MW, 60_000, false, 0, Balanced, Some(100_000), false, false,
                i * T,
            ).0 {
                live = b;
            }
        }
        let pre_upg = live;
        if let Some(b) = st.step(
            TARGET, live, MAX_MW, 60_000, false, 0, Performance, Some(101_000), false, false,
            21 * T,
        ).0 {
            live = b;
        }
        eqs!(st.ceiling_mw() => i64::from(MAX_MW));
        for i in 22..=120u64 {
            if let Some(b) = st.step(
                TARGET, live, MAX_MW, live, false, 0, Performance, Some(95_000), false, false,
                i * T,
            ).0 {
                live = b;
            }
        }
        checks!(live > pre_upg + 30_000);

        /* 3. CPU-heated die / light-to-heavy GPU transition (15 W draw hits 96 C -> latches
         *    40 W ceiling, then GPU ramps heavy while die stays at 95 C >= 93 C release):
         *    ceiling_mw and budget must climb past 80 W instead of pinning at 40 W. */
        let mut st = M5ThermalState::new();
        let mut live = MAX_MW;
        for i in 1..=4u64 {
            let _ = st.step(
                TARGET, live, MAX_MW, 15_000, false, 0, Performance, Some(94_000), false, false,
                i * T,
            );
        }
        if let Some(b) = st.step(
            TARGET, live, MAX_MW, 15_000, false, 0, Performance, Some(96_000), false, false, 5 * T,
        ).0 {
            live = b;
        }
        eqs!(st.ceiling_mw() => 40_000);
        for i in 6..=150u64 {
            if let Some(b) = st.step(
                TARGET, live, MAX_MW, live, false, 0, Performance, Some(95_000), false, false,
                i * T,
            ).0 {
                live = b;
            }
        }
        checks!(st.ceiling_mw() > 80_000, live > 80_000);
        /* Dropping below target - 7 C (93 C) releases back to MAX_MW. */
        let mut released = false;
        for i in 151..=160u64 {
            if let Some(b) = st.step(
                TARGET, live, MAX_MW, live, false, 0, Performance, Some(92_000), false, false,
                i * T,
            ).0 {
                live = b;
                if live == MAX_MW {
                    released = true;
                    break;
                }
            }
        }
        checks!(released);
    }

    /// `M5EffortFastpath` serves steady-state queries lock-free and falls back on every
    /// bound, waiter, hold-expiry, refresh, or invalidation edge.
    #[test]
    fn test_m5_effort_fastpath_transitions() {
        use power::{
            m5_submission_effort, M5Effort, M5EffortFastpath, EFFORT_FASTPATH_REFRESH_NS,
            EFFORT_IDLE_HOLD_NS, FULL_EFFORT,
        };

        let mut st = M5Effort::new();
        let fast = M5EffortFastpath::new();
        let slow = |st: &mut M5Effort,
                    fast: &M5EffortFastpath,
                    now: u64,
                    bound: bool,
                    w: (u32, u64),
                    cw: (u32, u64)| {
            st.note_bound(bound);
            st.note_waiters(now, w);
            st.note_compute_waiters(now, cw);
            let eff = m5_submission_effort(true, st);
            st.note_published(eff);
            let until = st.fastpath_valid_until(now, eff, w, cw);
            fast.publish(eff, until, w.1, cw.1, bound);
            (eff, w.1)
        };

        /* Cold cache misses. */
        eqs!(fast.try_fast(1_000, false, (0, 0), (0, 0)) => None);

        /* Light steady state (effort = 0): hits lock-free, misses on bound or any waiter. */
        eqs!(slow(&mut st, &fast, 1_000, false, (0, 0), (0, 0)) => (0, 0));
        eqs!(
            fast.try_fast(2_000, false, (0, 0), (0, 0)) => Some((0, 0)),
            fast.try_fast(2_000, true, (0, 0), (0, 0)) => None,
            fast.try_fast(2_000, false, (1, 0), (0, 0)) => None,
            fast.try_fast(2_000, false, (0, 1), (0, 0)) => None,
            fast.try_fast(2_000, false, (0, 0), (1, 0)) => None,
            fast.try_fast(2_000, false, (0, 0), (0, 1)) => None,
        );

        /* Sustained GPU bound steady state: hits until bound drops or a waiter appears. */
        eqs!(slow(&mut st, &fast, 10_000, true, (0, 0), (0, 0)) => (FULL_EFFORT, 0));
        eqs!(
            fast.try_fast(1_000_000_000, true, (0, 0), (0, 0)) => Some((FULL_EFFORT, 0)),
            fast.try_fast(1_000_000_000, false, (0, 0), (0, 0)) => None,
            fast.try_fast(1_000_000_000, true, (0, 1), (0, 0)) => None,
        );

        /* Waiter hold window: hits strictly before expiry and misses at exact expiry. */
        let t0 = 100_000_000u64;
        eqs!(slow(&mut st, &fast, t0, false, (0, 1), (0, 0)) => (FULL_EFFORT, 1));
        eqs!(
            fast.try_fast(t0 + EFFORT_IDLE_HOLD_NS - 1, false, (0, 1), (0, 0))
                => Some((FULL_EFFORT, 1)),
            fast.try_fast(t0 + EFFORT_IDLE_HOLD_NS, false, (0, 1), (0, 0)) => None,
        );
        eqs!(slow(&mut st, &fast, t0 + EFFORT_IDLE_HOLD_NS, false, (0, 1), (0, 0)) => (0, 1));

        /* Continuous blocked waiter: hits for REFRESH_NS then misses to refresh last_wait_ns. */
        let t1 = 200_000_000u64;
        eqs!(slow(&mut st, &fast, t1, false, (1, 2), (0, 0)) => (FULL_EFFORT, 2));
        eqs!(
            fast.try_fast(t1 + EFFORT_FASTPATH_REFRESH_NS - 1, false, (1, 2), (0, 0))
                => Some((FULL_EFFORT, 2)),
            fast.try_fast(t1 + EFFORT_FASTPATH_REFRESH_NS, false, (1, 2), (0, 0)) => None,
        );

        /* Invalidation forces slow path. */
        fast.invalidate();
        eqs!(fast.try_fast(t1 + 1, false, (1, 2), (0, 0)) => None);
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
    fn test_classic_governor_current_load_pct() {
        use power::{Governor, FLOOR, RAMP_WINDOW_NS as R, WINDOW_NS as W};
        const TOP: u32 = 8;
        const T: u64 = 1_000_000_000;

        let mut g = Governor::new(TOP);
        eqs!(g.govern(T, TOP, false) => FLOOR, g.current_load_pct(T, false) => 0);
        /* A cold burst reports its live load before the first window closes, while
         * `average` has not moved yet (the case the cooling device must not miss). */
        g.busy(T);
        eqs!(g.current_load_pct(T + R, true) => 100, g.average => 0);
        eqs!(g.govern(T + W, TOP, true) => TOP, g.current_load_pct(T + W, true) => 100);
        /* Idle falls back to the smoothed average, which decays with the governor. */
        g.idle(T + W);
        eqs!(g.current_load_pct(T + W, false) => g.average);
        checks!(g.current_load_pct(T + W, false) > 0);
        eqs!(g.govern(T + 6 * W, TOP, false) => FLOOR, g.current_load_pct(T + 6 * W, false) => 0);
        /* A busy engine never reports below its smoothed average. */
        let mut h = Governor::new(TOP);
        eqs!(h.govern(T, TOP, false) => FLOOR);
        h.busy(T);
        eqs!(h.govern(T + W, TOP, true) => TOP);
        h.idle(T + W + W / 2);
        h.busy(T + 2 * W - 1);
        let avg = h.average;
        checks!(h.current_load_pct(T + 2 * W - 1, true) >= avg);
    }

    #[test]
    fn test_classic_governor_out_of_order_timestamp_no_wrap() {
        use power::{ClpcBusyShare, Governor, FLOOR, WINDOW_NS as W};

        const TOP: u32 = 10;
        const T: u64 = 1_000_000_000;

        /* 1. Busy at TOP: a stale timestamp older than `window_ns` must never underflow
         *    `now - window_ns` to ~u64::MAX, wipe `average`, or drop `demand` to FLOOR. */
        let mut g = Governor::new(TOP);
        eqs!(g.govern(T, TOP, false) => FLOOR);
        g.busy(T);
        for n in 1..=8 {
            eqs!(g.govern(T + n * W, TOP, true) => TOP);
        }
        let win = T + 8 * W;
        let avg_before = g.average;
        eqs!(g.demand => TOP, avg_before => 88);

        let stale = win - 1_000;
        eqs!(
            g.govern(stale, TOP, true) => TOP,
            g.demand => TOP,
            g.average => avg_before,
            g.steady_until(TOP) => Some(win + W),
            g.next_check(stale, TOP) => Some(W)
        );
        /* Subsequent normal window close stays at TOP and advances the EMA cleanly. */
        eqs!(g.govern(win + W, TOP, true) => TOP, g.average => 91);

        /* 2. Idle at FLOOR with non-zero smoothed average: an out-of-order `busy(stale)`
         *    must not treat `stale - window_ns` as a stale empty idle window and wipe `average`. */
        let mut g2 = Governor::new(TOP);
        eqs!(g2.govern(T, TOP, false) => FLOOR);
        g2.busy(T);
        g2.idle(T + W / 4);
        eqs!(g2.govern(T + W, TOP, false) => FLOOR, g2.average => 6);
        g2.busy(T + W - 1_000);
        checks!(g2.is_busy());
        eqs!(g2.average => 6);

        /* 3. `steady_until` saturates instead of wrapping near `u64::MAX`. */
        let mut g3 = Governor::new(TOP);
        let near_max = u64::MAX - 1_000;
        eqs!(g3.govern(near_max - 2 * W, TOP, false) => FLOOR);
        g3.busy(near_max - 2 * W);
        eqs!(g3.govern(near_max - W, TOP, true) => TOP);
        eqs!(g3.govern(near_max, TOP, true) => TOP);
        eqs!(g3.steady_until(TOP) => Some(u64::MAX));

        let mut clpc = ClpcBusyShare::new();
        eqs!(clpc.on_publish(near_max) => None);
        eqs!(clpc.steady_until() => Some(u64::MAX));
    }

    #[test]
    fn test_skip_non_firmware_clpc_busy_clear_rearms_post_s2idle() {
        use power::{
            sksm_clpc_next_check, sksm_clpc_schedule, sksm_clpc_steady_until,
            ClassicPowerSchedule as S, ClpcBusyAction as A, ClpcBusyShare,
            CLPC_BUSY_WINDOW_NS as WIN, SKSM_CLPC_KEEPALIVE_NS as KEEPALIVE,
        };
        const T0: u64 = 10_000_000_000;
        const MS: u64 = 1_000_000;
        const KEEPALIVE_MS: u32 = (KEEPALIVE / MS) as u32;

        /* 1. Active GPU enters s2idle (`PrepareAction::SkipNonFirmware`): `CLOCK_MONOTONIC`
         *    pauses during sleep, so the first post-s2idle publish can occur only a few ms after
         *    `T0` (still `< pre_sleep_steady`). Clearing `clpc_busy`, `sksm_clpc_deadline_ns`,
         *    and `classic_power_steady` ensures the first publish does not hit the steady fast
         *    path and immediately starts a fresh busy window and re-arms the power worker. */
        let mut s = ClpcBusyShare::new();
        eqs!(s.on_publish(T0) => None);
        let next = sksm_clpc_next_check(s.next_check(T0), true);
        let (sched, mut deadline) = sksm_clpc_schedule(None, T0, next, false);
        eqs!(sched => S::ArmMs(KEEPALIVE_MS), deadline => Some(T0 + KEEPALIVE));
        let mut steady = sksm_clpc_steady_until(s.steady_until(), deadline.is_some());
        eqs!(steady => T0 + WIN);

        /* Mirror `clear_clpc_busy_for_sleep()` / `sksm_clpc_busy_clear()` on SkipNonFirmware. */
        s.clear_active();
        deadline = None;
        steady = 0;
        eqs!(s.steady_until() => None, s.next_check(T0) => None, steady => 0);

        /* Resume from s2idle 5 ms later in monotonic time: must miss fast path and re-arm. */
        let t_resume = T0 + 5 * MS;
        checks!(t_resume >= steady);
        eqs!(s.on_publish(t_resume) => None);
        let next_post = sksm_clpc_next_check(s.next_check(t_resume), true);
        let (sched_post, deadline_post) = sksm_clpc_schedule(deadline, t_resume, next_post, false);
        eqs!(
            sched_post => S::ArmMs(KEEPALIVE_MS),
            deadline_post => Some(t_resume + KEEPALIVE),
            sksm_clpc_steady_until(s.steady_until(), deadline_post.is_some()) => t_resume + WIN,
        );

        /* 2. Pre-s2idle `below_top` state is also cleared so post-s2idle accounting starts clean
         *    rather than carrying stale pre-sleep window history across suspend. */
        let mut low = ClpcBusyShare::new();
        eqs!(low.on_publish(T0) => None);
        eqs!(low.on_drain(T0 + 5 * MS) => None);
        eqs!(low.on_publish(T0 + 100 * MS) => None);
        eqs!(low.on_drain(T0 + 105 * MS) => None);
        eqs!(low.on_service(T0 + WIN, false) => Some(A::Set(50)));
        eqs!(low.steady_until() => None);
        low.clear_active();
        let t_post = T0 + WIN + 10 * MS;
        eqs!(low.on_publish(t_post) => None);
        eqs!(low.steady_until() => Some(t_post + WIN));
    }
}
