// SPDX-License-Identifier: GPL-2.0-only

//! Tier 3 (G13/G14 v27.2) queue accounting, boot, submission, retirement, and watchdog.

use super::*;

pub(crate) fn tier3_queue_try_inc(count: &AtomicU32, limit: u32) -> Result {
    let mut cur = count.load(Ordering::Acquire);
    loop {
        if cur >= limit {
            return Err(ENOSPC);
        }
        match count.compare_exchange_weak(cur, cur + 1, Ordering::AcqRel, Ordering::Acquire) {
            Ok(_) => return Ok(()),
            Err(next) => cur = next,
        }
    }
}

impl Firmware {
    #[inline(never)]
    pub(super) fn boot_tier3(&self, topo: &Topology, asc: &IoRegion, sgx: &IoRegion) -> Result {
        let rtk = self.init_rtkit_instance(0, false, true)?;
        let rt = crate::v27_2_rt::Tier3Runtime::boot(
            self.raw_dev,
            self.spec,
            topo,
            self.uat.clone(),
            self.pool.clone(),
            sgx,
            asc,
            rtk,
            &self.shmem_ready,
            &self.crashed,
        )?;
        for qi in 0..crate::v27_2_rt::COMP_QUEUES {
            self.register_slot(
                crate::v27_2_rt::COMP_EVENT_SLOTS[qi],
                rt.comp_slot(qi),
                rt.compute_user_stamp_cpu(qi),
                0,
                u32::MAX,
                None,
            );
        }
        /* Register the single logical render StampSlot on FS_EVENT_SLOT for active_slots,
         * PMP busy tracking, and shutdown cleanup; Tier 3 hardirq retires render stamps
         * across all FS_QUEUES via `rt.completed_render_stamp()`, never `read_user_stamp()`. */
        self.register_slot(
            crate::v27_2_rt::FS_EVENT_SLOT,
            rt.render_slot(),
            rt.fs_fw_stamp_cpu(),
            0,
            u32::MAX,
            None,
        );
        *self.tier3.lock() = Some(rt);
        Ok(())
    }

    pub(crate) fn try_take_tier3_queue(&self) -> Result {
        tier3_queue_try_inc(&self.tier3_open_queues, crate::chip::TIER3_QUEUE_LIMIT)
    }

    pub(crate) fn release_tier3_queue(&self) {
        self.tier3_open_queues.fetch_sub(1, Ordering::AcqRel);
    }

    pub(crate) fn tier3_source_gen(&self) -> Option<u64> {
        self.tier3.lock().as_ref().map(|rt| rt.source_gen())
    }

    /// Whether Tier 3 recovery holds submissions.
    pub(crate) fn tier3_recovering(&self) -> bool {
        self.tier3.lock().as_ref().is_some_and(|rt| rt.is_recovering())
    }

    /// See `Tier3Runtime::render_waits_on_cpu`.
    pub(crate) fn tier3_render_waits_on_cpu(&self) -> bool {
        self.tier3.lock().as_ref().is_some_and(|rt| rt.render_waits_on_cpu())
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn submit_tier3_compute(
        &self,
        queue_id: u32,
        sticky_qi: &mut Option<usize>,
        uapi_prio: u8,
        owner: Option<&Arc<crate::fence::ComputeOwner>>,
        vm: &Arc<crate::vm::Vm>,
        usc_exec_base: u64,
        decoded: &crate::ring::DecodedCmd,
        ts_node: &mut Option<KBox<crate::fence::TsDropNode>>,
        pending_db: &mut u16,
        hw_waits: &crate::v27_2_rt::Tier3HwWaits,
    ) -> Result<crate::v27_2_rt::Tier3Submit> {
        let rt = self.tier3.lock().clone().ok_or(ENODEV)?;
        let _ = self.retire_tier3_slots_hardirq(&rt);
        /* Mark PMP memory-floor busy before publishing; the chosen compute event slot
         * is marked active inside `rt.submit_compute` once selected under the submit lock. */
        self.note_pmp_gpu_busy();
        let mut picked_qi = None;
        let res = rt.submit_compute(
            queue_id,
            sticky_qi,
            uapi_prio,
            owner,
            vm,
            usc_exec_base,
            decoded,
            ts_node,
            pending_db,
            hw_waits,
            |qi| {
                picked_qi = Some(qi);
                self.note_slot_active(crate::v27_2_rt::COMP_EVENT_SLOTS[qi]);
            },
        );
        if matches!(res, Ok(crate::v27_2_rt::Tier3Submit::Submitted(_))) {
            if let Some(qi) = picked_qi {
                self.note_slot_active(crate::v27_2_rt::COMP_EVENT_SLOTS[qi]);
            }
        } else {
            if let Some(qi) = picked_qi {
                let ev = crate::v27_2_rt::COMP_EVENT_SLOTS[qi];
                self.clear_slot_if_idle(ev, &rt.comp_slot(qi));
            }
            self.maybe_clear_pmp_gpu_busy();
        }
        res
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn submit_tier3_render(
        &self,
        uapi_prio: u8,
        vm: &Arc<crate::vm::Vm>,
        usc_exec_base: u64,
        decoded: &crate::ring::DecodedCmd,
        ts_node: &mut Option<KBox<crate::fence::TsDropNode>>,
        pending_db: &mut u16,
        allow_expand: bool,
        ta_waits: &crate::v27_2_rt::Tier3HwWaits,
        fs_waits: &crate::v27_2_rt::Tier3HwWaits,
    ) -> Result<crate::v27_2_rt::Tier3Submit> {
        let rt = self.tier3.lock().clone().ok_or(ENODEV)?;
        let _ = self.retire_tier3_slots_hardirq(&rt);
        self.note_slot_active(crate::v27_2_rt::FS_EVENT_SLOT);
        self.note_pmp_gpu_busy();
        let res = rt.submit_render(
            uapi_prio,
            vm,
            usc_exec_base,
            decoded,
            ts_node,
            pending_db,
            allow_expand,
            ta_waits,
            fs_waits,
        );
        if matches!(res, Ok(crate::v27_2_rt::Tier3Submit::Submitted(_))) {
            self.note_slot_active(crate::v27_2_rt::FS_EVENT_SLOT);
        } else {
            self.clear_slot_if_idle(crate::v27_2_rt::FS_EVENT_SLOT, &rt.render_slot());
            self.maybe_clear_pmp_gpu_busy();
        }
        res
    }

    pub(crate) fn ring_tier3_doorbells(&self, mask: u16) -> Result {
        if mask == 0 {
            return Ok(());
        }
        self.sksm_clpc_busy_publish();
        let rt = self.tier3.lock().clone().ok_or(ENODEV)?;
        let res = rt.ring_doorbells(mask);
        shim::hrtimer_arm(
            load_ptr(&self.tier3_recheck_timer),
            crate::v27_2_rt::TIER3_SUBMIT_RECHECK_NS,
        );
        res
    }

    fn drain_tier3_vm(&self, vm_uid: u64, limit: Delta) -> bool {
        let rt = self.tier3.lock().clone();
        rt.is_some_and(|rt| {
            rt.drain_vm(vm_uid, limit, |cs, rs| self.retire_tier3_slots_values(cs, rs))
        })
    }

    pub(super) fn tier3_park_verdict(&self, vm: &crate::vm::Vm) -> ParkVerdict {
        let halted = self.halted.load(Ordering::Acquire);
        let idle = !halted && self.drain_tier3_vm(vm.uid(), Delta::ZERO);
        let rt_healthy = self.tier3.lock().as_ref()
            .is_some_and(|rt| rt.healthy.load(Ordering::Acquire));
        /* `shutdown` sets `shutdown_done` before it takes the health away: read it last. */
        let healthy = rt_healthy && self.is_healthy();
        let shutting_down = self.shutdown_done.load(Ordering::Acquire);
        ParkVerdict::new(halted, idle, vm.is_quarantined(), healthy, shutting_down)
    }

    /// The last queue of `vm` closed. Waits a bounded time for firmware to finish with the VM,
    /// and parks it, with its ASID and quota claims, if that is not enough.
    pub(crate) fn settle_tier3_vm(&self, vm: &Arc<crate::vm::Vm>) {
        let _ = self.drain_tier3_vm(vm.uid(), crate::v27_2_rt::TIER3_VM_DRAIN);
        if self.tier3_parked.settle(vm, |vm| self.tier3_park_verdict(vm)) {
            self.arm_progress_watchdog();
        }
    }

    /// Releases the parked VMs firmware is done with. Returns whether any stay parked.
    pub(super) fn reclaim_parked_tier3(&self) -> bool {
        if self.tier3_parked.is_empty() { return false; }
        /* The page table handoff needs awake firmware. */
        if !self.sleep_paused.load(Ordering::Acquire) {
            self.tier3_parked.reclaim(|vm| self.tier3_park_verdict(vm));
        }
        !self.tier3_parked.is_empty()
    }

    pub(crate) fn tier3_vm_idle_trylock(&self, vm_uid: u64) -> bool {
        if !self.is_healthy() || self.stopped() {
            return false;
        }
        let Some(rt) = self.tier3.try_lock().and_then(|g| g.clone()) else {
            return false;
        };
        rt.vm_idle_trylock(vm_uid)
    }

    pub(crate) fn take_tier3_timestamps_trylock(&self, into: &mut crate::fence::TsDropList) {
        let rt = self.tier3.try_lock().and_then(|g| g.clone());
        if let Some(rt) = rt {
            rt.take_retired_ts(into);
        }
    }

    #[inline(never)]
    pub(super) fn retire_tier3_slots_values(
        &self,
        cs: [u64; crate::v27_2_rt::COMP_QUEUES],
        rs: u64,
    ) -> u32 {
        const SLOTS: usize = crate::v27_2_rt::COMP_QUEUES + 1;
        const_assert!(SLOTS <= u32::BITS as usize);
        let gpu_ts = shim::timer_counter();
        let now_ns = crate::fence::now_ns();
        let mut total = 0u32;
        let mut drained = false;
        let mut remaining: u32 = (1u32 << SLOTS) - 1;
        let mut batch = crate::fence::SignalBatch::new();
        while remaining != 0 {
            {
                let slots = self.slots.lock();
                let mut iter_bits = remaining;
                while iter_bits != 0 {
                    let k = iter_bits.trailing_zeros() as usize;
                    iter_bits &= iter_bits - 1;
                    let (ev, hw_stamp) = if k < crate::v27_2_rt::COMP_QUEUES {
                        (crate::v27_2_rt::COMP_EVENT_SLOTS[k], cs[k])
                    } else {
                        (crate::v27_2_rt::FS_EVENT_SLOT, rs)
                    };
                    let mut more = false;
                    if ev < MAX_QIDS {
                        if let Some(ent) = slots[ev as usize].as_ref() {
                            if ent.slot.in_flight() == 0 {
                                self.clear_slot_if_idle(ev, &ent.slot);
                            } else {
                                let asid = ent.asid;
                                let (retired, slot_more) = ent.slot.retire_hardirq_into(
                                    hw_stamp, gpu_ts, &mut batch, |start, end, measured| {
                                        self.feed.note_pass(asid, start, end, now_ns, measured);
                                    },
                                );
                                more = slot_more;
                                total = total.saturating_add(retired);
                                if !more && ent.slot.in_flight() == 0 {
                                    self.clear_slot_if_idle(ev, &ent.slot);
                                }
                            }
                        }
                    }
                    if !more {
                        remaining &= !(1u32 << k);
                    }
                    if batch.is_full() {
                        break;
                    }
                }
                if remaining == 0 {
                    drained = total != 0 && !self.any_active_in_flight_locked(&slots);
                }
            }
            batch.flush();
        }
        if total != 0 {
            self.progress.notify();
            if drained {
                self.maybe_clear_pmp_gpu_busy();
            }
        }
        total
    }

    fn retire_tier3_slots_hardirq(&self, rt: &crate::v27_2_rt::Tier3Runtime) -> u32 {
        let (cs, _) = rt.completed_compute_stamps();
        let (rs, _) = rt.completed_render_stamp();
        self.retire_tier3_slots_values(cs, rs)
    }

    /// Hang-detection watchdog for Tier 3: logs a diagnostic snapshot if an in-flight
    /// compute or render stamp makes no progress past `hang_timeout_ms`, and queues
    /// `tier3_event_work` if firmware opened recovery phase 1, a recheck is due, or
    /// telemetry rings need draining. Strictly diagnostic: never retires fences directly.
    pub(super) fn check_tier3_progress(&self) {
        let rt = self.tier3.lock().clone();
        let Some(rt) = rt else { return; };
        if !rt.healthy.load(Ordering::Acquire) {
            return;
        }
        let now = crate::fence::now_ns();
        let timeout_ms = crate::module_parameters::hang_timeout_ms.value().max(1);
        let timeout_ns = u64::from(timeout_ms) * 1_000_000;
        let mut next: Option<u64> = None;
        let mut stalled = false;
        for qi in 0..crate::v27_2_rt::COMP_QUEUES {
            let slot = rt.comp_slot(qi);
            let Some(since) = slot.progress_since() else {
                continue;
            };
            let deadline = since.saturating_add(timeout_ns);
            if now > deadline {
                stalled = true;
            } else {
                next = Some(next.map_or(deadline, |n| n.min(deadline)));
            }
        }
        if let Some(since) = rt.render_slot().progress_since() {
            let deadline = since.saturating_add(timeout_ns);
            if now > deadline {
                stalled = true;
            } else {
                next = Some(next.map_or(deadline, |n| n.min(deadline)));
            }
        }
        let w = load_ptr::<shim::DelayedWorkCtx>(&self.progress_watchdog);
        if stalled {
            if let Some(dev) = self.dev() {
                rt.log_stall_diagnostics(dev, timeout_ms);
            }
            if rt.recovery_phase_open() || rt.recheck_due() || rt.telemetry_rings_need_drain() {
                queue_work(&self.tier3_event_work);
            }
            shim::delayed_work_arm(w, timeout_ms);
            return;
        }
        if let Some(deadline) = next {
            let ms = deadline.saturating_sub(now).div_ceil(1_000_000).max(1);
            shim::delayed_work_arm(w, u32::try_from(ms).unwrap_or(u32::MAX));
        }
    }
}
