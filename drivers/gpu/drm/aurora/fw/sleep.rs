// SPDX-License-Identifier: GPL-2.0-only

//! Stage A/C sleep, hibernation freeze/thaw/restore, and warm restart paths.

use super::*;

impl Firmware {
    #[inline(always)]
    pub(crate) fn is_sleep_paused_or_parked(&self) -> bool {
        crate::queue::sksm_idle_shrink_deferred(
            self.sleep_paused.load(Ordering::Acquire),
            self.sksm_parked.load(Ordering::Acquire),
        )
    }

    #[inline(always)]
    pub(super) fn unpause_sleep(&self) {
        self.s2idle_paused.store(false, Ordering::Release);
        self.sleep_refused.store(false, Ordering::Release);
        self.sleep_paused.store(false, Ordering::Release);
        self.progress.notify();
        self.classic_wake_all_waiters();
        /* A run that met the closed gate returned without arming the work again. */
        if self.spec.is_classic()
            && self.is_healthy()
            && !self.shutdown_done.load(Ordering::Acquire)
        {
            self.arm_classic_trim();
        }
    }

    pub(super) fn stage_a_mmio_supported(&self) -> bool {
        let asc = if self.asc_base.is_null() { 0 } else { self.asc_size };
        let sgx = if self.sgx_base.is_null() { 0 } else { self.sgx_size };
        cfg!(CONFIG_APPLE_SOC_SLEEP) && crate::sleep::supported(self.spec)
            && crate::sleep::mmio_supported(self.spec, asc, sgx)
    }

    fn stage_a_supported(&self) -> bool {
        self.stage_a_mmio_supported() && shim::stage_a_supported(
            self.raw_dev, crate::sleep::policy_flags(self.spec),
            crate::sleep::STOP_ORDER.map(|role| self.sleep_peer(role)),
        )
    }

    pub(crate) fn stage_a_available(&self) -> bool {
        self.stage_a_supported() && self.stage_a.lock().can_restart(self.spec)
    }

    /// Asked before a deep sleep starts: this GPU's firmware can't be stopped for one, or it has
    /// crashed.
    pub(crate) fn stage_a_vetoes_deep(&self) -> bool {
        let supported =
            crate::sleep::live_clients_supported(self.spec) && self.stage_a_available();
        let can_stop =
            crate::sleep::can_stop_for_deep(supported, self.is_healthy(), self.stopped());
        self.stage_a.lock().vetoes_deep(can_stop)
    }

    /// Primary slot mask of quarantined SKSM graphs that are already killed or pending kill
    /// (`held_until_stop || kill_cookie != 0`). Used only by deep-sleep `stage_c_drain(true)` so
    /// live non-quarantined work can drain before `stage_a_settle_quarantine()` publishes held
    /// kills; unkilled quarantined graphs (e.g. active G17P ray traversal) still block the drain.
    fn quarantined_killed_sksm_slot_mask(&self) -> u128 {
        if self.spec.is_classic_or_tier3() { return 0; }
        let mut mask = 0u128;
        for g in self.quarantined_sksm_comp.lock().iter().flatten() {
            if g.kill_scheduled() && g.qid < u128::BITS {
                mask |= 1u128 << g.qid;
            }
        }
        for g in self.quarantined_sksm_render.lock().iter().flatten() {
            if g.kill_scheduled() && g.fs_qid < u128::BITS {
                mask |= 1u128 << g.fs_qid;
            }
        }
        mask
    }

    /// Primary slot mask of quarantined SKSM graphs whose context firmware has settled
    /// (`lets_firmware_stop` and no pending channel ack). On M5/M6 an undrained killed graph keeps
    /// its registered slot (and unsignaled fences) until ASC stops in `stage_a_park_sksm()`.
    fn settled_quarantined_sksm_slot_mask(&self) -> u128 {
        if self.spec.is_classic_or_tier3() { return 0; }
        let killed = |c| self.was_cookie_killed(c);
        let mut mask = 0u128;
        for g in self.quarantined_sksm_comp.lock().iter().flatten() {
            if g.lets_firmware_stop(killed)
                && !self.channel_ack_pending(&[g.qid], false)
                && g.qid < u128::BITS
            {
                mask |= 1u128 << g.qid;
            }
        }
        for g in self.quarantined_sksm_render.lock().iter().flatten() {
            if g.lets_firmware_stop(killed)
                && !self.channel_ack_pending(&g.qids(), false)
                && g.fs_qid < u128::BITS
            {
                mask |= 1u128 << g.fs_qid;
            }
        }
        mask
    }

    fn settled_quarantined_sksm(&self) -> u32 {
        self.settled_quarantined_sksm_slot_mask().count_ones()
    }

    fn has_unsettled_quarantined_sksm(&self) -> bool {
        if !self.held_kills.lock().is_empty() {
            return true;
        }
        let killed = |c| self.was_cookie_killed(c);
        if self.quarantined_sksm_comp.lock().iter().flatten().any(|g| {
            !g.lets_firmware_stop(killed) || self.channel_ack_pending(&[g.qid], false)
        }) {
            return true;
        }
        self.quarantined_sksm_render.lock().iter().flatten().any(|g| {
            !g.lets_firmware_stop(killed) || self.channel_ack_pending(&g.qids(), false)
        })
    }

    /// Sends the kills held back for other programs and gives what is in quarantine a short time
    /// to settle or leave it, now that live GPU work is drained. No sweep starts after the limit.
    fn stage_a_settle_quarantine(&self) {
        const TICK_MS: i64 = 5;
        const LIMIT_NS: u64 = 250_000_000;
        if self.spec.is_classic_or_tier3() { return; }
        if !self.sksm_quarantine_waiting.sweep_due() && self.held_kills.lock().is_empty() {
            return;
        }
        let start = shim::timer_ns();
        loop {
            if !self.is_healthy() { return; }
            self.reclaim_quarantined_sksm_inner(HeldKillMode::SleepDrained);
            if !self.is_healthy() || !self.has_unsettled_quarantined_sksm() {
                return;
            }
            if shim::timer_ns().saturating_sub(start) >= LIMIT_NS { return; }
            fsleep(Delta::from_millis(TICK_MS));
        }
    }

    /// Reclaims every quarantined SKSM graph after the ASC CPUs have stopped. Because firmware
    /// will restart fresh from InitData, no stopped core can touch these graphs again; every
    /// entry takes `QuarantineExit::Free` (`stopped = true`) so QIDs, render slots, quota, DMA,
    /// and UAT mappings are released instead of leaked across deep sleep.
    fn stage_a_reclaim_quarantine(&self) {
        let mut reclaimed = 0usize;
        reclaim_ready(
            &self.quarantined_sksm_comp,
            |_| true,
            |g| {
                if g.held_until_stop { self.pool.note_quarantine_unheld(false); }
                self.sksm_quarantine_waiting.left(g.held_until_stop);
                crate::queue::SksmComputeGraph::leave_quarantine(g, self, true);
                reclaimed += 1;
            },
        );
        reclaim_ready(
            &self.quarantined_sksm_render,
            |_| true,
            |g| {
                if g.held_until_stop { self.pool.note_quarantine_unheld(true); }
                self.sksm_quarantine_waiting.left(g.held_until_stop);
                crate::queue::SksmRenderGraph::leave_quarantine(g, self, true);
                reclaimed += 1;
            },
        );
        let held_kills = core::mem::take(&mut *self.held_kills.lock());
        drop(held_kills);
        if reclaimed > 0 {
            self.progress.notify();
        }
    }

    pub(crate) fn stage_a_quiescence(&self) -> crate::sleep::StageAQuiescence {
        fn count_some<T, S, const N: usize>(m: &Mutex<S>) -> u32
        where
            S: core::ops::Deref<Target = [Option<T>; N]>,
        {
            m.lock().iter().filter(|e| e.is_some()).count() as u32
        }
        let settled_sksm = self.settled_quarantined_sksm();
        crate::sleep::StageAQuiescence {
            settled_sksm,
            open_files: self.open_files.load(Ordering::Acquire), live_vms: self.uat.live_vms(),
            active_kicks: self.kick_in_flight.load(Ordering::Acquire),
            quarantined_classic_comp: count_some(&self.quarantined_classic_comp),
            quarantined_classic_render: count_some(&self.quarantined_classic_render),
            quarantined_sksm_comp: count_some(&self.quarantined_sksm_comp),
            quarantined_sksm_render: count_some(&self.quarantined_sksm_render),
            held_kills: self.held_kills.lock().len() as u32,
            address_space_leaked: self.uat.address_space_leaked(),
            recovery_active: self.is_classic_recovering(), healthy: self.is_healthy(),
            stopped: self.stopped(),
        }
    }

    pub(crate) fn stage_a_arm(&self) -> Result<u64> {
        let mut g = self.stage_a.lock();
        let q = self.stage_a_quiescence();
        let supported = self.stage_a_supported() && g.can_restart(self.spec);
        g.arm(supported, q, shim::sleep_resume_count())
    }

    pub(crate) fn stage_a_cancel(&self) -> Result { self.stage_a.lock().cancel() }

    pub(crate) fn stage_a_status(
        &self, ) -> ( &'static str, u64, u64, u64, crate::sleep::StageAQuiescence, &'static str,
    ) {
        let g = self.stage_a.lock();
        let q = self.stage_a_quiescence();
        (
            g.state_name(), g.restart_count(), g.epoch(), shim::sleep_resume_count(), q,
            g.last_outcome(),
        )
    }

    pub(crate) fn stage_a_holds_genpd_noirq(&self) -> bool {
        let via_fw = shim::pm_suspend_via_firmware();
        let prep = self.spec.sleep_stop == crate::chip::SleepStop::Prepare;
        self.stage_a.lock().holds_genpd_noirq_for(via_fw, prep)
    }

    fn sleep_peer(&self, role: crate::sleep::Asc) -> shim::SleepPeer {
        let (rtk, mbox) = match role {
            crate::sleep::Asc::Gfx => (&self.rtk_pri, self.mbox_pri),
            crate::sleep::Asc::Gfx1 => (&self.rtk_sec, self.mbox_sec),
        };
        shim::SleepPeer {
            rtk: rtk.load(Ordering::Acquire) as usize as *mut bindings::apple_rtkit, mbox,
        }
    }

    /// Saves the SGX SRAM and stops the firmware in `.prepare`. An error means it still runs.
    fn stage_a_stop_now(&self, peers: [shim::SleepPeer; 2]) -> Result<*mut c_void> {
        // The stop saves the GFX word with automatic PM off, so the restart raises the domain
        // to stay on until the SRAM is back and the firmware runs.
        if crate::sleep::stop_holds_gpu(self.spec) { self.pause_auto_pm()?; }
        if let Some(sram) = self.spec.sleep_sram {
            if self.sgx_base.is_null() { return Err(ENODEV); }
            let snap = crate::sleep::SramSnapshot::save(self.sgx_size, sram, |off| {
                // SAFETY: SramSnapshot::save verified offset + save_len <= sgx_size.
                unsafe { shim::readq(self.sgx_base.add(off)) }
            })?;
            *self.stage_a_sram.lock() = Some(snap);
        }
        shim::sleep_stop_now(self.raw_dev, crate::sleep::policy_flags(self.spec), peers)
    }

    fn stage_a_register_stop(&self, allow_live: bool) -> Result<*mut c_void> {
        if !self.stage_a_mmio_supported() { return Err(ENODEV); }
        let peers = crate::sleep::STOP_ORDER.map(|role| self.sleep_peer(role));
        let null = core::ptr::null_mut();
        if self.spec.is_classic_or_tier3() {
            if self.any_work_in_flight() || self.kick_in_flight.load(Ordering::Acquire) != 0 {
                return Err(EBUSY);
            }
            if self.spec.sleep_stop == crate::chip::SleepStop::Prepare {
                let stopped = self.stage_a_stop_now(peers);
                if stopped.is_err() {
                    *self.stage_a_sram.lock() = None;
                    if crate::sleep::stop_holds_gpu(self.spec) { self.enable_auto_pm(); }
                }
                return stopped;
            }
            let flags = crate::sleep::policy_flags(self.spec);
            if let Some(sram) = self.spec.sleep_sram {
                if self.sgx_base.is_null() {
                    return Err(ENODEV);
                }
                // As in drm/asahi, confirm ps_gfx is on before touching the SRAM window.
                if flags & crate::sleep::SLEEP_F_COMMIT_SRAM != 0 {
                    shim::sleep_sram_ready(self.raw_dev)?;
                }
                let snap = crate::sleep::SramSnapshot::save(self.sgx_size, sram, |off| {
                    // SAFETY: SramSnapshot::save verified offset + save_len <= sgx_size.
                    unsafe { shim::readq(self.sgx_base.add(off)) }
                })?;
                *self.stage_a_sram.lock() = Some(snap);
            }
            let runtime = if self.spec.is_tier3() {
                let rt = self.tier3.lock().clone().ok_or(ENODEV)?;
                if let Err(e) = rt.sleep_prepare(&self.crashed) {
                    *self.stage_a_sram.lock() = None;
                    if !rt.healthy.load(Ordering::Acquire) {
                        self.fail_stop("Tier 3 sleep preparation lost device health");
                    }
                    return Err(e);
                }
                Some(rt)
            } else { None };
            let result = shim::sleep_commit_prepare(self.raw_dev, flags, peers, null, null);
            if result.is_err() {
                *self.stage_a_sram.lock() = None;
                if let Some(rt) = runtime {
                    if rt.sleep_complete(false, &self.crashed).is_err() {
                        self.fail_stop("Tier 3 sleep rollback failed");
                    }
                }
            }
            return result;
        }
        let ack = self.channel_acks.lock();
        let pending = ack.head != ack.tail || ack.overflow.iter().any(|&v| v != 0);
        drop(ack);
        let tvb = self.sksm_tvb_queue.lock();
        let pending = pending || tvb.head != tvb.tail;
        drop(tvb);
        let idle_fl_pending =
            sksm_idle_render_freelist_release(self.spec) && self.idle_fl.lock().has_pending();
        let pending = pending || idle_fl_pending;
        let settled_mask = if allow_live {
            self.settled_quarantined_sksm_slot_mask()
        } else {
            0
        };
        if pending || self.any_work_in_flight_except(settled_mask) { return Err(EBUSY); }
        let phase_off = sksm_recovery_phase_off(self.spec);
        let store = self.init_store.lock();
        let data = &store.as_ref().ok_or(ENODEV)?.data;
        if data.priv_cluster.cpu.is_null() || phase_off + 4 > data.priv_cluster.size {
            return Err(ENODEV);
        }
        let dual = self.spec.has_flag(CHIP_F_DUAL_ASC);
        // SAFETY: `phase_off + 4 <= priv_cluster.size` and active event states live for
        // the device lifetime. Neither event consumer runs while parked.
        unsafe {
            let phase = data.priv_cluster.cpu.add(phase_off).cast::<u32>();
            if core::ptr::read_volatile(phase) != 0 { return Err(EBUSY); }
            let ev_count = if dual { 2 } else { 1 };
            for st in [data.event_state, data.sec_event_state].into_iter().take(ev_count) {
                if st.is_null() || core::ptr::read_volatile(&raw const (*st).consumer)
                        != core::ptr::read_volatile(&raw const (*st).producer) {
                    return Err(EBUSY);
                }
            }
        }
        let primary = data.pri_ctrl_state;
        let secondary = data.sec_ctrl_state;
        drop(store);
        /*
         * `work_reserved` may be set: a kick reserves its room before it waits at the gate, and
         * tries again after the sleep. Only a kick inside the gate writes to a ring.
         */
        let tx = self.sksm_tx.lock();
        let work = tx.work_states.iter().copied().zip(tx.work_prod);
        let ctrl_count = if dual { 2 } else { 1 };
        let control = [(primary, tx.devctl_prod), (secondary, 1)].into_iter().take(ctrl_count);
        for (st, prod) in Iterator::chain(control, work) {
            if st.is_null() { return Err(ENODEV); }
            // SAFETY: init_store owns these WC states throughout the warm session.
            let (cons, done, published) = unsafe {
                (
                    u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer)),
                    u32::from_le(core::ptr::read_volatile(&raw const (*st).completion)),
                    u32::from_le(core::ptr::read_volatile(&raw const (*st).producer)),
                )
            };
            if cons != published || done != published || published != prod { return Err(EBUSY); }
        }
        drop(tx);
        let q = self.stage_a_quiescence();
        if !(if allow_live {
            q.is_quiescent_live()
        } else {
            q.is_quiescent()
        }) { return Err(EBUSY); }
        let (bridge, gating) = if self.spec.has_flag(CHIP_F_FABRIC_BRIDGE) {
            // SAFETY: both bridge words and the lower gating offset are inside the
            // bound SGX mapping, which stays pinned until after commit_finish.
            unsafe {
                (
                    self.sgx_base.add(regs::SGX_G17_BRIDGE_CTRL_0),
                    self.sgx_base.add(regs::SGX_G17_GATING_CTRL),
                )
            }
        } else {
            (null, null)
        };
        shim::sleep_commit_prepare(
            self.raw_dev, crate::sleep::policy_flags(self.spec), peers, bridge, gating,
        )
    }

    fn stage_a_pause_sksm(&self) {
        self.sksm_parked.store(true, Ordering::Release);
        drop(self.event_lock.lock());
        for work in [&self.event_pass_work, &self.sksm_event_work, &self.feed_work] {
            shim::work_disable(load_ptr(work));
        }
        let _ = shim::feed_qos_apply(load_ptr(&self.feed_qos), false);
        shim::work_flush(load_ptr(&self.classic_recovery_work));
        for dw in [
            self.channel_ack_work(), self.sksm_scrub_work(), self.sksm_shrink_work(),
            self.m5_idle_work(),
        ] {
            shim::delayed_work_cancel(dw);
        }
        {
            let _tx = self.sksm_tx.lock();
            self.release_m5_gating_hold();
        }
        self.stop_m5_thermal();
        {
            let mut st = self.m5_effort.lock();
            st.reset();
            self.m5_effort_fast.invalidate();
        }
        let ctx = self.clpc_ctx.lock().clone();
        if let Some(ctx) = ctx {
            shim::clpc_set_effort(ctx.raw(), core::ptr::null_mut(), false, false);
        }
    }

    fn stage_a_resume_workers(&self) {
        if self.spec.is_tier3() {
            shim::work_enable(load_ptr(&self.feed_work));
            shim::work_enable(load_ptr(&self.tier3_event_work));
            queue_work(&self.tier3_event_work);
            return;
        }
        if self.spec.is_classic() {
            shim::work_enable(load_ptr(&self.classic_doorbell_work));
            shim::work_enable(load_ptr(&self.feed_work));
            self.classic_power_service(false);
            shim::delayed_work_arm(self.classic_scrub_work(), 1);
            self.classic_wake_all_waiters();
            return;
        }
        self.restore_clpc_effort();
        for work in [&self.feed_work, &self.sksm_event_work, &self.event_pass_work] {
            shim::work_enable(load_ptr(work));
        }
        self.sksm_parked.store(false, Ordering::Release);
        self.request_event_pass();
        queue_work(&self.sksm_event_work);
        self.arm_sksm_scrub();
        self.arm_sksm_idle_shrink(Delta::from_millis(1));
    }

    fn stage_a_sksm_rings(&self, restore: bool) -> Result {
        let store = self.init_store.lock();
        let owned = store.as_ref().ok_or(ENODEV)?;
        let bundle_obj = owned.bundle_idx.and_then(|i| owned._objs.get(i)).ok_or(ENODEV)?;
        let sksm_rings_obj = owned.sksm_rings_idx.and_then(|i| owned._objs.get(i));
        let rings = [
            owned.comp_ring0_idx.and_then(|i| owned._objs.get(i)).ok_or(ENODEV)?,
            owned.comp_ring1_idx.and_then(|i| owned._objs.get(i)).ok_or(ENODEV)?,
        ];
        let is_c26 = self.spec.is_common26_graph();
        if !is_c26 && rings.map(|r| r.lower_va) != initdata::LOW_COMPLETION_RINGS { return Err(EIO); }
        let (bundle, completion) = sksm_ring_ptes(self.spec);
        let work_rings = sksm_work_ring_pte(self.spec);
        let upper = [
            Some((bundle_obj, bundle)),
            sksm_rings_obj.map(|o| (o, work_rings)),
            Some((rings[0], completion)),
            Some((rings[1], completion)),
        ];
        let unmap = || {
            if is_c26 {
                self.uat.unmap_lower_fw_ranges(&[(
                    initdata::COMMON26_LOW_COMP_BASE,
                    rings[0].size as u64,
                )]);
            } else {
                self.uat.unmap_lower_fw_ranges(&rings.map(|r| (r.lower_va, r.size as u64)));
            }
            for (obj, _) in upper.into_iter().flatten() {
                self.uat.unmap_kernel_fw_range(
                    obj.gpu_va.wrapping_sub(self.spec.ttb1_base), obj.size as u64,
                );
            }
            self.uat.sync_and_mirror();
        };
        if !restore {
            unmap();
            return Ok(());
        }
        // PublishedRoots is already adopted. Cold adoption would clear live L1 entries.
        for (obj, attrs) in upper.into_iter().flatten() {
            let va = obj.gpu_va.wrapping_sub(self.spec.ttb1_base);
            self.uat.map_kernel_fw_pages(va, &obj.pages, attrs).inspect_err(|_| unmap())?;
        }
        if is_c26 {
            self.uat
                .map_lower_fw_pages(
                    initdata::COMMON26_LOW_COMP_BASE,
                    &rings[0].pages,
                    PTE_GPU_SHARED_RW,
                )
                .inspect_err(|_| unmap())?;
        } else {
            for ring in rings {
                self.uat.map_lower_fw_pages(ring.lower_va, &ring.pages, PTE_GPU_SHARED_RW)
                    .inspect_err(|_| unmap())?;
            }
        }
        self.uat.sync_and_mirror();
        Ok(())
    }

    fn stage_a_park_sksm(&self, allow_live: bool) -> Result {
        if self.spec.has_flag(CHIP_F_DUAL_ASC) {
            // SAFETY: the provider owns this live secondary mailbox and commit stopped its CPU.
            to_result(unsafe {
                bindings::apple_mbox_ascwrap_v6_cpu_stopped(self.mbox_sec.cast())
            })?;
        }
        // SAFETY: the provider owns this live primary mailbox and commit stopped its CPU.
        to_result(unsafe { bindings::apple_mbox_ascwrap_v6_cpu_stopped(self.mbox_pri.cast()) })?;
        self.stage_a_reclaim_quarantine();
        self.clear_idle_fl_slots();
        self.clear_j813_last_fragment();
        self.sksm_wedge.lock().reset();
        self.sksm_comp_graphs.lock().clear();
        self.sksm_render_graphs.lock().graphs.clear();
        self.killed_sched_pages.lock().pages.clear();
        if !allow_live && !self.pool.all_cached_retained() { return Err(EBUSY); }
        if self.spec.has_flag(CHIP_F_FABRIC_BRIDGE) {
            self.stage_a_sksm_rings(false)?;
        }
        Ok(())
    }

    fn stage_a_warm_restart_sksm(&self, saved: u32) -> Result {
        use crate::sleep::WakeStep;
        if !self.stage_a_supported() || !self.is_healthy() || self.stopped() { return Err(ENODEV); }
        let _guard = self.acquire_rtk_pri().ok_or(ENODEV)?;
        let dual = self.spec.has_flag(CHIP_F_DUAL_ASC);
        let peers = crate::sleep::STOP_ORDER.map(|role| self.sleep_peer(role));
        if peers[0].rtk.is_null() || (dual && peers[1].rtk.is_null()) { return Err(ENODEV); }
        let peer_for = |role| match role {
            crate::sleep::Asc::Gfx => peers[0],
            crate::sleep::Asc::Gfx1 => peers[1],
        };
        let policy = crate::sleep::policy_flags(self.spec);
        let has_bridge = self.spec.has_flag(CHIP_F_FABRIC_BRIDGE);
        crate::sleep::wake_sksm(self.spec, |step| {
            match step {
                WakeStep::Raise => shim::sleep_power_raise(self.raw_dev, saved, policy)?,
                WakeStep::Bridge => {
                    self.sksm_preboot_hw_setup()?;
                    for off in [regs::SGX_G17_BRIDGE_CTRL_0, regs::SGX_G17_BRIDGE_CTRL_1] {
                        // SAFETY: stage_a_register_stop checked both SGX offsets.
                        if unsafe { bindings::readl(self.sgx_base.add(off).cast()) } & 1 == 0 {
                            return Err(EIO);
                        }
                    }
                }
                WakeStep::Auto => shim::sleep_power_auto_on(self.raw_dev, saved)?,
                WakeStep::Pmp => shim::sleep_pmp_restore(self.raw_dev, has_bridge)?,
                WakeStep::Gating => {
                    self.m5_gating_held.store(false, Ordering::Release);
                    self.debugfs_state.set_gating_held(false);
                    self.sgx_rmw32(regs::SGX_G17_GATING_CTRL, 0x6, 0, false);
                    shim::dsb_sy();
                }
                WakeStep::Rings => self.stage_a_sksm_rings(true)?,
                WakeStep::Restart(role) => {
                    let peer = peer_for(role);
                    // SAFETY: both RTKit handles are pinned from probe. Warm HELLO retains
                    // the endpoints and InitData, so never send a second cold initialization.
                    to_result(unsafe { bindings::apple_rtkit_warm_restart(peer.rtk) })?;
                    shim::mbox_start_cpu(peer.mbox)?;
                    // SAFETY: the corresponding mailbox has asserted RUN.
                    to_result(unsafe { bindings::apple_rtkit_boot(peer.rtk) })?;
                }
                WakeStep::PowerOnDone(role) => {
                    // SAFETY: both live peers completed HELLO with their doorbell endpoints.
                    unsafe {
                        rtkit_send(
                            peer_for(role).rtk, regs::EP_DOORBELL, regs::RTKIT_MSG_POWER_ON_DONE,
                        )
                    }?;
                }
            }
            if !self.is_healthy() { return Err(EIO); }
            Ok(())
        })?;
        self.pool.reset_cached_released();
        self.sksm_tx.lock().control_released = 0;
        self.sksm_compute_active.store(false, Ordering::Release);
        self.reset_statistics();
        self.sleep_epoch.fetch_add(1, Ordering::AcqRel);
        self.stage_a_resume_workers();
        Ok(())
    }

    /// Jobs firmware has not finished, and the number of queues they are on.
    fn work_left_except(&self, ignore_mask: u128) -> (usize, usize) {
        let slots = self.slots.lock();
        slots_work_left_except(&self.active_slots, slots.as_slice(), ignore_mask)
    }

    fn stage_c_drain(&self, ignore_quarantined_sksm: bool) -> Result {
        const DRAIN_TICK_MS: u32 = 5;
        self.sleep_drained.store(false, Ordering::Release);
        self.sleep_paused.store(true, Ordering::Release);
        self.v26_temp_epoch_gen.store(0, Ordering::Release);
        self.v26_temp_need_bump.store(true, Ordering::Release);
        {
            let mut st = self.agx_stats.lock();
            let v = st.pstate_epoch.end_epoch(false);
            self.pstate.view.store(v, Ordering::Release);
            st.invalidate();
        }
        /* Pairs with the fence in `kick_gate_inner`. */
        core::sync::atomic::fence(Ordering::SeqCst);
        let mut wait = crate::sleep::DrainWait::new();
        loop {
            if !self.is_healthy() || self.stopped() {
                self.unpause_sleep();
                return Err(EIO);
            }
            if self.kick_in_flight.load(Ordering::Acquire) == 0 {
                let ignore_mask = if ignore_quarantined_sksm {
                    self.quarantined_killed_sksm_slot_mask()
                } else {
                    0
                };
                if !self.any_work_in_flight_except(ignore_mask) {
                    self.sleep_drained.store(true, Ordering::Release);
                    /* A reply that passed the gate before this is counted in `kick_in_flight`. */
                    core::sync::atomic::fence(Ordering::SeqCst);
                    if self.kick_in_flight.load(Ordering::Acquire) == 0 { return Ok(()); }
                    self.sleep_drained.store(false, Ordering::Release);
                }
            }
            let ignore_mask = if ignore_quarantined_sksm {
                self.quarantined_killed_sksm_slot_mask()
            } else {
                0
            };
            let (jobs, queues) = self.work_left_except(ignore_mask);
            if !wait.keep_waiting(jobs, DRAIN_TICK_MS) {
                if let Some(dev) = self.dev() {
                    dev_warn!(
                        dev,
                        "not going to sleep: {} jobs on {} queues still on the GPU after {} ms\n",
                        jobs, queues, wait.waited_ms()
                    );
                }
                self.unpause_sleep();
                return Err(EBUSY);
            }
            fsleep(Delta::from_millis(i64::from(DRAIN_TICK_MS)));
        }
    }

    fn clear_clpc_busy_for_sleep(&self) {
        if self.spec.is_classic() {
            shim::delayed_work_cancel(self.classic_power_work());
            let mut p = self.classic_power.lock();
            let _ = self.feed.take_clpc_exec();
            p.clpc_busy.clear_active();
            self.classic_power_steady.store(0, Ordering::Release);
        } else {
            self.sksm_clpc_busy_clear();
        }
    }

    fn stage_a_pause_workers(&self) {
        shim::delayed_work_cancel(load_ptr(&self.progress_watchdog));
        shim::hrtimer_cancel(load_ptr(&self.tier3_recheck_timer));
        shim::hrtimer_cancel(load_ptr(&self.classic_coalesce_timer));
        if self.spec.is_classic() {
            if self.is_healthy() {
                self.flush_classic_tx_coalesced();
            } else {
                self.discard_classic_tx_coalesced();
            }
            shim::work_disable(load_ptr(&self.classic_doorbell_work));
            self.classic_doorbell_retry_mask.store(0, Ordering::Release);
        }
        shim::delayed_work_cancel(self.classic_scrub_work());
        shim::delayed_work_cancel(self.classic_waiter_work());
        self.clear_clpc_busy_for_sleep();
        if self.spec.is_classic() {
            shim::work_disable(load_ptr(&self.feed_work));
            let _ = shim::feed_qos_apply(load_ptr(&self.feed_qos), false);
        }
        self.force_clear_pmp_gpu_busy();
        let ctx = self.clpc_ctx.lock().clone();
        if let Some(ctx) = ctx { shim::clpc_quiesce(ctx.raw()); }
        if self.spec.is_tier3() {
            shim::work_disable(load_ptr(&self.tier3_event_work));
            shim::hrtimer_cancel(load_ptr(&self.tier3_recheck_timer));
            shim::work_disable(load_ptr(&self.feed_work));
            let _ = shim::feed_qos_apply(load_ptr(&self.feed_qos), false);
        } else if !self.spec.is_classic() {
            self.stage_a_pause_sksm();
        }
    }

    fn hib_cold_inplace_supported(&self) -> bool {
        !self.spec.is_classic_or_tier3()
            && self.spec.uat_mode == UatMode::PublishedRoots
            && sksm_j813_defer_eps(self.spec)
            && !self.spec.is_hal400()
            && !self.spec.is_sksm_v26b123()
            && !self.raw_dev.is_null()
            && self.rtk_pri.load(Ordering::Acquire) != 0
    }

    #[inline(never)]
    fn reinit_sksm_initdata(
        &self,
    ) -> Result<(u64, u64, *mut FwRingState, *mut FwRingState)> {
        let mut store = self.init_store.lock();
        let owned = (*store).as_deref_mut().ok_or(ENODEV)?;
        for obj in owned._objs.iter() {
            if !obj.cpu.is_null() && obj.size != 0 {
                // SAFETY: `obj.cpu` covers `obj.size` bytes of coherent DMA memory while
                // firmware is halted during cold hibernation restart.
                unsafe { core::ptr::write_bytes(obj.cpu, 0, obj.size) };
            }
        }
        if let Some(cs) = owned.compute_sched_idx.and_then(|i| owned._objs.get(i)) {
            if !cs.cpu.is_null() && cs.size >= 0x40 {
                // SAFETY: `cs.cpu` is a 16 KiB coherent DMA page.
                unsafe {
                    let s = core::slice::from_raw_parts_mut(cs.cpu, 0x40);
                    put_u64(s, 0x00, 0x0000_0100_0000_ffff);
                    put_u64(s, 0x20, 0x0002_0000_0000_0000);
                    put_u64(s, 0x30, 0x0000_0000_ff00_0000);
                }
            }
        }
        initdata::populate_mmio_regmap(
            self.spec, self.sgx_phys, Some(&self.uat),
            // SAFETY: firmware is halted and `init_store` is exclusively locked.
            unsafe { owned.data.bundle.as_mut_slice() },
        );
        initdata::populate_sksm_bundle(
            self.spec, &self.topo, Some(&self.uat), &self.opp, &mut owned.data,
        );
        for obj in owned._objs.iter() {
            obj.clean_all();
        }
        shim::dsb_sy();

        let (root_va, log_va, pri_ctrl, sec_ctrl) = (
            owned.data.root.gpu_va,
            owned.data.log_buf.gpu_va,
            owned.data.pri_ctrl_state,
            owned.data.sec_ctrl_state,
        );
        self.publish_init_ptrs(&owned.data);
        let publish_stats = |ev: *mut FwRingState, tr: &AtomicU64, st: &AtomicU64| {
            let s = ev.cast::<u8>();
            let at = |off| if s.is_null() { 0 } else { s.wrapping_add(off) as usize as u64 };
            tr.store(at(0x200), Ordering::Release);
            st.store(at(0x240), Ordering::Release);
        };
        publish_stats(owned.data.event_state, &self.trace_state_ptr, &self.stats_state_ptr);
        publish_stats(
            owned.data.sec_event_state, &self.sec_trace_state_ptr, &self.sec_stats_state_ptr,
        );
        {
            let mut scan = self.comp_scan.lock();
            scan.next = 0;
            scan.seen.fill(0);
            scan.unfinished = [None; COMP_UNFINISHED];
            scan.resynced_at = 0;
        }
        {
            let mut tx = self.sksm_tx.lock();
            tx.work_prod = [0; 12];
            tx.work_reserved = [0; 12];
            tx.work_states = owned.data.work_states;
            tx.work_rings = owned.data.work_rings;
            tx.devctl_prod = u32::from(!self.spec.is_sksm_v26b123());
            tx.devctl_posted = u64::from(!self.spec.is_sksm_v26b123());
            tx.control_released = 0;
        }
        self.sksm_qos.reset_for_cold_hib();
        self.sksm_qos.set_table(owned.data.qos.cpu);
        // Nothing below reads the initdata: take the other locks without this one.
        drop(store);
        for ts in self.qid_ts.iter() { ts.store(0, Ordering::Release); }
        self.sksm_pb_token.store(1, Ordering::Release);
        self.render_release_pending.store(false, Ordering::Release);
        self.m5_hist_seq.store(0, Ordering::Release);
        self.m5_hist_gen.store(0, Ordering::Release);
        self.m5_hist_period.store(0, Ordering::Release);
        self.m5_hist_count.store(0, Ordering::Release);
        self.clear_idle_fl_slots();
        self.sksm_pblock_cpu.lock().fill(0);
        for slot in self.sksm_queue_va.iter() { slot.store(0, Ordering::Release); }
        self.sksm_comp_graphs.lock().clear();
        self.sksm_render_graphs.lock().graphs.clear();
        reclaim_ready(
            &self.quarantined_sksm_comp,
            |_| true,
            |g| {
                if g.held_until_stop { self.pool.note_quarantine_unheld(false); }
                self.sksm_quarantine_waiting.left(g.held_until_stop);
                crate::queue::SksmComputeGraph::leave_quarantine(g, self, true)
            },
        );
        reclaim_ready(
            &self.quarantined_sksm_render,
            |_| true,
            |g| {
                if g.held_until_stop { self.pool.note_quarantine_unheld(true); }
                self.sksm_quarantine_waiting.left(g.held_until_stop);
                crate::queue::SksmRenderGraph::leave_quarantine(g, self, true)
            },
        );
        self.killed_sched_pages.lock().pages.clear();
        drop(core::mem::take(&mut *self.held_kills.lock()));
        {
            let mut acks = self.channel_acks.lock();
            acks.head = 0;
            acks.tail = 0;
            acks.overflow.fill(0);
            acks.consumed_at = 0;
        }
        {
            let mut cookies = self.killed_cookies.lock();
            cookies.ring.fill(0);
            cookies.head = 0;
        }
        {
            let mut tvb = self.sksm_tvb_queue.lock();
            tvb.head = 0;
            tvb.tail = 0;
            tvb.blocked = false;
        }
        self.sksm_compute_active.store(false, Ordering::Release);
        self.m5_gating_held.store(false, Ordering::Release);
        self.init_acked.store(false, Ordering::Release);
        self.power_on_done.store(false, Ordering::Release);
        self.pool.reset_cached_released();
        self.reset_statistics();
        Ok((root_va, log_va, pri_ctrl, sec_ctrl))
    }

    #[inline(never)]
    fn hib_cold_restore_sksm(&self) -> Result {
        if !self.hib_cold_inplace_supported() || !self.is_healthy() || self.stopped() {
            return Err(ENODEV);
        }
        let t0 = shim::timer_ns();
        let dual_asc = self.spec.has_flag(CHIP_F_DUAL_ASC);
        let rtk_pri = self.acquire_rtk_pri().ok_or(ENODEV)?;
        let pri = rtk_pri.ptr;
        let sec = if dual_asc {
            let p = load_ptr::<bindings::apple_rtkit>(&self.rtk_sec);
            if p.is_null() { return Err(ENODEV); }
            Some(p)
        } else { None };

        /* Drop stale started marks from the pre-image boot (hardware is halted after power-off)
         * and reset RTKit sessions while keeping their retained host/placed buffers. */
        shim::mbox_forget_cpu(self.mbox_sec);
        shim::mbox_forget_cpu(self.mbox_pri);
        if let Some(s) = sec {
            shim::rtkit_reinit_cold(s)?;
        }
        shim::rtkit_reinit_cold(pri)?;

        self.uat.cold_restore_prepare()?;
        self.sksm_preboot_hw_setup()?;
        let started = self.hib_cold_start_sksm(pri, sec);
        if started.is_err() { self.hib_halt_sksm(pri, sec); }
        let (roots, fw_l2, links, user_ttbats) = started?;
        self.cold_hib_epoch.fetch_add(1, Ordering::AcqRel);
        self.sleep_epoch.fetch_add(1, Ordering::AcqRel);
        self.hib_state.store(crate::sleep::HibState::Running as u8, Ordering::Release);
        self.unpause_sleep();
        self.stage_a_resume_workers();
        #[cfg(CONFIG_APPLE_PMP_REPORT)]
        self.request_pmp_agx();
        let elapsed_us = shim::timer_ns().saturating_sub(t0) / 1000;
        if let Some(dev) = self.dev() {
            dev_info!(
                dev,
                "hibernation cold restore: SKSM restarted in place (epoch={}, roots={:#x} {:#x} {:#x}, fw_l2={:#x}, {} links, {} user ASIDs, {} us)\n",
                self.cold_hib_epoch.load(Ordering::Acquire),
                roots[0], roots[1], roots[2], fw_l2, links, user_ttbats, elapsed_us,
            );
        }
        Ok(())
    }

    /// Halts what a failed cold restart has started, secondary first as at a shutdown: nobody
    /// serves the firmware any more. A processor that was not started is left alone.
    fn hib_halt_sksm(
        &self, pri: *mut bindings::apple_rtkit, sec: Option<*mut bindings::apple_rtkit>,
    ) {
        if let Some(s) = sec {
            // SAFETY: `s` is live during cold restore.
            unsafe { bindings::apple_rtkit_set_recv_enabled(s, false) };
            let _ = shim::mbox_stop_cpu(self.mbox_sec);
        }
        // SAFETY: `pri` is live during cold restore.
        unsafe { bindings::apple_rtkit_set_recv_enabled(pri, false) };
        if !shim::mbox_stop_cpu(self.mbox_pri) { self.halt_asc_cpu(); }
    }

    /// Starts the firmware of a cold restart and gives it everything it needs. The caller halts
    /// it if this fails.
    fn hib_cold_start_sksm(
        &self, pri: *mut bindings::apple_rtkit, sec: Option<*mut bindings::apple_rtkit>,
    ) -> Result<([u64; 3], u64, usize, usize)> {
        let dual_asc = sec.is_some();
        let await_ack = self.spec.has_flag(CHIP_F_SKSM_AWAIT_ACK);
        if let Some(s) = sec {
            Self::start_sksm_asc(s, self.mbox_sec, None, false, false)?;
        }
        Self::start_sksm_asc(pri, self.mbox_pri, Some(&self._asc), false, false)?;
        if sksm_gating_clear_stage(self.spec) == SksmGatingClear::PostAsc
            && !self.sgx_base.is_null()
            && self.sgx_size >= (regs::SGX_G17_GATING_CTRL + 4) as u64 {
            self.sgx_rmw32(regs::SGX_G17_GATING_CTRL, 0x6, 0, false);
            shim::dsb_sy();
        }

        let (roots, fw_l2, links) = self.uat.cold_restore_reattach()?;
        let (root_va, log_va, pri_ctrl, sec_ctrl) = self.reinit_sksm_initdata()?;
        // The new firmware never saw the last kick from before hibernation.
        *self.j813_last_fragment.lock() = 0;
        self.uat.sync_and_mirror();
        self.sksm_postboot_hw_setup();

        if let Some(s) = sec {
            // SAFETY: `s` is live and `log_va` is a mapped 64 KiB FW buffer.
            unsafe {
                rtkit_send(s, regs::EP_CRASHLOG, regs::rtkit_msg_log_buffer(log_va, 0x8000))
            }?;
        }
        // SAFETY: `pri` is live and `log_va + 0x8000` is mapped.
        unsafe {
            rtkit_send(
                pri, regs::EP_CRASHLOG, regs::rtkit_msg_log_buffer(log_va + 0x8000, 0x8000),
            )
        }?;
        if let Some(s) = sec {
            Self::start_sksm_eps(s)?;
            self.send_sksm_initdata(s, root_va + 0x8000, await_ack)?;
            // SAFETY: `s` is live during cold restore.
            unsafe { rtkit_send(s, regs::EP_DOORBELL, regs::RTKIT_MSG_POWER_ON_DONE) }?;
        }
        Self::start_sksm_eps(pri)?;
        self.send_sksm_initdata(pri, root_va, await_ack)?;
        // SAFETY: `pri` is live during cold restore.
        unsafe { rtkit_send(pri, regs::EP_DOORBELL, regs::RTKIT_MSG_POWER_ON_DONE) }?;
        let retired_at = |ctrl: *mut FwRingState, target: u32| {
            if ctrl.is_null() { return true; }
            shim::flush_inval_range(ctrl.cast::<u8>(), core::mem::size_of::<FwRingState>());
            // SAFETY: both controllers point into live coherent ring state.
            unsafe {
                u32::from_le(core::ptr::read_volatile(&raw const (*ctrl).consumer)) == target
                    && u32::from_le(core::ptr::read_volatile(&raw const (*ctrl).completion))
                        == target
            }
        };
        self.poll_boot(100, 1000, || {
            retired_at(pri_ctrl, 1) && (!dual_asc || retired_at(sec_ctrl, 1))
        })?;
        let user_ttbats = self.uat.cold_restore_user_ttbat()?;
        Ok((roots, fw_l2, links, user_ttbats))
    }

    pub(crate) fn hib_freeze(&self) -> Result {
        let cur = crate::sleep::HibState::from_u8(self.hib_state.load(Ordering::Acquire));
        let healthy = self.is_healthy() && !self.stopped();
        match crate::sleep::hib_freeze_action(cur, healthy) {
            crate::sleep::HibFreezeAction::Noop => Ok(()),
            crate::sleep::HibFreezeAction::Quiesce => {
                self.stage_c_drain(false)?;
                self.stage_a_pause_workers();
                if self.hib_cold_inplace_supported() {
                    if let Err(e) = self.uat.snapshot_hib() {
                        self.stage_a_resume_workers();
                        self.unpause_sleep();
                        return Err(e);
                    }
                }
                self.hib_state.store(crate::sleep::HibState::Frozen as u8, Ordering::Release);
                Ok(())
            }
        }
    }

    pub(crate) fn hib_holds_genpd_noirq(&self) -> bool {
        let cur = crate::sleep::HibState::from_u8(self.hib_state.load(Ordering::Acquire));
        crate::sleep::hib_holds_genpd_noirq(cur, self.is_healthy())
    }

    pub(crate) fn hib_thaw(&self) {
        let cur = crate::sleep::HibState::from_u8(self.hib_state.load(Ordering::Acquire));
        if matches!(
            crate::sleep::hib_thaw_action(cur, self.is_healthy()),
            crate::sleep::HibRestoreAction::ThawInPlace
        ) {
            self.uat.clear_hib_snapshot();
            self.hib_state.store(crate::sleep::HibState::Running as u8, Ordering::Release);
            self.stage_a_resume_workers();
            self.unpause_sleep();
        }
    }

    pub(crate) fn hib_restore_noirq(&self, restored_cold: i32) {
        let cur = crate::sleep::HibState::from_u8(self.hib_state.load(Ordering::Acquire));
        match crate::sleep::hib_restore_action_for(
            cur, restored_cold, self.is_healthy(), self.hib_cold_inplace_supported(),
        ) {
            crate::sleep::HibRestoreAction::ColdRestoreInPlace => {
                self.hib_state.store(crate::sleep::HibState::ColdPending as u8, Ordering::Release);
                self.sleep_paused.store(true, Ordering::Release);
            }
            crate::sleep::HibRestoreAction::ContainCold => {
                self.hib_state.store(crate::sleep::HibState::Contained as u8, Ordering::Release);
                self.sleep_paused.store(true, Ordering::Release);
                self.crashed.store(1, Ordering::Release);
            }
            crate::sleep::HibRestoreAction::ThawInPlace | crate::sleep::HibRestoreAction::Noop => {}
        }
    }

    pub(crate) fn hib_restore(&self, restored_cold: i32) {
        let cur = crate::sleep::HibState::from_u8(self.hib_state.load(Ordering::Acquire));
        match crate::sleep::hib_restore_action_for(
            cur, restored_cold, self.is_healthy(), self.hib_cold_inplace_supported(),
        ) {
            crate::sleep::HibRestoreAction::ColdRestoreInPlace => {
                /* Defer the actual SKSM cold boot to .complete once all suppliers (pmgr,
                 * apple-mbox, apple-pmp, apple-clpc, apple-dcp) have restored, while userspace
                 * tasks are still frozen. */
                self.hib_state.store(crate::sleep::HibState::ColdPending as u8, Ordering::Release);
                self.sleep_paused.store(true, Ordering::Release);
            }
            crate::sleep::HibRestoreAction::ContainCold => {
                self.uat.clear_hib_snapshot();
                self.hib_state.store(crate::sleep::HibState::Contained as u8, Ordering::Release);
                self.crashed.store(1, Ordering::Release);
                /* > 0: the boot that resumed the image started from power-off and staged a fresh
                 * firmware (the probe deferred while the resume was pending, so it is halted).
                 * Probe again once tasks thaw, as at boot. Unknown (-ENODATA) stays contained. */
                let reprobe = restored_cold > 0 && !self.raw_dev.is_null();
                if reprobe {
                    self.hib_lost.store(true, Ordering::Release);
                    /* Hand shared DT tables to the next probe while tasks are still frozen,
                     * before thaw can drop pre-hibernation FDs/VMs or trigger reprobe. */
                    self.uat.detach();
                }
                self.fail_stop_with(
                    ENODEV,
                    if reprobe {
                        "hibernation cold restore: GPU firmware restarted by the boot; probing again"
                    } else {
                        "hibernation cold restore: GPU firmware lost; contained until reboot"
                    },
                );
                if reprobe {
                    if let Err(e) = shim::hib_reprobe(self.raw_dev) {
                        if let Some(dev) = self.dev() {
                            dev_err!(dev, "hibernation cold restore: probe not queued ({}); contained until reboot\n", e.to_errno());
                        }
                    }
                }
            }
            crate::sleep::HibRestoreAction::ThawInPlace => self.hib_thaw(),
            crate::sleep::HibRestoreAction::Noop => {}
        }
    }

    pub(crate) fn stage_a_prepare(&self) -> Result {
        let managed = shim::gpu_managed();
        if managed && (self.spec.sleep_stop != crate::chip::SleepStop::Commit
            || !self.spec.has_flag(CHIP_F_DUAL_ASC) || !self.stage_a_available())
        {
            return Err(ENODEV);
        }
        let via_fw = shim::pm_suspend_via_firmware() || managed;
        let allow_auto_live = via_fw && crate::sleep::live_clients_supported(self.spec)
            && self.stage_a_available();
        let paused_live = if allow_auto_live && self.stage_a.lock().allows_open() {
            self.stage_c_drain(true)?;
            self.stage_a_settle_quarantine();
            true
        } else { false };
        let action = {
            let mut g = self.stage_a.lock();
            let q = self.stage_a_quiescence();
            match g.begin_prepare_live(via_fw, q, shim::sleep_resume_count(), allow_auto_live) {
                Ok(act) => act,
                Err(e) => {
                    drop(g);
                    if paused_live { self.unpause_sleep(); }
                    return Err(e);
                }
            }
        };
        match action {
            crate::sleep::PrepareAction::SkipNonFirmware => {
                if paused_live { self.unpause_sleep(); }
                /*
                 * Drain executing GPU work and release apple-pmgr-misc / CLPC
                 * busy holds in .prepare before apple-pmgr-misc .suspend
                 * closes GPU busy admission.
                 */
                if self.is_healthy() && !self.stopped() {
                    self.stage_c_drain(false)?;
                    self.s2idle_paused.store(true, Ordering::Release);
                }
                self.clear_clpc_busy_for_sleep();
                let ctx = self.clpc_ctx.lock().clone();
                if let Some(ctx) = ctx { shim::clpc_quiesce(ctx.raw()); }
                Ok(())
            }
            crate::sleep::PrepareAction::KeepParked => {
                // Firmware already idled this domain before the first commit.
                if !self.spec.is_tier3() {
                    let res = shim::sleep_power_lower(
                        self.raw_dev, crate::sleep::policy_flags(self.spec),
                    );
                    if res.is_err() {
                        self.stage_a.lock().park_failed();
                        self.fail_stop("Stage A dark-wake re-sleep power lower failed");
                        return res;
                    }
                }
                if self.spec.sleep_stop == crate::chip::SleepStop::Commit {
                    let commit = shim::sleep_commit_prepare_quiesced(
                        self.raw_dev, crate::sleep::policy_flags(self.spec),
                    )?;
                    store_ptr(&self.stage_a_commit, commit);
                }
                Ok(())
            }
            crate::sleep::PrepareAction::ArmCommitStop { .. } => {
                self.stage_a_pause_workers();
                match self.stage_a_register_stop(paused_live) {
                    Ok(commit) => {
                        store_ptr(&self.stage_a_commit, commit);
                        Ok(())
                    }
                    Err(e) => {
                        if self.is_healthy() { self.stage_a_resume_workers(); }
                        self.stage_a.lock().abort_prepare_before_commit();
                        if paused_live { self.unpause_sleep(); }
                        Err(e)
                    }
                }
            }
        }
    }

    /// The system suspend is over and user space runs again. `.complete` has restarted the GPU
    /// unless a dark wake parked it and the sleep after that failed before this device's
    /// `.prepare`: then `.complete` did not run again, and every submission waits for the restart.
    pub(crate) fn stage_a_post_suspend(&self) {
        if !self.stage_a.lock().is_parked() { return; }
        if let Some(dev) = self.dev() {
            dev_warn!(dev, "dark wake over without a resume: restarting the GPU now\n");
        }
        self.stage_a_complete();
    }

    pub(crate) fn stage_a_complete(&self) {
        if matches!(
            crate::sleep::HibState::from_u8(self.hib_state.load(Ordering::Acquire)),
            crate::sleep::HibState::ColdPending
        ) {
            if let Err(e) = self.hib_cold_restore_sksm() {
                if let Some(dev) = self.dev() {
                    dev_err!(
                        dev,
                        "hibernation cold restore: in-place SKSM restart failed ({:?}); containing until reboot\n",
                        e,
                    );
                }
                self.uat.clear_hib_snapshot();
                self.hib_state.store(crate::sleep::HibState::Contained as u8, Ordering::Release);
                self.crashed.store(1, Ordering::Release);
                self.fail_stop_with(
                    ENODEV,
                    "hibernation cold restore: in-place SKSM restart failed; contained until reboot",
                );
                self.unpause_sleep();
            }
            return;
        }
        let commit: *mut c_void = swap_ptr(&self.stage_a_commit);
        let auto_live = self.stage_a.lock().is_auto_live();
        let mut saved_ps = self.stage_a_saved_ps.load(Ordering::Acquire);
        let mut wake_err = 0i32;
        let (commit_ran, commit_ok) = if commit.is_null() {
            (false, false)
        } else {
            let (ran, ok, err) = shim::sleep_commit_finish(commit, &mut saved_ps);
            wake_err = err;
            let stopped = ran && ok
                && (self.spec.is_classic_or_tier3() || self.stage_a_park_sksm(auto_live).is_ok());
            if stopped {
                if !self.spec.is_tier3() && self.pool.all_cached_retained() {
                    self.pool.release_cached();
                }
                self.stage_a_saved_ps.store(saved_ps, Ordering::Release);
            }
            (ran, stopped)
        };
        if wake_err != 0 {
            self.stage_a.lock().park_failed();
            if let Some(dev) = self.dev() {
                dev_err!(
                    dev, "Stage A dark-wake re-sleep GPU wake failed ({}): keeping module pinned\n",
                    wake_err,
                );
            }
            self.fail_stop("Stage A dark-wake re-sleep GPU wake failed");
            self.unpause_sleep();
            return;
        }
        let resumed_via_fw = shim::pm_resume_via_firmware();
        let post_resume_count = shim::sleep_resume_count();
        let dark_wake = shim::pm_dark_wake();
        let prep = self.spec.sleep_stop == crate::chip::SleepStop::Prepare;
        let action = self.stage_a.lock().on_complete_for(
            commit_ran, commit_ok, resumed_via_fw, post_resume_count, dark_wake, prep,
        );
        match action {
            crate::sleep::CompleteAction::Noop => {
                if self.s2idle_paused.swap(false, Ordering::AcqRel) {
                    self.unpause_sleep();
                }
            }
            crate::sleep::CompleteAction::DeferDarkWake => {}
            crate::sleep::CompleteAction::ParkRefused => self.stage_a_park_refused(),
            crate::sleep::CompleteAction::AbortedBeforeStop => {
                *self.stage_a_sram.lock() = None;
                if self.spec.is_tier3() {
                    let rt = self.tier3.lock().clone();
                    let res = rt.ok_or(ENODEV).and_then(|r| r.sleep_complete(false, &self.crashed));
                    if res.is_err() {
                        self.fail_stop("Tier 3 sleep abort failed");
                        self.unpause_sleep();
                        return;
                    }
                }
                let hib = crate::sleep::HibState::from_u8(self.hib_state.load(Ordering::Acquire));
                if matches!(hib, crate::sleep::HibState::Running) && self.is_healthy() {
                    self.stage_a_resume_workers();
                    self.unpause_sleep();
                }
            }
            crate::sleep::CompleteAction::PinFailed { reason } => {
                *self.stage_a_sram.lock() = None;
                if let Some(dev) = self.dev() {
                    dev_err!(
                        dev, "Stage A S2R restart pinned closed ({}): keeping module pinned\n",
                        reason,
                    );
                }
                self.fail_stop(reason);
                self.unpause_sleep();
            }
            crate::sleep::CompleteAction::WarmRestart { generation } => {
                let res = if self.spec.is_tier3() {
                    self.stage_a_warm_restart_tier3()
                } else if self.spec.is_classic() {
                    self.stage_a_warm_restart_classic()
                } else { self.stage_a_warm_restart_sksm(saved_ps) };
                let ok = res.is_ok();
                self.stage_a.lock().finish_restart(ok);
                if !ok { self.fail_stop("Stage A/C S2R warm restart failed"); }
                self.unpause_sleep();
                if let Some(dev) = self.dev() {
                    match res {
                        Ok(()) => dev_info!(
                            dev, "Stage A S2R warm restart gen={} complete (resumes={})\n",
                            generation, post_resume_count,
                        ),
                        Err(e) => dev_err!(
                            dev, "Stage A S2R warm restart gen={} failed ({:?}): pinned closed\n",
                            generation, e,
                        ),
                    }
                }
            }
        }
    }

    /// Powers the GPU on again after a stop, with automatic PM still off.
    fn stage_a_raise_domain(&self) -> Result {
        shim::g16_tvm_enable(self.raw_dev)?;
        shim::sleep_power_raise(
            self.raw_dev, self.stage_a_saved_ps.load(Ordering::Acquire),
            crate::sleep::policy_flags(self.spec),
        )
    }

    /// Keeps the firmware stopped after a refused sleep and fails all GPU work until a real wake
    /// restarts it. The GPU goes back on for the driver's register reads, without automatic PM:
    /// no firmware is there to keep it on.
    fn stage_a_park_refused(&self) {
        if let Err(e) = self.stage_a_raise_domain() {
            self.stage_a.lock().park_failed();
            if let Some(dev) = self.dev() {
                dev_err!(dev, "GPU power not back on after a refused sleep: {:?}\n", e);
            }
            self.fail_stop("Stage A refused sleep: GPU domain lost");
            self.unpause_sleep();
            return;
        }
        self.sleep_refused.store(true, Ordering::Release);
        /* Work kept for later fails now: nothing else wakes it before the next sleep. */
        self.progress.notify();
        self.classic_wake_all_waiters();
        if let Some(dev) = self.dev() {
            dev_warn!(
                dev,
                "sleep refused with the GPU firmware stopped: GPU work fails until the next deep sleep\n"
            );
        }
    }

    fn stage_a_warm_restart_tier3(&self) -> Result {
        if !self.stage_a_supported() || !self.is_healthy() || self.stopped() { return Err(ENODEV); }
        let rt = self.tier3.lock().clone().ok_or(ENODEV)?;
        let guard = self.acquire_rtk_pri().ok_or(ENODEV)?;
        // SAFETY: stage_a_supported checked the live ASC mapping through CPU_STATUS.
        let cpu = unsafe { self.asc_base.add(regs::ASC_CPU_CONTROL) };
        shim::rtkit_sleep_return(guard.ptr, cpu)?;
        rt.sleep_complete(true, &self.crashed)?;
        self.reset_gen.fetch_add(1, Ordering::AcqRel);
        self.stage_a_resume_workers();
        Ok(())
    }

    fn stage_a_warm_restart_classic(&self) -> Result {
        if !self.stage_a_supported() || !self.is_healthy() || self.stopped() { return Err(ENODEV); }
        let guard = self.acquire_rtk_pri().ok_or(ENODEV)?;
        let rtk = guard.ptr;
        {
            let mut guard = self.classic_base_bound.lock();
            *guard = ScsBinding::NONE;
            self.classic_base_bound_ptr.store(0, Ordering::Release);
            self.classic_base_has_replaced.store(false, Ordering::Release);
        }
        **self.classic_scs_bound.lock() =
            [const { ScsBinding::NONE }; crate::vm::CLASSIC_SCS_UNITS];
        let saved_ps = self.stage_a_saved_ps.load(Ordering::Acquire);
        self.stage_a_raise_domain()?;
        if !self.sgx_base.is_null() {
            self.stage_a.lock().fabric.restore(
                self.spec, self.sgx_size,
                // SAFETY: restore checks the full fabric window in the bound SGX mapping.
                |off| unsafe { bindings::readl(self.sgx_base.add(off).cast()) },
                // SAFETY: the same checked word offsets are used for the ordered writes.
                |off, val| unsafe { bindings::writel(val, self.sgx_base.add(off).cast()) },
            );
        }
        shim::sleep_power_auto_on(self.raw_dev, saved_ps)?;
        if self.asc_base.is_null() || self.asc_size < (regs::ASC_CPU_CONTROL + 4) as u64 {
            return Err(ENODEV);
        }
        // SAFETY: the bound device keeps this checked ASC mapping live.
        let cpu = unsafe { self.asc_base.add(regs::ASC_CPU_CONTROL) };
        self.pool.reset_cached_released();
        if let Some(sram) = self.spec.sleep_sram {
            shim::sleep_pmp_restore(self.raw_dev, false)?;
            if self.sgx_base.is_null() {
                return Err(ENODEV);
            }
            let snap = self.stage_a_sram.lock().take().ok_or(ENODATA)?;
            snap.restore(self.sgx_size, sram, |off, val| {
                // SAFETY: SramSnapshot::restore verified offset + save_len <= sgx_size.
                unsafe { shim::writeq(val, self.sgx_base.add(off)) }
            })?;
        }
        if self.spec.sleep_stop == crate::chip::SleepStop::Prepare {
            shim::rtkit_prepare_restart(rtk, cpu)?;
        } else {
            shim::rtkit_sleep_return(rtk, cpu)?;
        }
        if self.crashed.load(Ordering::Acquire) != 0 || !self.is_healthy() { return Err(EIO); }
        if self.spec.idle_power_off() {
            let devctl = self.init_store.lock().as_ref()
                .map(|o| (o.data.pri_ctrl_state, o.data.pri_devctl_ring));
            if let Some((ctrl, ring)) = devctl.filter(|(c, r)| !c.is_null() && !r.is_null()) {
                let rearm =
                    self.submit_classic_devctl_rec(rtk, ctrl, ring, abi::DEVCTL_IDLE_POWER_OFF, 1);
                match rearm {
                    // EAGAIN: the firmware has powered the GPU off already, so it is armed.
                    Ok(()) => {}
                    Err(e) if e == EAGAIN => {}
                    Err(e) => {
                        if let Some(dev) = self.dev() {
                            dev_warn!(
                                dev, "Stage A: post-sleep idle_power_off re-arm failed: {:?}\n",
                                e,
                            );
                        }
                    }
                }
            }
        }
        // As after a cold boot: only once the firmware is back and has its idle policy.
        if crate::sleep::stop_holds_gpu(self.spec) { self.enable_auto_pm(); }
        self.classic_doorbell_retry_mask.store(0, Ordering::Release);
        self.classic_coalesce_err.store(0, Ordering::Release);
        self.reset_gen.fetch_add(1, Ordering::AcqRel);
        self.stage_a_resume_workers();
        Ok(())
    }
}
