// SPDX-License-Identifier: GPL-2.0-only

//! Direct Classic 27.2 compute and render ring submission.

use super::*;

pub(super) type ClassicRenderGuard<'a> = kernel::sync::lock::Guard<
    'a,
    Option<crate::vm::VmClassicRenderState>,
    kernel::sync::lock::mutex::MutexBackend,
>;

/// # Safety
/// `ring` must cover a 256-entry (`0x800` bytes) Classic work ring at `ring_off`.
#[inline(always)]
pub(super) unsafe fn push_classic_ring(ring: &FwObj, ring_off: usize, head: &mut u32, val: u64) {
    let idx = (*head & 0xff) as usize;
    *head = (*head + 1) & 0xff;
    let off = ring_off + idx * 8;
    // SAFETY: caller guarantees `ring_off + 256 * 8 <= ring.size`.
    unsafe {
        core::ptr::write_volatile(ring.cpu.add(off).cast::<u64>(), val.to_le());
    }
    ring.clean_range_nodsb(off, 8);
}

/// # Safety
/// `bar_off + 0x40 <= work.size` and `ring` must cover a 256-entry ring at `ring_off`.
#[inline(always)]
#[allow(clippy::too_many_arguments)]
pub(super) unsafe fn push_classic_barrier(
    work: &FwObj, bar_off: usize, ring: &FwObj, ring_off: usize, head: &mut u32, wait_va: u64,
    wait_val: u32, wait_ev: u32, target_stamp: u32, initbm: bool,
) {
    // SAFETY: caller guarantees `bar_off + 0x40 <= work.size`.
    unsafe {
        let bd = core::slice::from_raw_parts_mut(work.cpu.add(bar_off), 0x40);
        cmd::encode_classic_barrier(bd, wait_va, wait_val, wait_ev, target_stamp, initbm);
    }
    work.clean_range_nodsb(bar_off, 0x40);
    // SAFETY: caller guarantees `ring` covers the 256-entry ring at `ring_off`.
    unsafe { push_classic_ring(ring, ring_off, head, work.gpu_va + bar_off as u64) };
}

#[inline(always)]
pub(super) fn attach_cmd_timestamps(
    slot: &StampSlot, stamp_val: u64, cmd: &DecodedCmd, has_replay: bool,
    head: &mut Option<KBox<Deferred>>, prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>,
) {
    if has_replay {
        if let Some(r) = head.as_deref_mut().and_then(|h| {
        let next = h.next;
        h.replay.get_mut(next)
    }) {
            r.parked.timestamps = slot.attach_timestamps(stamp_val, r.parked.timestamps.take());
        }
    } else if cmd.has_timestamps {
        let src = match head.as_mut() { Some(h) => &mut h.ts_writes, None => prepared_ts, };
        if let Some(i) = src.iter().position(|(c, _)| *c == cmd.end_cons) {
            let (_, w) = src.swap_remove(i);
            if let Some(w) = slot.attach_timestamps(stamp_val, Some(w)) {
                let _ = src.push_within_capacity((cmd.end_cons, w));
            }
        }
    }
}

impl Queue {
    #[inline(never)]
    pub(super) fn resolve_classic_cross_pins(
        &self, fw_waits: &FwWaits, channel: usize, prep_rgen: u64,
        out: &mut [Option<(crate::fw::ClassicPipePinGuard, FwSource, Fence)>; 2],
    ) -> Option<Fence> {
        let mut srcs: [Option<(FwSource, Fence)>; 2] = [const { None }; 2];
        let n = fw_waits.peek_classic_sources(true, channel, Some(self.event_id), &mut srcs);
        for (i, entry) in srcs[..n].iter_mut().enumerate() {
            let Some((src, f)) = entry.take() else { continue; };
            if shim::fence_is_signaled(f.raw()) {
                if shim::fence_error(f.raw()) < 0 {
                    return Some(f);
                }
                continue;
            }
            if let Some(pin) = self.fw.pin_classic_producer(src.qid, self.vm.id, prep_rgen) {
                out[i] = Some((pin, src, f));
            } else {
                return Some(f);
            }
        }
        None
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn resolve_classic_render_cross_pins(
        &self, fw_waits: &FwWaits, channel: usize, prep_rgen: u64, own_fs_event_id: u32,
        render_in_flight: bool, prev_submitted: u64, pipe_last_target: u32,
        out: &mut [Option<(crate::fw::ClassicPipePinGuard, FwSource, Fence)>; 2],
        self_render_target: &mut Option<u32>,
        self_render_prods: &mut [Option<Fence>; 2],
    ) -> Option<Fence> {
        let mut srcs: [Option<(FwSource, Fence)>; 2] = [const { None }; 2];
        let n = fw_waits.peek_classic_sources(false, channel, None, &mut srcs);
        for (i, entry) in srcs[..n].iter_mut().enumerate() {
            let Some((src, f)) = entry.take() else { continue; };
            if shim::fence_is_signaled(f.raw()) {
                if shim::fence_error(f.raw()) < 0 {
                    return Some(f);
                }
                continue;
            }
            if src.render && src.qid == own_fs_event_id {
                let target = src.ts as u32;
                if !render_in_flight
                    || prev_submitted == 0
                    || pipe_last_target.wrapping_sub(target) >= 0x8000_0000
                {
                    return Some(f);
                }
                *self_render_target = Some(match *self_render_target {
                    Some(cur) => classic_stamp_max(cur, target),
                    None => target,
                });
                self_render_prods[i] = Some(f);
                continue;
            }
            if let Some(pin) = self.fw.pin_classic_producer(src.qid, self.vm.id, prep_rgen) {
                out[i] = Some((pin, src, f));
            } else {
                return Some(f);
            }
        }
        None
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn submit_classic_compute<'a>(
        &'a self, g: &mut QueueInner, compute: &ClassicCompute, pipe: &mut ClassicCompPipe,
        db: &mut KickDoorbells<'a>, head: &mut Option<KBox<Deferred>>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, fw_waits: &mut FwWaits, cmd: &DecodedCmd,
        cmds: &[DecodedCmd], ci: usize, stamp_prep: &mut StampPrep, room: &mut Option<RingRoom<'a>>,
        scs: crate::rt::classic::Seeds, classic_guard: Option<crate::fw::ClassicSubmitGuard<'a>>,
        prior_render_bar: Option<(u64, u32, u32, bool)>, channel: usize, can_fw_wait: bool,
        prep_rgen: u64, is_g15_abi: bool, drained: bool, long: bool, classic_rt: bool,
        has_replay: bool, manager_freed: &mut Option<Arc<crate::vm::ClassicScsFw>>,
    ) -> Result<ClassicComputeOutcome> {
        let mut prior_render_bar = prior_render_bar;
        let mut cross_pins: [Option<(crate::fw::ClassicPipePinGuard, FwSource, Fence)>; 2] =
            [const { None }; 2];
        if self.spec.firmware_cross_waits() && can_fw_wait && fw_waits.has_pending() {
            if let Some(blocker) = self.resolve_classic_cross_pins(
                fw_waits, channel, prep_rgen, &mut cross_pins,
            ) {
                drop(cross_pins);
                return Ok(ClassicComputeOutcome::Blocked(blocker));
            }
        }
        let mut emit_cross = [false; 2];
        let mut merged_cross = false;
        for (i, slot) in cross_pins.iter().enumerate() {
            let Some((pin, src, _)) = slot else { continue; };
            if pin.is_render() {
                if let Some((va, tgt, ev, had_ib)) = prior_render_bar {
                    if ev == pin.event_id() {
                        prior_render_bar = Some((
                            va,
                            classic_stamp_max(tgt, src.ts as u32),
                            ev,
                            had_ib || pin.had_initbm(),
                        ));
                        merged_cross = true;
                        continue;
                    }
                }
            }
            emit_cross[i] = true;
        }
        let max_cross = 2usize.saturating_sub(usize::from(prior_render_bar.is_some()));
        if emit_cross.iter().filter(|&&e| e).count() > max_cross {
            let blocker = cross_pins.iter_mut().find_map(|s| s.take().map(|(_, _, f)| f));
            drop(cross_pins);
            return match blocker {
                Some(f) => Ok(ClassicComputeOutcome::Blocked(f)),
                None => Err(EAGAIN),
            };
        }
        let comp_in_flight_n = self.stamp_slot.in_flight();
        let comp_in_flight = comp_in_flight_n > 0;
        let fw_times = if cmd.compute.sampler_heap != 0 || cmd.compute.sampler_count != 0 {
            FwTimes::None
        } else {
            let cw_off = (pipe.submitted as usize % CL_WORK_SLOTS) * CL_WORK_SLOT_STRIDE;
            // SAFETY: the ticks lie inside the work slot at `cw_off`.
            FwTimes::ClassicCompute(unsafe { pipe.work_obj.cpu.add(cw_off + CL_COMPUTE_TICKS_OFF) })
        };
        stamp_prep.owner = Some(compute.owner.clone());
        let (fence, stamp_val) = self.stamp_slot.push_full(stamp_prep, None, fw_times)?;
        let rollback = StampRollback::new(&self.fw, self.event_id, &self.stamp_slot, stamp_val);
        if room.is_none() { return Err(ENODEV); }
        let cur_rgen = self.fw.reset_generation();
        let (pool, unit, manager) = if scs.needed != 0 {
            let (refs, _seeds, k, page) = self.vm.commit_classic_scs()?;
            (refs, Some(k), page)
        } else {
            let (refs, page) = self.vm.commit_classic_compute_pool(&fence, cur_rgen)?;
            (refs, None, page)
        };
        self.stamp_slot.set_ray(stamp_val, long, false);
        rollback.commit();
        g.own_compute.publish(stamp_val, cmd.has_timestamps);
        attach_cmd_timestamps(&self.stamp_slot, stamp_val, cmd, has_replay, head, prepared_ts);
        if pipe.last_rgen != cur_rgen { pipe.clear_slots(); }
        let cwork = &pipe.work_obj;
        let scratch = &pipe.fw_scratch;
        let cached = &pipe.fw_cached;
        let cslot = (pipe.submitted as usize) % CL_WORK_SLOTS;
        let cw_off = cslot * CL_WORK_SLOT_STRIDE;
        let cs_off = cw_off + 0x2000;
        let cb_off = cw_off + 0x3000;
        let work_fw_va = cwork.gpu_va + cw_off as u64;
        let work_low_va = pipe.work_gva + cw_off as u64;
        let seq_fw_va = cwork.gpu_va + cs_off as u64;
        let stamp_va = scratch.gpu_va + CL_USER_STAMP_OFF as u64;
        let qinfo_va = cached.gpu_va + CL_QINFO_OFF as u64;
        let notifier_va = (if is_g15_abi { scratch.gpu_va } else { cached.gpu_va })
            + (CL_NOTIFIER_OFF + 0x400) as u64;
        let fw_stamp_va = cached.gpu_va + CL_FW_STAMP_OFF as u64;
        let target_stamp = (stamp_val as u32).wrapping_mul(0x100);
        let comp_idx = self.fw.classic_next_compute_index();
        let is_first = !pipe.registered;
        pipe.submitted = pipe.submitted.wrapping_add(1);
        pipe.last_target = target_stamp;
        pipe.last_rgen = cur_rgen;
        let p = ComputeEncodeParams {
            desc_low_va: work_low_va, desc_fw_va: work_fw_va, seq_fw_va, qinfo_fw_va: qinfo_va,
            notifier_fw_va: notifier_va, fw_stamp_va,
            stats_fw_va: self.fw.classic_compute_activity_va(),
            descriptor_fw_va: pool.descriptor_fw, counter_fw_va: pool.counter_fw,
            its_fw_va: pool.its_fw, aux_fw_va: pool.aux_fw, aux_gva: pool.aux_gva,
            context_store_gva: pool.context_store_gva, pool_state_gva: pool.pool_state_gva,
            page_list_gva: pool.page_list_gva, cdm_base_va: cmd.compute.cdm_ctrl_stream_base,
            cdm_end_va: cmd.compute.cdm_ctrl_stream_end, sampler_heap_va: cmd.compute.sampler_heap,
            sampler_count: cmd.compute.sampler_count, usc_exec_base: self.usc_exec_base,
            preempt_va: pool.preempt_gva, stamp_va, ts_start_va: 0, ts_end_va: 0,
            context_id: self.vm.asid(), stamp_val: target_stamp, event_slot: self.event_id,
            uma_slot: pool.uma_slot, compute_index: comp_idx,
            binding_generation: self.vm.binding_generation(), is_g15s: is_g15_abi,
            classic: self.spec.classic,
            ray: cmd.compute_ray,
        };
        // SAFETY: `cw_off + 0x3040 <= CL_WORK_TOTAL_BYTES`.
        unsafe {
            let w_dst = core::slice::from_raw_parts_mut(cwork.cpu.add(cw_off), 0x1000);
            let s_dst = core::slice::from_raw_parts_mut(cwork.cpu.add(cs_off), 0x300);
            let _ = pipe.comp_template.encode(
                cslot, w_dst, s_dst, &p,
                |off, len| cwork.clean_range_nodsb(cw_off + off, len),
                |off, len| cwork.clean_range_nodsb(cs_off + off, len),
            );
        }
        self.vm.mark_binding_published();
        let c_head_before = pipe.head;
        let mut c_head = c_head_before;
        if let Some((fs_user_stamp_va, fs_target, fs_ev, fs_had_initbm)) = prior_render_bar {
            let hold = classic_fs_compute_hold(fs_had_initbm, self.fw.classic_initbm_in_flight());
            // SAFETY: `cb_off + 0x40 <= CL_WORK_TOTAL_BYTES` and `CL_RING_OFF` is a 256-entry ring.
            unsafe {
                push_classic_barrier(
                    cwork, cb_off, cached, CL_RING_OFF, &mut c_head,
                    fs_user_stamp_va, fs_target, fs_ev, target_stamp, hold,
                );
            }
        }
        let mut cross_bar_count = 0usize;
        for (i, slot) in cross_pins.iter_mut().enumerate() {
            let Some((pin, src, prod_fence)) = slot.take() else { continue; };
            if emit_cross[i] {
                let bar_off =
                    cb_off + (usize::from(prior_render_bar.is_some()) + cross_bar_count) * 0x40;
                let hold = if pin.is_render() {
                    classic_fs_compute_hold(pin.had_initbm(), self.fw.classic_initbm_in_flight())
                } else {
                    is_g15_abi || self.fw.classic_initbm_in_flight()
                };
                // SAFETY: `bar_off + 0x40 <= CL_WORK_TOTAL_BYTES` and `CL_RING_OFF` is a 256-entry ring.
                unsafe {
                    push_classic_barrier(
                        cwork, bar_off, cached, CL_RING_OFF, &mut c_head,
                        pin.barrier_stamp_va(false), src.ts as u32, pin.event_id(),
                        target_stamp, hold,
                    );
                }
                cross_bar_count += 1;
            }
            self.stamp_slot.set_producer(stamp_val, &prod_fence);
            self.stamp_slot.set_classic_pin(stamp_val, pin);
        }
        // The ring orders a wait for another queue's command on it, but its failure must still
        // cancel this one.
        if self.spec.shares_vm_compute_pipe() {
            if let Some(own) = fw_waits.own_fence(self.event_id) {
                self.stamp_slot.set_producer(stamp_val, &own);
            }
        }
        let had_fw_wait = cross_bar_count != 0
            || merged_cross
            || (!fw_waits.is_taken(true, channel, prep_rgen) && fw_waits.has_pending());
        if had_fw_wait {
            fw_waits.mark_classic_taken(true, channel);
        }
        // Store rgen before vm_id (Release) so consumers loading vm_id (Acquire) see matching rgen.
        pipe.pin.rgen.store(cur_rgen, Ordering::Relaxed);
        pipe.pin.vm_id.store(self.vm.id, Ordering::Release);
        // SAFETY: ring lies inside `fw_cached`, threshold and qstate inside `fw_scratch`.
        unsafe {
            push_classic_ring(cached, CL_RING_OFF, &mut c_head, work_fw_va);
            pipe.head = c_head;
            pipe.slot_head[cslot] = c_head;
            pipe.slot_used |= 1u64 << cslot;
            core::ptr::write_volatile(
                scratch.cpu.add(CL_THRESHOLD_OFF).cast::<u64>(), stamp_val.to_le(),
            );
            shim::dsb_sy();
            core::ptr::write_volatile(
                scratch.cpu.add(CL_QSTATE_OFF + 0x40).cast::<u32>(), c_head.to_le(),
            );
        }
        let next_head = c_head;
        let entries = c_head.wrapping_sub(c_head_before) & 0xff;
        let defer = may_defer_classic_doorbell(
            comp_in_flight, true, is_first, cmds.get(ci + 1), drained,
        );
        let coalesce_tx = defer && cmds.get(ci + 1).is_some();
        let rec = ClassicComputeSubmit {
            qinfo_va,
            head: next_head as u16,
            event_id: self.event_id as u8,
            new_queue: is_first,
            entries,
            pipe_id: pipe.qid,
            seq: pipe.submitted,
        };
        let ioctl_coalesce = !coalesce_tx
            && cmds.get(ci + 1).is_none()
            && !db.is_pending()
            && crate::fw::classic_ioctl_coalesce_eligible(
                comp_in_flight_n, is_first, false, classic_rt,
                prior_render_bar.is_some(), had_fw_wait,
                drained, self.fw.classic_waiter_count(),
            );
        if let Some(mut c_room) = room.take() {
            if ioctl_coalesce {
                match self.fw.enqueue_classic_compute_coalesce(
                    &mut c_room, rec.qinfo_va, rec.head, rec.event_id, rec.entries,
                    rec.pipe_id, rec.seq,
                ) {
                    Ok(crate::fw::ClassicTxCoalesceOutcome::Deferred) => {}
                    Ok(crate::fw::ClassicTxCoalesceOutcome::Enqueued(ch)) => {
                        db.publish_classic(ch, false);
                    }
                    Ok(crate::fw::ClassicTxCoalesceOutcome::EnqueuedPair(..)) => {}
                    Err(e) => self.fw.published_or_lost(Err(e), "compute doorbell refused"),
                }
            } else {
                db.publish_classic_compute(rec, c_room, coalesce_tx, defer);
            }
        }
        let comp_event_id = pipe.event_id;
        pipe.registered = true;
        *manager_freed = match unit {
            Some(k) => self.fw.classic_scs_bind(k, &manager, &fence),
            None => self.fw.classic_base_bind(&manager, &fence),
        };
        if let Some(guard) = classic_guard {
            guard.finish_compute(fence.clone(), &self.stamp_slot, &compute.owner);
        }
        g.published_compute(
            cmd,
            ComputeMark { seq: cmd.cseq, kick: stamp_val, stamp: u64::from(target_stamp), ch: 0 },
        );
        if self.spec.firmware_cross_waits() && fw_waits.has_host_ts() {
            g.foreign_ts_writers.record(fw_waits);
        }
        let visible = cmd.compute.compute_flags
            & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION != 0;
        let visible_ok = !self.spec.compute_visible_completion() || visible;
        if self.spec.firmware_cross_waits() && visible_ok && cur_rgen == prep_rgen {
            fence::export_source(
                &fence, g.own_compute.source(&self.stamp_slot, comp_event_id, self.vm.id, cur_rgen),
            );
        }
        if cmd.has_timestamps { g.pending_comp_ts = true; }
        g.last_was_compute = true;
        Ok(ClassicComputeOutcome::Submitted(fence))
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn submit_classic_render<'a>(
        &'a self, g: &mut QueueInner, db: &mut KickDoorbells<'a>, head: &mut Option<KBox<Deferred>>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, fw_waits: &mut FwWaits, cmd: &DecodedCmd,
        cmds: &[DecodedCmd], ci: usize, stamp_prep: &mut StampPrep, room: &mut Option<RingRoom<'a>>,
        room2: &mut Option<RingRoom<'a>>, classic_render: Option<(ClassicRenderGuard<'_>, u64)>,
        classic_guard: Option<crate::fw::ClassicSubmitGuard<'a>>,
        render_scs: crate::rt::classic::Seeds, channel: usize, can_fw_wait: bool,
        is_g15_abi: bool, drained: bool, long: bool, has_replay: bool,
        manager_freed: &mut Option<Arc<crate::vm::ClassicScsFw>>,
    ) -> Result<ClassicRenderOutcome> {
        let comp_in_flight = self.latest_compute(g).is_some();
        let comp_retired = if comp_in_flight { self.stamp_slot.retired_lockless() } else { 0 };
        let comp_pipe_info = self.classic_compute.as_ref().filter(|_| comp_in_flight)
            .map(|c| (c.lease.user_stamp_va, g.own_compute.target(), c.lease.event_id));
        let (mut rp_guard, prepared_rgen) = classic_render.ok_or(ENODEV)?;
        if room.is_none() || room2.is_none() { return Err(ENODEV); }
        let st = (*rp_guard).as_mut().ok_or(ENODEV)?;
        let pending_renders = st.stamp_slot.in_flight();
        let render_in_flight = pending_renders != 0;
        let (ta_comp_t, frag_comp_t) = ring::render_compute_targets(cmd);
        let ta_comp_bar = ta_comp_t.and_then(|seq| {
            resolve_classic_comp_bar(
                &g.comp_log, seq, comp_in_flight, comp_pipe_info, comp_retired,
            )
        });
        let frag_comp_bar = frag_comp_t.and_then(|seq| {
            resolve_classic_comp_bar(
                &g.comp_log, seq, comp_in_flight, comp_pipe_info, comp_retired,
            )
        });
        let want_scs = render_scs.needed != 0;
        let mode_changed = st.pipe.scs_mode != want_scs;
        let mut cross_pins: [Option<(crate::fw::ClassicPipePinGuard, FwSource, Fence)>; 2] =
            [const { None }; 2];
        let mut self_render_target = None;
        let mut self_render_prods: [Option<Fence>; 2] = [const { None }; 2];
        if self.spec.firmware_render_cross_waits() && can_fw_wait && fw_waits.has_pending() {
            if let Some(blocker) = self.resolve_classic_render_cross_pins(
                fw_waits, channel, prepared_rgen, st.pipe.fs_event_id, render_in_flight,
                st.pipe.submitted, st.pipe.last_target, &mut cross_pins, &mut self_render_target,
                &mut self_render_prods,
            ) {
                drop(cross_pins);
                return Ok(ClassicRenderOutcome::Blocked(blocker));
            }
        }
        let cross_count = cross_pins.iter().filter(|s| s.is_some()).count();
        if cross_count != 0 {
            let rp = st.pipe.pool.as_deref().ok_or(ENODEV)?;
            let will_initbm = Vm::classic_render_initbm(
                rp, self.vm.id, prepared_rgen, mode_changed,
                want_scs.then(|| self.vm.classic_scs_render_submitted()),
            );
            let has_fs_wait = self_render_target.is_some()
                || (render_in_flight && st.pipe.submitted > 0 && cmd.render.ta_prior_render != 0);
            let has_init_bar = ta_comp_bar.is_some() || (is_g15_abi && comp_pipe_info.is_some());
            let non_cross = classic_ta_non_cross_entries(
                will_initbm, has_fs_wait, has_init_bar,
                !will_initbm && pending_renders != 0,
                !will_initbm && ta_comp_bar.is_some(),
            );
            let max_cross =
                (crate::vm::CLASSIC_MAX_TA_RING_ENTRIES as usize).saturating_sub(non_cross);
            if cross_count > max_cross {
                let blocker = cross_pins.iter_mut().find_map(|s| s.take().map(|(_, _, f)| f));
                drop(cross_pins);
                return match blocker {
                    Some(f) => Ok(ClassicRenderOutcome::Blocked(f)),
                    None => Err(EAGAIN),
                };
            }
        }
        let active_slots =
            st.pipe.pool.as_deref().map_or(CLASSIC_RENDER_SLOTS, |rp| rp.slot_count());
        let rslot = st.pipe.next_slot % active_slots;
        let fw_times = st.pipe.pool.as_deref().map_or(FwTimes::None, |rp| rp.pass_ticks(rslot));
        let (fence, stamp_val) = st.stamp_slot.push_full(stamp_prep, None, fw_times)?;
        let rollback = StampRollback::new(&self.fw, st.pipe.fs_event_id, &st.stamp_slot, stamp_val);
        let mut scs_guard = if want_scs {
            Some(self.vm.lock_classic_scs_render())
        } else {
            None
        };
        let scs_alloc = match scs_guard.as_mut() {
            Some(g) => Some(g.as_deref_mut().ok_or(ENODEV)?),
            None => None,
        };
        let scs_page = scs_alloc.as_deref().map(Vm::classic_scs_render_page);
        let (acq, reset_changed) = Vm::classic_render_acquire(
            st.pipe.pool.as_deref().ok_or(ENODEV)?, self.vm.id, rslot, prepared_rgen, mode_changed,
            pending_renders == 0, scs_alloc,
        );
        drop(scs_guard);
        st.pipe.scs_mode = want_scs;
        st.stamp_slot.set_ray(stamp_val, long, false);
        rollback.commit();
        attach_cmd_timestamps(&st.stamp_slot, stamp_val, cmd, has_replay, head, prepared_ts);
        if cmd.has_timestamps { self.vm.note_classic_render_ts(); }
        st.last_render_had_initbm = acq.init_buffer;
        if acq.init_buffer { st.stamp_slot.note_initbm(stamp_val, self.fw.classic_initbm_live()); }
        let initbm_live = self.fw.classic_initbm_in_flight();
        let geo = ClassicGeometry::new(
            &cmd.render, acq.heap_gva, self.num_clusters, self.spec.gpu_gen,
        );
        let cl_mode = self.spec.classic_vertex_clustering_mode(shim::classic_vertex_clustering());
        let mut cl = if cmd::classic_cluster_eligible(
            &cmd.render, &geo, is_g15_abi, self.num_clusters, cl_mode,
        ) && acq.ct_gva != 0
            && acq.ct_meta_gva != 0
        {
            cmd::ClassicClusterLayout::new_for(
                &geo, acq.ct_gva, acq.ct_meta_gva, self.num_clusters,
                u64::from(acq.pb_init_blocks) * crate::vm::PB_HEAP_BLOCK_BYTES as u64,
            )
            .filter(|c| c.ct_bytes <= acq.ct_bytes && c.meta_bytes <= acq.ct_meta_bytes)
        } else {
            None
        };
        if let Some(ref c) = cl {
            if let Some(rp) = st.pipe.pool.as_deref() {
                let _ = rp.prepare_ct_meta(rslot, c.meta_bytes);
            }
        }
        let pipe: &mut crate::fw::ClassicRenderPipe = &mut st.pipe;
        if reset_changed {
            pipe.slot_target = [None; CLASSIC_RENDER_SLOTS];
            pipe.tilemaps = ClassicTilemaps::new();
            pipe.render_template.invalidate_all();
        }
        let ct_wait = if acq.ct_gva != 0 {
            let (offset, owner) = pipe.tilemaps.reserve(
                rslot, pending_renders, cl.as_ref().map_or(0, |c| c.ct_bytes),
            );
            if let Some(layout) = cl.as_mut() {
                layout.ct += offset;
            }
            owner.and_then(|slot| pipe.slot_target[slot])
        } else {
            None
        };
        let rg = &pipe.rgraph;
        let rgc = &pipe.rgraph_cached;
        let rw = &pipe.rwork;
        let mark = RenderMark {
            seq: cmd.rseq, pair: 0, kick: stamp_val, stamp: u64::from(pipe.pair_id),
            initbm: acq.init_buffer,
        };
        let target_stamp = mark.classic_target();
        let is_first_r = !pipe.registered;
        let prev_submitted = pipe.submitted;
        let draw_uuid = self.fw.classic_next_draw_uuid();
        pipe.submitted = pipe.submitted.wrapping_add(1);
        pipe.next_slot = (rslot + 1) % active_slots;
        pipe.last_target = target_stamp;
        pipe.last_rgen = prepared_rgen;
        g.published_render(cmd, mark);
        let rw_off = rslot * CL_R_WORK_SLOT_STRIDE;
        let ta_work_off = rw_off;
        let ta_seq_off = rw_off + 0x2000;
        let ta_bar_off = rw_off + 0x3000;
        let fs_work_off = rw_off + 0x4000;
        let fs_seq_off = rw_off + 0x6000;
        let fs_bar_off = rw_off + 0x7000;
        let rbase = rg.gpu_va;
        let rcbase = rgc.gpu_va;
        let ta_qinfo_va = rcbase + CL_R_TA_QINFO_OFF as u64;
        let fs_qinfo_va = rcbase + CL_R_FS_QINFO_OFF as u64;
        let rrefs = ClassicRenderRefs {
            ta_notifier: rcbase + CL_R_TA_NOTIFIER_OFF as u64,
            fs_notifier: rcbase + CL_R_FS_NOTIFIER_OFF as u64,
            qinfo: [ta_qinfo_va, fs_qinfo_va],
            user_stamp: [
                rbase + CL_R_TA_USER_STAMP_OFF as u64, rbase + CL_R_FS_USER_STAMP_OFF as u64,
            ],
            fw_stamp: [rcbase + CL_R_TA_FW_STAMP_OFF as u64, rcbase + CL_R_FS_FW_STAMP_OFF as u64],
            uma_mgr: acq.uma_mgr_fw,
            uma_aux: acq.uma_aux_fw,
            uma_gpu: acq.uma_gpu,
            pb_mgr: acq.pb_mgr_fw,
            pb_init_blocks: acq.pb_init_blocks,
            parameter_id: acq.parameter_id,
            activity: [self.fw.classic_ta_activity_va(), self.fw.classic_fs_activity_va()],
            counter: [acq.uma_submitted, acq.uma_submitted - 1],
            uma_submitted: acq.uma_submitted,
            uuid: draw_uuid,
            usc_base: self.usc_exec_base,
            event: [pipe.ta_event_id, pipe.fs_event_id],
            binding_generation: self.vm.binding_generation(),
        };
        let prefs = ClassicPassRefs {
            ta_work: rw.gpu_va + ta_work_off as u64,
            ta_work_gva: pipe.rwork_gva + ta_work_off as u64,
            fs_work: rw.gpu_va + fs_work_off as u64,
            fs_work_gva: pipe.rwork_gva + fs_work_off as u64, ta_seq: rw.gpu_va + ta_seq_off as u64,
            fs_seq: rw.gpu_va + fs_seq_off as u64, scene: acq.scene_fw, tpc_gva: acq.tpc_gva,
            tpc_fw: acq.tpc_fw, tilemap_gva: acq.tilemap_gva, heap_gva: acq.heap_gva,
            scene_user_gva: acq.scene_user_gva, scene_list_gva: acq.scene_list_gva,
            scratch_fw: acq.scratch_fw, pre_gva: acq.pre_gva, aux_gva: acq.aux_gva,
        };
        // SAFETY: `acq.scene_cpu` is 16 KiB; `rw_off + 0x8000 <= CL_R_WORK_TOTAL_BYTES`.
        unsafe {
            let sc = core::slice::from_raw_parts_mut(acq.scene_cpu, 0x800);
            let ta_w = core::slice::from_raw_parts_mut(rw.cpu.add(ta_work_off), 0x940);
            let ta_s = core::slice::from_raw_parts_mut(rw.cpu.add(ta_seq_off), 0x300);
            let fs_w = core::slice::from_raw_parts_mut(rw.cpu.add(fs_work_off), 0xca0);
            let fs_s = core::slice::from_raw_parts_mut(rw.cpu.add(fs_seq_off), 0x380);
            let atts = cmd.attachments.ranges.get(..cmd.attachments.count).unwrap_or(&[]);
            let _ = pipe.render_template.encode(
                rslot, sc, ta_w, ta_s, fs_w, fs_s, is_g15_abi, self.spec.classic_fs_uma_ptc(),
                &rrefs, &prefs, &cmd.render, &geo, cl.as_ref(), self.vm.asid(), target_stamp,
                acq.init_buffer, &cmd.render_ray, atts,
                |off, len| rw.clean_range_nodsb(ta_work_off + off, len),
                |off, len| rw.clean_range_nodsb(ta_seq_off + off, len),
                |off, len| rw.clean_range_nodsb(fs_work_off + off, len),
                |off, len| rw.clean_range_nodsb(fs_seq_off + off, len),
            );
        }
        self.vm.mark_binding_published();
        let ta_head_before = pipe.ta_head;
        let mut ta_head = ta_head_before;
        let mut ta_bar_idx = 0usize;
        let fs_wait = if render_in_flight && prev_submitted > 0 {
            classic_ta_fs_wait(
                &g.render_log, cmd, mark, st.stamp_slot.retired_lockless(), initbm_live,
            )
        } else { None };
        let eff_fs_wait = match (fs_wait, self_render_target) {
            (Some(a), Some(b)) => Some(classic_stamp_max(a, b)),
            (a, b) => a.or(b),
        };
        if let Some(target) = eff_fs_wait {
            let bar_off = ta_bar_off + ta_bar_idx * 0x40;
            ta_bar_idx += 1;
            // SAFETY: `ta_bar_off + 0x100 <= CL_R_WORK_TOTAL_BYTES`; TA ring has 256 entries.
            unsafe {
                push_classic_barrier(
                    rw, bar_off, rgc, CL_R_TA_RING_OFF, &mut ta_head,
                    rrefs.fw_stamp[1], target, pipe.fs_event_id, target_stamp, initbm_live,
                );
            }
        }
        let mut ta_waited_kick = 0u64;
        if acq.init_buffer && (ta_comp_bar.is_some() || is_g15_abi) {
            let init_bar = if is_g15_abi {
                comp_pipe_info.map(|(va, target, ev)| (va, target, ev, u64::MAX))
            } else {
                ta_comp_bar
            };
            if let Some((va, target, ev, kick)) = init_bar {
                let bar_off = ta_bar_off + ta_bar_idx * 0x40;
                ta_bar_idx += 1;
                // SAFETY: `ta_bar_off + 0x100 <= CL_R_WORK_TOTAL_BYTES`; TA ring has 256 entries.
                unsafe {
                    push_classic_barrier(
                        rw, bar_off, rgc, CL_R_TA_RING_OFF, &mut ta_head,
                        va, target, ev, target_stamp, true,
                    );
                }
                ta_waited_kick = kick;
            }
        }
        // Emit cross-queue firmware barriers BEFORE InitBM so parameter-buffer teardown never
        // races an unretired producer on another queue.
        for slot in cross_pins.iter_mut() {
            let Some((pin, src, prod_fence)) = slot.take() else { continue; };
            let bar_off = ta_bar_off + ta_bar_idx * 0x40;
            ta_bar_idx += 1;
            let hold = classic_fs_compute_hold(pin.had_initbm(), acq.init_buffer || initbm_live);
            // SAFETY: `ta_bar_off + 0x100 <= CL_R_WORK_TOTAL_BYTES`; TA ring has 256 entries.
            unsafe {
                push_classic_barrier(
                    rw, bar_off, rgc, CL_R_TA_RING_OFF, &mut ta_head,
                    pin.barrier_stamp_va(true), src.ts as u32, pin.event_id(), target_stamp, hold,
                );
            }
            st.stamp_slot.set_producer(stamp_val, &prod_fence);
            st.stamp_slot.set_classic_pin(stamp_val, pin);
        }
        for prod in self_render_prods.iter_mut().filter_map(Option::take) {
            st.stamp_slot.set_producer(stamp_val, &prod);
        }
        let had_fw_wait = cross_count != 0
            || self_render_target.is_some()
            || (!fw_waits.is_taken(false, channel, prepared_rgen) && fw_waits.has_pending());
        if had_fw_wait {
            fw_waits.mark_classic_taken(false, channel);
        }
        if acq.init_buffer {
            // SAFETY: `CL_R_TA_RING_OFF` is a 256-entry ring inside `rgc`.
            unsafe {
                push_classic_ring(rgc, CL_R_TA_RING_OFF, &mut ta_head, acq.scene_fw + 0x300);
            }
        }
        // InitBM orders all prior TAs and a wait for an FS those up to its render.
        // Otherwise only scratch reuse introduces a TA dependency.
        if let Some(target) = classic_ct_wait(ct_wait, eff_fs_wait).filter(|_| !acq.init_buffer) {
            let bar_off = ta_bar_off + ta_bar_idx * 0x40;
            ta_bar_idx += 1;
            // SAFETY: `ta_bar_off + 0x100 <= CL_R_WORK_TOTAL_BYTES`; TA ring has 256 entries.
            unsafe {
                push_classic_barrier(
                    rw, bar_off, rgc, CL_R_TA_RING_OFF, &mut ta_head,
                    rrefs.fw_stamp[0], target, pipe.ta_event_id, target_stamp,
                    initbm_live,
                );
            }
        }
        if let Some((va, target, ev, kick)) = ta_comp_bar {
            if kick > ta_waited_kick {
                let bar_off = ta_bar_off + ta_bar_idx * 0x40;
                // SAFETY: `ta_bar_off + 0x100 <= CL_R_WORK_TOTAL_BYTES`; TA ring has 256 entries.
                unsafe {
                    push_classic_barrier(
                        rw, bar_off, rgc, CL_R_TA_RING_OFF, &mut ta_head,
                        va, target, ev, target_stamp, acq.init_buffer || initbm_live,
                    );
                }
                ta_waited_kick = kick;
            }
        }
        // SAFETY: `CL_R_TA_RING_OFF` lies in `rgc`; threshold & qstate lie inside `rg`.
        unsafe {
            push_classic_ring(rgc, CL_R_TA_RING_OFF, &mut ta_head, prefs.ta_work);
            pipe.ta_head = ta_head;
            core::ptr::write_volatile(
                rg.cpu.add(CL_R_THRESHOLD_OFF).cast::<u64>(), stamp_val.to_le(),
            );
            core::ptr::write_volatile(
                rg.cpu.add(CL_R_THRESHOLD_OFF + 8).cast::<u64>(), stamp_val.to_le(),
            );
            shim::dsb_sy();
            core::ptr::write_volatile(
                rg.cpu.add(CL_R_TA_QSTATE_OFF + 0x40).cast::<u32>(), ta_head.to_le(),
            );
        }
        let fs_head_before = pipe.fs_head;
        let mut fs_head = fs_head_before;
        if let Some((va, target, ev, kick)) = frag_comp_bar {
            if kick > ta_waited_kick {
                // SAFETY: `fs_bar_off + 0x40 <= CL_R_WORK_TOTAL_BYTES`; FS ring has 256 entries.
                unsafe {
                    push_classic_barrier(
                        rw, fs_bar_off, rgc, CL_R_FS_RING_OFF, &mut fs_head,
                        va, target, ev, target_stamp, acq.init_buffer || initbm_live,
                    );
                }
            }
        }
        let fs_prior_bar = if render_in_flight && prev_submitted > 0 {
            classic_fs_prior_wait(
                &g.render_log, cmd, mark, eff_fs_wait, st.stamp_slot.retired_lockless(),
                initbm_live,
            )
        } else { None };
        if let Some(target) = fs_prior_bar {
            // SAFETY: `fs_bar_off + 0x80 <= CL_R_WORK_TOTAL_BYTES`; FS ring has 256 entries.
            unsafe {
                push_classic_barrier(
                    rw, fs_bar_off + 0x40, rgc, CL_R_FS_RING_OFF, &mut fs_head,
                    rrefs.fw_stamp[1], target, pipe.fs_event_id, target_stamp,
                    acq.init_buffer || initbm_live,
                );
            }
        }
        // SAFETY: `CL_R_FS_RING_OFF` lies in `rgc`; `CL_R_FS_QSTATE_OFF` lies in `rg`.
        unsafe {
            push_classic_ring(rgc, CL_R_FS_RING_OFF, &mut fs_head, acq.scene_fw + 0x340);
            push_classic_ring(rgc, CL_R_FS_RING_OFF, &mut fs_head, prefs.fs_work);
            pipe.fs_head = fs_head;
            shim::dsb_sy();
            core::ptr::write_volatile(
                rg.cpu.add(CL_R_FS_QSTATE_OFF + 0x40).cast::<u32>(), fs_head.to_le(),
            );
        }
        let ta_entries = ta_head.wrapping_sub(ta_head_before) & 0xff;
        let fs_entries = fs_head.wrapping_sub(fs_head_before) & 0xff;
        // Coalesce consecutive same-pipe Classic render passes (including across `KICK_BATCH`
        // chunks up to `CLASSIC_RENDER_COALESCE_MAX_CMDS`) into one FS + TA SubmitRecord, while
        // enqueueing single kicks and batch tails inside `rp_guard` so concurrent queues sharing
        // one VM render pipe never emit TX heads out of order.
        let next_cmd = cmds.get(ci + 1);
        let mid_wave_more =
            !drained && next_cmd.is_none() && !is_first_r && !acq.init_buffer && !cmd.has_timestamps;
        let defer_doorbell = mid_wave_more
            || may_defer_classic_doorbell(render_in_flight, false, is_first_r, next_cmd, drained);
        let coalesce_tx = defer_doorbell && (next_cmd.is_some() || mid_wave_more);
        let rec = ClassicRenderSubmit {
            fs_qinfo_va,
            ta_qinfo_va,
            fs_head: fs_head as u16,
            ta_head: ta_head as u16,
            fs_event_id: pipe.fs_event_id as u8,
            ta_event_id: pipe.ta_event_id as u8,
            new_queue: is_first_r,
            ta_entries,
            fs_entries,
            pair_id: pipe.pair_id,
            seq: pipe.submitted,
        };
        let ioctl_coalesce = !coalesce_tx
            && next_cmd.is_none()
            && !db.is_pending()
            && crate::fw::classic_ioctl_coalesce_eligible(
                pending_renders, is_first_r, acq.init_buffer, false,
                ct_wait.is_some()
                    || ta_comp_bar.is_some()
                    || frag_comp_bar.is_some()
                    || fs_prior_bar.is_some(),
                had_fw_wait, drained,
                self.fw.classic_waiter_count(),
            );
        if let (Some(mut fs_room), Some(mut ta_room)) = (room.take(), room2.take()) {
            if ioctl_coalesce {
                match self.fw.enqueue_classic_render_coalesce(
                    &mut fs_room, &mut ta_room,
                    rec.fs_qinfo_va, rec.fs_head, rec.fs_event_id,
                    rec.ta_qinfo_va, rec.ta_head, rec.ta_event_id,
                    rec.pair_id, rec.seq, rec.ta_entries, rec.fs_entries,
                ) {
                    Ok(crate::fw::ClassicTxCoalesceOutcome::Deferred) => {}
                    Ok(crate::fw::ClassicTxCoalesceOutcome::EnqueuedPair(fs_ch, ta_ch)) => {
                        db.publish_classic(fs_ch, false);
                        db.publish_classic(ta_ch, false);
                    }
                    Ok(crate::fw::ClassicTxCoalesceOutcome::Enqueued(ch)) => {
                        db.publish_classic(ch, false);
                    }
                    Err(e) => self.fw.published_or_lost(Err(e), "render doorbell refused"),
                }
            } else {
                db.publish_classic_render(
                    rec, fs_room, ta_room, coalesce_tx, defer_doorbell, acq.init_buffer,
                );
            }
        }
        pipe.slot_target[rslot] = Some(target_stamp);
        pipe.slot_ta_head[rslot] = ta_head;
        pipe.slot_fs_head[rslot] = fs_head;
        pipe.registered = true;
        // Store had_initbm and rgen before vm_id (Release) so consumers loading vm_id (Acquire)
        // observe consistent producer metadata.
        pipe.pin.had_initbm.store(
            acq.init_buffer || st.stamp_slot.has_initbm_pending(),
            Ordering::Release,
        );
        pipe.pin.rgen.store(prepared_rgen, Ordering::Relaxed);
        pipe.pin.vm_id.store(self.vm.id, Ordering::Release);
        let export_fs_event = pipe.fs_event_id;
        let export_host_ts = st.stamp_slot.host_timestamps_pending();
        if let Some(page) = scs_page.as_ref() {
            *manager_freed = pipe.scs_bound.bind(page, &fence);
        }
        if !self.fw.is_healthy() { st.stamp_slot.abort_all(EIO); }
        drop(rp_guard);
        if let Some(guard) = classic_guard {
            guard.finish_render(fence.clone(), acq.init_buffer);
        }
        if self.spec.firmware_render_cross_waits() && fw_waits.has_host_ts() {
            g.foreign_ts_writers.record(fw_waits);
        }
        if self.spec.firmware_render_cross_waits() && self.fw.reset_generation() == prepared_rgen {
            fence::export_source(
                &fence,
                FwSource {
                    qid: export_fs_event,
                    ts: u64::from(target_stamp),
                    render: true,
                    vm: self.vm.id,
                    gen: prepared_rgen,
                    has_host_ts: export_host_ts,
                },
            );
        }
        if cmd.has_timestamps { g.pending_render_ts = true; }
        g.last_was_compute = false;
        Ok(ClassicRenderOutcome::Submitted(fence))
    }
}
