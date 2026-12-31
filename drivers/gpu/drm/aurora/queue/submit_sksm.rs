// SPDX-License-Identifier: GPL-2.0-only

//! Direct SKSM compute and render submission and render-pair selection.

use super::*;

#[inline(always)]
#[allow(clippy::too_many_arguments)]
fn commit_cmd_submit_meta(
    slot: &StampSlot, stamp_val: u64, src: Option<fence::EngineKick>, kick: u64,
    long: bool, traversal: bool, ticks: *const u64,
    cmd: &DecodedCmd, has_replay: bool, head: &mut Option<KBox<Deferred>>,
    prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>,
) {
    let ts = if has_replay {
        head.as_deref_mut()
            .and_then(|h| {
                let next = h.next;
                h.replay.get_mut(next)
            })
            .and_then(|r| r.parked.timestamps.take())
    } else if cmd.has_timestamps {
        let src = match head.as_mut() { Some(h) => &mut h.ts_writes, None => prepared_ts };
        src.iter().position(|(c, _)| *c == cmd.end_cons).map(|i| src.swap_remove(i).1)
    } else {
        None
    };
    let unattached = slot.set_submit_meta(stamp_val, src, kick, long, traversal, ticks, ts);
    if let Some(unattached) = unattached {
        if has_replay {
            if let Some(r) = head.as_deref_mut().and_then(|h| {
                let next = h.next;
                h.replay.get_mut(next)
            }) {
                r.parked.timestamps = Some(unattached);
            }
        } else if cmd.has_timestamps {
            let src = match head.as_mut() { Some(h) => &mut h.ts_writes, None => prepared_ts };
            let _ = src.push_within_capacity((cmd.end_cons, unattached));
        }
    }
}

pub(super) const fn sksm_render_ta_notify(
    is_m5: bool, render_pairs: usize, ordinal: u64, in_flight: usize, batch_renders: u16,
    backlog: usize,
) -> bool {
    if is_m5 {
        true
    } else {
        cmd::ta_notify_for_depth(
            ordinal, in_flight, batch_renders, backlog, render_depth(false, render_pairs),
        )
    }
}

impl Queue {
    #[inline(always)]
    pub(super) fn encode_render_configs(
        &self, sr: &SksmRenderGraph, cfg: &mut [u8], install: bool, identity_update: bool,
        seeds: Option<[u64; 2]>,
    ) {
        let hal400 = self.spec.is_hal400();
        let fragment = if sr.is_m5 && !self.spec.is_j813_forms() { sr.pb_slot } else { sr.fs_qid };
        let encode = |dst: &mut [u8], dm, kick, ring, qid, seed| {
            let ta = dm == 0;
            let pb_va = if ta { sr.pb_graph.gpu_va } else { 0 };
            let pb_tok = if ta { sr.pb_token } else { u64::MAX };
            let pb_slot = if ta { sr.pb_slot } else { u32::MAX };
            let frag = if ta { fragment } else { u32::MAX };
            cmd::encode_sksm_queue_config_for(
                dst, kick, ring, qid, install, self.policy.prio, dm, self.policy.policy,
                self.vm.asid(), sr.fl_ctrl.gpu_va, sr.fl_gen, sr.fl_slot,
                sr.ctx.scheduler_va(), sr.ctx.qos_id(), identity_update, sr.owner_pid,
                pb_va, pb_tok, pb_slot, frag, seed, hal400 || identity_update, hal400,
            );
        };
        encode(
            &mut cfg[..0xc0], 0, sr.ta_kick_gva, sr.ta_kick_ring.gpu_va, sr.ta_qid,
            seeds.map(|s| s[0]),
        );
        encode(
            &mut cfg[0x100..], 1, sr.fs_kick_gva, sr.fs_kick_ring.gpu_va, sr.fs_qid,
            seeds.map(|s| s[1]),
        );
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn submit_sksm_compute<'a>(
        &self, g: &mut QueueInner, db: &mut KickDoorbells<'_>, head: &mut Option<KBox<Deferred>>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, fw_waits: &mut FwWaits, cmd: &DecodedCmd,
        cmds: &[DecodedCmd], ci: usize, stamp_prep: &mut StampPrep, room: &mut Option<RingRoom<'_>>,
        comp_slot: &Arc<StampSlot>, comp_ch: usize, comp_qid: u32, wn: Option<WnClaim<'a>>,
        wn_share: Option<WnShare<'a>>, compute_wn: &mut [SharedWn<'a>; COMPUTE_CHANNELS_MAX],
        prep_rgen: u64, drained: bool, long: bool, has_replay: bool,
    ) -> Result<Fence> {
        let fw_times = g.comp_graph(comp_ch).map_or(FwTimes::None, |sc| {
            if sc.is_m5 { FwTimes::M5Compute([0; 2]) } else { FwTimes::G17pCompute([0; 2]) }
        });
        let mut chan_deps = [(0u32, 0u64, 0u64); COMPUTE_CHANNELS_MAX];
        let mut chan_deps_len = 0;
        let back = cmd.compute.prior_compute;
        if back != 0 {
            for (i, sib) in g.sksm_siblings.iter().enumerate() {
                if sib.slot.in_flight() == 0 { continue; }
                let ch = i + 1;
                let through = g.comp_log.compute_prior(cmd.cseq, back, ch);
                if let CompThrough::At(m) = through {
                    if m.stamp <= sib.slot.retired_lockless() { continue; }
                }
                if let Some((q, ts)) = comp_kick_through(g.last_comp_kick[ch], through) {
                    chan_deps[chan_deps_len] = (q, ts, DEP_COMPLETION);
                    chan_deps_len += 1;
                }
            }
        }
        let (fence, stamp_val, prev_in_flight) =
            comp_slot.push_full_with_depth(stamp_prep, None, fw_times)?;
        let parent_retired = prev_in_flight == 0;
        let rollback = StampRollback::new(&self.fw, comp_qid, comp_slot, stamp_val);
        let mut comp_prior_render = [None; RENDER_PAIRS_MAX];
        let mut through = [Through::Nothing; RENDER_PAIRS_MAX];
        if let Some(target) = ring::render_target(cmd) {
            let retired_pairs = self.render_retired(g);
            for (pair, (dep, at)) in comp_prior_render.iter_mut()
                .zip(through.iter_mut()).enumerate() {
                if self.render_busy(g, pair) {
                    let found = g.render_log.through(target, pair);
                    if let Through::At(m) = found {
                        if m.stamp <= retired_pairs[pair] { continue; }
                    }
                    *at = found;
                    *dep = fs_kick_through(g.last_fs_kick[pair], *at)
                        .map(|(fqid, fts)| (fqid, fts, DEP_COMPLETION));
                }
            }
        }
        let producer = comp_prior_render.first().copied().flatten()
            .filter(|_| !self.spec.is_m5_family()).and_then(|_| match through.first() {
                Some(Through::At(m)) => { self.render_stamp_slot.pending_fence(m.stamp) }
                _ => self.render_stamp_slot.latest_pending(),
            });
        let sibling_producer = if !self.spec.is_m5_family() && comp_prior_render[1].is_some() {
            g.render_sibling.as_ref().and_then(|sib| match through[1] {
                Through::Nothing => None,
                Through::At(m) => sib.slot.pending_fence(m.stamp),
                Through::Newest => sib.slot.latest_pending(),
            })
        } else { None };
        let shared_comp_seq = g.comp_seq;
        let sc: &mut SksmComputeGraph = g.comp_graph(comp_ch)?;
        let wn_turn = match (wn, wn_share) {
            (Some(claim), _) => WnTurn::Own(claim),
            (None, Some(share)) => WnTurn::Shared(share),
            (None, None) => return Err(ENODEV),
        };
        let sk_room = room.as_mut().ok_or(ENODEV)?;
        let is_m5 = sc.is_m5;
        let SksmPolicy { prio, policy, qos_class, qos_share } = self.policy;
        let qos_slot = sc.ctx.qos_id();
        let scheduler_va = sc.ctx.scheduler_va();
        let is_first = sc.submitted == 0;
        let kick_count = compute_kick_count(is_m5, shared_comp_seq, sc.submitted);
        let dslot = (sc.submitted as usize) % sc.desc_slots;
        let rslot = (sc.submitted as usize) % SKSM_COMP_REC_SLOTS;
        rollback.commit();
        let (wn_held, wn_kicks) = wn_turn.commit(
            comp_slot, stamp_val, sc.ctx.cpu(), sc.ctx.va(), prep_rgen, cmd.has_timestamps,
            COMPUTE_WN_KICKS,
        );
        let (wn_word, wn_idx) = (wn_held.word, wn_held.idx);
        compute_wn[comp_ch].open = Some(wn_held);
        let needs_reconfig = sc.needs_reconfig;
        let cfg_update = !is_m5 && (is_first || needs_reconfig);
        let emit_cfg = cfg_update || (!is_m5 && sc.needs_steady_cfg);
        sc.needs_reconfig = false;
        sc.needs_steady_cfg = cfg_update;
        let (prev_ts, kick_ts) = self.fw.qid_next_ts(comp_qid);
        let (ticks_cpu, ts_va) = sc.ticks(rslot);
        let parent_ts = sc.kick_parent.take(prev_ts);
        let mut comp_deps = [(0u32, 0u64, 0u64);
            RENDER_PAIRS_MAX + COMPUTE_CHANNELS_MAX + FW_WAITS];
        let mut comp_deps_len = 0;
        for dep in comp_prior_render.iter().flatten() {
            comp_deps[comp_deps_len] = *dep;
            comp_deps_len += 1;
        }
        comp_deps[comp_deps_len..comp_deps_len + chan_deps_len]
            .copy_from_slice(&chan_deps[..chan_deps_len]);
        comp_deps_len += chan_deps_len;
        let own_qid = (!is_m5).then_some(comp_qid);
        let fw_taken = fw_waits.take_for_qid(
            true, comp_ch, own_qid, &mut comp_deps[comp_deps_len..],
        );
        comp_deps_len += fw_taken;
        let src = is_m5.then(|| {
            let parent = if parent_retired { 0 } else { parent_ts };
            self.usage.wait_for(comp_qid, kick_ts, parent, &comp_deps[..comp_deps_len])
        });
        commit_cmd_submit_meta(
            comp_slot, stamp_val, src, kick_ts, long, !is_m5 && cmd.compute_ray.gen1.enabled(),
            if !is_m5 { ticks_cpu.cast_const().cast() } else { core::ptr::null() },
            cmd, has_replay, head, prepared_ts,
        );
        let parent_pipelined = parent_ts == 0 || parent_retired;
        sc.submitted = sc.submitted.wrapping_add(1);
        sc.pool_used = true;
        if let Some(p) = sc.grown_pool.as_mut() { p.fl_gen = sc.fl_gen; }
        let pub_now = shim::coarse_now_ns();
        sc.comp_last_pub_ns = pub_now;
        self.arm_tvb_idle_work(TVB_SHRINK_IDLE_MS);
        let wn_off = 0x4000 + wn_idx * 0x100;
        let work_node_va = sc.ctx.va() + wn_off as u64;
        let desc_off = dslot * SKSM_COMP_DESC_STRIDE;
        let desc_fw_va = sc.descriptors.gpu_va + desc_off as u64;
        let desc_low_va = sc.desc_gva + desc_off as u64;
        let rec_off = rslot * SKSM_COMP_REC_STRIDE;
        let (cfg_cpu, cfg_va) = sc.cfg_record(rslot);
        let pred_va = sc.records.gpu_va + (rec_off + SKSM_COMP_PRED_OFF) as u64;
        let ann_va = sc.records.gpu_va + (rec_off + SKSM_COMP_ANN_OFF) as u64;
        let target_stamp = (stamp_val as u32).wrapping_mul(0x100);
        sc.last_target_stamp = Some(target_stamp);
        let support_va = sc.support.gpu_va;
        // SAFETY: `ctx` is 48 KiB WC, `wn_idx < 63`, and `fl_state + 0` is coherent.
        unsafe {
            publish_sksm_work_node_wc(
                sc.ctx.cpu(), sc.ctx.va(), wn_idx, wn_word, COMPUTE_WN_KICKS, wn_kicks,
            );
            let fp = sc.fl_state.cpu.cast::<u64>();
            let fv = u64::from_le(core::ptr::read_volatile(fp)).wrapping_add(1);
            core::ptr::write_volatile(fp, fv.to_le());
        }
        let j813 = is_m5 && self.spec.is_j813_forms();
        let matrix_ops = is_m5 && (cmd.compute.compute_flags
                & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_USES_MATRIX) != 0;
        let board = is_m5.then(crate::chip::m5_board);
        let cargs = SksmComputeArgs {
            desc_low_va,
            preempt_gva: sc.preempt_gva,
            operand_gva: sc.operand_gva,
            usage_gva: sc.usage_gva,
            usage_fw_va: sc.usage.gpu_va,
            cdm_base_va: cmd.compute.cdm_ctrl_stream_base,
            cdm_end_va: cmd.compute.cdm_ctrl_stream_end - 4,
            sampler_heap_va: cmd.compute.sampler_heap,
            sampler_count: cmd.compute.sampler_count,
            usc_exec_base: self.usc_exec_base,
            work_state_va: work_node_va,
            work_state_word: wn_word,
            free_list_slot: sc.fl_slot,
            free_list_control_va: sc.fl_ctrl.gpu_va,
            stamp_va: support_va + SKSM_SUPPORT_STAMP_OFF as u64,
            aux_stamp_va: support_va + (SKSM_SUPPORT_STAMP_OFF + 8) as u64,
            status_va: [support_va + 0x310, support_va + 0x318],
            ts_start_va: ts_va,
            ts_end_va: ts_va + 8,
            qid: comp_qid,
            channel_index: comp_ch as u32,
            context_id: self.vm.asid(),
            context_generation: self.vm.asid_generation(),
            kick_ts,
            kick_count,
            parent_pipelined,
            stamp_val: target_stamp,
            num_clusters: self.num_clusters,
            matrix_ops,
            resource_control: if cmd.has_resources {
                cmd.compute_plan.resource_control()
            } else if j813 {
                resources::J813_DEFAULT_RESOURCE_CONTROL
            } else {
                resources::DEFAULT_RESOURCE_CONTROL
            },
            resource_policy: if cmd.has_resources {
                cmd.compute_plan.resource_policy()
            } else if board.is_some_and(|b| b.g17p_regs) {
                resources::G17P_DEFAULT_RESOURCE_POLICY
            } else {
                resources::DEFAULT_RESOURCE_POLICY
            },
            g18_resource_word: if sc.is_hal400 && cmd.has_resources {
                cmd.compute_plan.resource_control()
            } else {
                0
            },
            g18_sma_units: if sc.is_hal400 && cmd.has_resources {
                u64::from(cmd.compute_plan.g18.sma_units)
            } else {
                0
            },
            g17d: is_m5 && crate::chip::m5_board().g17d_forms,
            j813,
            g17p_regs: board.is_some_and(|b| b.g17p_regs),
            ray: cmd.compute_ray,
        };
        let is_v26b123 = sc.is_v26b123;
        let is_hal400 = sc.is_hal400;
        // SAFETY: `desc_off + 0x1020 <= descriptors.size` (`SKSM_COMP_DESC_STRIDE = 0x4000`).
        let (mcache_count, g18_ckpt) = unsafe {
            let dst = core::slice::from_raw_parts_mut(
                sc.descriptors.cpu.add(desc_off),
                if is_hal400 { hal400::COMPUTE_CMD_BYTES } else { 0x1000 },
            );
            if is_m5 {
                let ckpt = cmd::encode_sksm_compute_m5_for(
                    dst, &cargs, is_hal400, self.fw.g18_cores_per_cluster(),
                );
                (None, is_hal400.then_some(ckpt))
            } else if is_v26b123 {
                cmd::encode_sksm_compute_v25f84(dst, &cargs);
                (None, None)
            } else {
                cmd::encode_sksm_compute_g17p(dst, &cargs);
                let mc = if cmd.attachments.count != 0 {
                    cmd::write_sksm_compute_mcache_g17p(
                        dst, self.vm.asid(), &cmd.attachments.ranges[..cmd.attachments.count],
                    )
                } else { None };
                (mc, None)
            }
        };
        let ke_off = kick_entry_off(kick_ts);
        let j813 = is_m5 && crate::chip::m5_board().j813_forms;
        let g17p_regs = is_m5 && crate::chip::m5_board().g17p_regs;
        // SAFETY: `ke_off + 0x200 <= 0x20000`.
        unsafe {
            let ke = core::slice::from_raw_parts_mut(sc.kick_ring.cpu.add(ke_off), 0x200);
            let deps = &comp_deps[..comp_deps_len];
            let queue_va = sc.graph.gpu_va;
            let asid = self.vm.asid();
            let scs = cmd.compute_ray.scratch();
            if let Some(ckpt) = g18_ckpt {
                cmd::encode_sksm_kick_entry_g18(
                    ke, comp_qid, prio, kick_ts, parent_ts, deps, desc_fw_va, desc_low_va, queue_va,
                    qos_slot, asid, matrix_ops, scs, ckpt,
                );
            } else if is_v26b123 {
                cmd::encode_sksm_kick_entry_v25f84(
                    ke, comp_qid, prio, kick_ts, parent_ts, deps, desc_fw_va, desc_low_va, queue_va,
                    qos_slot, asid, scs,
                );
            } else {
                cmd::encode_sksm_kick_entry_for(
                    ke, comp_qid, prio, kick_ts, parent_ts, parent_pipelined, deps, desc_fw_va,
                    desc_low_va, queue_va, qos_slot, asid, is_m5,
                    is_m5 && crate::chip::m5_board().g17d_forms, j813, g17p_regs, matrix_ops, scs,
                );
            }
            if let Some(count) = mcache_count {
                cmd::set_sksm_kick_entry_mcache(
                    ke, desc_low_va + cmd::G17P_MCACHE_OFFSET as u64, count,
                );
            }
        }
        // SAFETY: `rec_off + 0x840 <= records.size`; `ticks_cpu` has 0x10
        // bytes; `cfg_cpu` has `SKSM_QUEUE_CONFIG_BYTES` (`cfg_record`).
        unsafe {
            let rbase = sc.records.cpu.add(rec_off);
            core::ptr::write_bytes(ticks_cpu, 0, 0x10);
            if is_m5 || emit_cfg {
                let cfg = core::slice::from_raw_parts_mut(cfg_cpu, SKSM_QUEUE_CONFIG_BYTES);
                let install = if is_hal400 { is_first } else { (!is_m5 || j813) && is_first };
                let id_upd = sksm_compute_cfg_identity_update(
                    is_m5, is_hal400, is_first, needs_reconfig,
                );
                let ctx_upd = is_hal400 || is_m5 || cfg_update;
                cmd::encode_sksm_queue_config_for(
                    cfg, sc.kick_gva, sc.kick_ring.gpu_va, comp_qid, install, prio, 2, policy,
                    self.vm.asid(), sc.fl_ctrl.gpu_va, sc.fl_gen, sc.fl_slot, scheduler_va,
                    qos_slot, id_upd, sc.owner_pid, 0, u64::MAX, u32::MAX, u32::MAX,
                    (is_m5 && is_first).then_some(prev_ts), ctx_upd, is_hal400,
                );
            }
            let ann = core::slice::from_raw_parts_mut(rbase.add(0x800), 0x40);
            if is_m5 && !j813 {
                cmd::encode_sksm_kick_predecessor(ann, comp_qid, kick_ts);
            } else {
                cmd::encode_sksm_kick_announce(ann, comp_qid, prio, 2, kick_ts);
                if !is_m5 && is_first {
                    let pred = core::slice::from_raw_parts_mut(rbase.add(0x400), 0x40);
                    cmd::encode_sksm_kick_predecessor(pred, comp_qid, parent_ts);
                }
            }
        }
        if !is_m5 {
            if is_first { self.fw.activate_sksm_compute(); }
            if let Some(ref ch) = sc.context_high {
                // SAFETY: `ch.cpu` is 128 KiB coherent DMA memory.
                unsafe {
                    if is_first {
                        let ci = core::slice::from_raw_parts_mut(ch.cpu.add(0x200), 0x200);
                        cmd::encode_sksm_queue_context_item(
                            ci, desc_fw_va, sc.graph.gpu_va, comp_qid,
                        );
                        ch.clean_range(0x200, 0x200);
                    } else {
                        core::ptr::write_volatile(
                            ch.cpu.add(0x210).cast::<u64>(), desc_fw_va.to_le(),
                        );
                        ch.clean_range(0x200, 64);
                    }
                }
            }
        }
        self.fw.sksm_qos_publish(
            comp_slot, stamp_val, &[QosOwner { qid: comp_qid as u8, qos: qos_slot as u8, dm: 2 }],
            scheduler_va, qos_class, qos_share,
        );
        let cur_sleep_epoch = self.fw.sleep_epoch();
        let sleep_reconfig = sc.registered_sleep_epoch != cur_sleep_epoch;
        if sleep_reconfig {
            sc.registered = None;
            sc.registered_sleep_epoch = cur_sleep_epoch;
        }
        if j813 {
            /* J813 common26 reads [config, descriptor, KickAnnounce] on the item ring. */
            sc.append_item(cfg_va);
            sc.append_item(desc_fw_va);
        } else {
            if !is_m5 {
                if is_v26b123 && sc.registered != Some(prio) {
                    db.flush();
                    self.register_mailbox(
                        comp_qid, sc.kick_gva, 2, prio, "compute KSM mailbox register refused",
                    );
                    sc.registered = Some(prio);
                }
                sc.append_item(desc_fw_va);
            }
            if is_m5 || emit_cfg { sc.append_item(cfg_va); }
        }
        sc.append_item(ann_va);
        if !is_m5 && is_first { sc.append_item(pred_va); }
        sc.publish_item_prod();
        sc.rec_item_end[rslot] = Some(sc.item_prod);
        sc.desc_item_end[dslot] = Some(sc.item_prod);
        let m5_host = is_m5 && !j813;
        let next = cmds.get(ci + 1);
        let defer = if !m5_host {
            let (work_first, next_started) = sksm_work_ring_activation(sc.started, prio, false);
            self.fw.submit_sksm_work_slot(
                sk_room, sc.graph.gpu_va, comp_qid, sc.item_prod as u16, work_first,
            );
            sc.started = next_started;
            if !is_m5 && sc.grown_pool.is_some() { sc.grown_pool_last_pub_ns = pub_now; }
            may_defer_doorbell(true, !parent_retired, next, false)
        } else {
            let (work_first, next_started) = sksm_work_ring_activation(sc.started, prio, true);
            let configure = m5_compute_ksm_configure(
                is_first, sleep_reconfig, work_first, sc.registered, prio,
            );
            self.fw.published_or_lost(
                self.fw.submit_sksm_m5_compute_and_work(
                    sk_room, sc.graph.gpu_va, comp_qid, sc.item_prod as u16, work_first,
                    sc.kick_gva, prio, configure, true,
                ),
                "M5 compute host port refused",
            );
            sc.started = next_started;
            sc.registered = Some(prio);
            self.fw.note_m5_submission_history(1);
            may_defer_doorbell(is_m5, !parent_retired, next, drained)
        };
        db.publish(DoorbellKey { compute: true, dm: 2, prio }, defer);
        g.last_comp_kick[comp_ch] = Some((comp_qid, kick_ts));
        g.published_compute(
            cmd, ComputeMark { seq: cmd.cseq, kick: kick_ts, stamp: stamp_val, ch: comp_ch as u8 },
        );
        let comp_has_host_ts = if !is_m5 {
            let p0 = if let Some(p) = producer {
                self.render_stamp_slot.note_firmware_consumer(&p);
                Some(p)
            } else {
                fw_waits.first_foreign_fence(Some(comp_qid))
            };
            if let Some(p) = sibling_producer.as_ref() {
                if let Some(sib) = &g.render_sibling {
                    sib.slot.note_firmware_consumer(p);
                }
            }
            let own = fw_waits.own_fence(comp_qid);
            let has_host_ts = comp_slot.finish_producers_and_ts_pending(
                stamp_val,
                &[p0.as_ref(), sibling_producer.as_ref(), own.as_ref()],
                own.as_ref(),
            );
            let mut retained_producers: [Option<Fence>; 2] = [p0, None];
            for p in [sibling_producer, own].into_iter().flatten() {
                if !retained_producers.iter().flatten().any(|s| s.raw() == p.raw()) {
                    if let Some(dst) = retained_producers.iter_mut().find(|slot| slot.is_none()) {
                        *dst = Some(p);
                    }
                }
            }
            g.retain(RETAINED_COMPUTE, stamp_val, cmd, retained_producers);
            Some(has_host_ts)
        } else {
            None
        };
        g.comp_seq += 1;
        g.comp_order[comp_ch] = g.comp_seq;
        if self.spec.firmware_cross_waits() && fw_waits.has_host_ts() {
            g.foreign_ts_writers.record(fw_waits);
        }
        let visible = cmd.compute.compute_flags
        & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION != 0;
        let visible_ok = !self.spec.compute_visible_completion() || visible;
        g.comp_visibility[comp_ch].publish(stamp_val, visible_ok);
        if self.spec.firmware_cross_waits() && visible_ok {
            fence::export_source(
                &fence,
                FwSource {
                    qid: comp_qid, ts: kick_ts, render: false, vm: self.vm.id, gen: prep_rgen,
                    has_host_ts: comp_has_host_ts
                        .unwrap_or_else(|| comp_slot.host_timestamps_pending()),
                },
            );
        }
        if cmd.has_timestamps { g.pending_comp_ts = true; }
        g.last_was_compute = true;
        Ok(fence)
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn submit_sksm_render<'a>(
        &self, g: &mut QueueInner, db: &mut KickDoorbells<'_>, head: &mut Option<KBox<Deferred>>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, fw_waits: &mut FwWaits,
        cmd: &DecodedCmd, cmds: &[DecodedCmd], ci: usize,
        stamp_prep: &mut StampPrep, room: &mut Option<RingRoom<'_>>,
        room2: &mut Option<RingRoom<'_>>, rend_slot: &Arc<StampSlot>, rend_pair: usize,
        rend_held: usize, wn: Option<WnClaim<'a>>, wn_share: Option<WnShare<'a>>,
        render_wn: &mut [SharedWn<'a>; RENDER_PAIRS_MAX],
        render_power: &mut Option<crate::fw::RenderPowerHold<'_>>,
        render_layout: Option<SksmTargetLayout>, mesh_storage: u64, prep_rgen: u64, drained: bool,
        long: bool, has_replay: bool,
    ) -> Result<Fence> {
        let (fs_qid, fw_times) = g.render_graph(rend_pair).map_or((u32::MAX, FwTimes::None), |sr| {
            let rslot = (sr.submitted as usize) % SKSM_RENDER_REC_SLOTS;
            let at = rslot * SKSM_RENDER_REC_STRIDE + SKSM_REC_TS_OFF;
            // SAFETY: `at + 0x20 <= records.size`.
            let p = unsafe { sr.records.cpu.add(at) }.cast::<u64>();
            (sr.fs_qid, if sr.is_m5 { FwTimes::M5Render(p) } else { FwTimes::G17pRender(p) })
        });
        let batch_renders = cmds.iter().filter(|c| {
                c.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16
            }).count().min(u16::MAX as usize) as u16;
        let render_backlog = g.backlog[LANE_RENDER].len();
        let (fence, stamp_val, rend_in_flight) =
            rend_slot.push_full_with_depth(stamp_prep, None, fw_times)?;
        let rend_busy = rend_in_flight > 0;
        let rollback = StampRollback::new(&self.fw, fs_qid, rend_slot, stamp_val);
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn collect_sksm_render_comp_deps(
            q: &Queue, g: &QueueInner, cmd: &DecodedCmd, is_m5_pre: bool, other_busy: bool,
            ta_comp_deps: &mut [(u32, u64, u64); COMPUTE_CHANNELS_MAX],
            fs_comp_deps: &mut [(u32, u64, u64); COMPUTE_CHANNELS_MAX],
        ) -> (Option<Fence>, usize, usize) {
            let mut prior_comp_kicks = [None; COMPUTE_CHANNELS_MAX];
            if q.stamp_slot.in_flight() > 0 { prior_comp_kicks[0] = g.last_comp_kick[0]; }
            for (ch, sib) in g.sksm_siblings.iter().enumerate() {
                if sib.slot.in_flight() > 0 { prior_comp_kicks[ch + 1] = g.last_comp_kick[ch + 1]; }
            }
            let (ta_comp_target, frag_comp_target) = ring::render_compute_targets(cmd);
            let producer = (!is_m5_pre).then(|| ta_comp_target.max(frag_comp_target))
                .flatten().filter(|_| prior_comp_kicks[0].is_some())
                .and_then(|t| match g.comp_log.through(t, 0) {
                    CompThrough::Nothing => None,
                    CompThrough::At(m) => q.stamp_slot.pending_fence(m.stamp),
                    CompThrough::Newest => q.stamp_slot.latest_pending(),
                });
            let ta_comp_target = if sksm_ta_waits_all_queue_compute(q.spec) {
                Some(u64::MAX)
            } else {
                ta_comp_target
            };
            let comp_dep_class = render_wait_on_compute_class(is_m5_pre);
            let (ta_comp_n, fs_comp_n) = resolve_render_compute_deps(
                &g.comp_log, &prior_comp_kicks, ta_comp_target, frag_comp_target,
                promote_frag_compute_to_ta(is_m5_pre, q.render_pairs, other_busy),
                comp_dep_class, ta_comp_deps, fs_comp_deps,
            );
            (producer, ta_comp_n, fs_comp_n)
        }
        struct RenderKickDeps {
            other_fs_kick: Option<(u32, u64)>,
            other_stamp: Option<u64>,
            hazards: [Option<(u32, u64)>; RENDER_PAIRS_MAX],
            ta_comp: [(u32, u64, u64); COMPUTE_CHANNELS_MAX],
            fs_comp: [(u32, u64, u64); COMPUTE_CHANNELS_MAX],
            ta_comp_n: u8,
            fs_comp_n: u8,
        }
        let other_pair = 1 - rend_pair;
        let other_busy = self.render_busy(g, other_pair);
        let is_m5_pre = self.spec.is_m5_family();
        let mut deps = RenderKickDeps {
            other_fs_kick: if other_busy { g.last_fs_kick[other_pair] } else { None },
            other_stamp: None,
            hazards: [None; RENDER_PAIRS_MAX],
            ta_comp: [(0u32, 0u64, 0u64); COMPUTE_CHANNELS_MAX],
            fs_comp: [(0u32, 0u64, 0u64); COMPUTE_CHANNELS_MAX],
            ta_comp_n: 0,
            fs_comp_n: 0,
        };
        let (producer, ta_comp_n, fs_comp_n) = collect_sksm_render_comp_deps(
            self, g, cmd, is_m5_pre, other_busy, &mut deps.ta_comp, &mut deps.fs_comp,
        );
        deps.ta_comp_n = ta_comp_n as u8;
        deps.fs_comp_n = fs_comp_n as u8;
        let paired_hal200 = !is_m5_pre && !self.spec.is_classic() && self.render_pairs > 1;
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn apply_g17p_fallback_wait(
            q: &Queue, g: &QueueInner, cmd: &DecodedCmd, other_pair: usize, other_busy: bool,
            is_replay: bool, deps: &mut RenderKickDeps,
        ) {
            let other_retired = q.render_retired(g)[other_pair];
            let (kick, stamp) = g17p_fallback_cross_wait(
                &g.render_log,
                g.last_fs_kick[other_pair],
                || g17p_other_newest_stamp(q, g, other_pair, other_retired),
                cmd.rseq, other_pair, other_busy, other_retired, is_replay,
            );
            deps.other_fs_kick = kick;
            deps.other_stamp = stamp;
        }
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn resolve_render_hazards(
            q: &Queue, g: &mut QueueInner, cmd: &DecodedCmd, rend_pair: usize, other_pair: usize,
            other_busy: bool, paired_hal200: bool, is_replay: bool, retired: u64, stamp_val: u64,
            deps: &mut RenderKickDeps,
        ) {
            if g.render_live.is_none() {
                g.render_scratch_fp_valid = false;
                if paired_hal200 {
                    apply_g17p_fallback_wait(q, g, cmd, other_pair, other_busy, is_replay, deps);
                }
                return;
            }
            let Some(mut fp) = g.render_scratch_fp.take() else {
                if paired_hal200 {
                    apply_g17p_fallback_wait(q, g, cmd, other_pair, other_busy, is_replay, deps);
                }
                return;
            };
            let has_fp = if g.render_scratch_fp_valid {
                true
            } else if cmd.attachments.count != 0 {
                fp.fill_in_vm(cmd, &q.vm);
                true
            } else if paired_hal200 {
                fp.fill_empty(cmd.attachments);
                true
            } else {
                false
            };
            g.render_scratch_fp_valid = has_fp;
            if has_fp {
                if paired_hal200 {
                    let other_retired = q.render_retired(g)[other_pair];
                    let cross = g17p_cross_pair_waits(
                        q, g, cmd, other_pair, other_busy, other_retired, is_replay, &fp,
                    );
                    deps.other_fs_kick = cross.ta_fs[0];
                    deps.hazards[other_pair] = match (cross.ta_fs[0], cross.ta_fs[1]) {
                        (Some(a), Some(b)) if a.0 == b.0 => {
                            deps.other_fs_kick = Some(a.max(b));
                            None
                        }
                        (_, overlap) => overlap,
                    };
                    deps.other_stamp = cross.other_stamp;
                    G17P_PAIR_STATS.note_prefix(cmd);
                } else if let Some(live) = g.render_live.as_ref() {
                    if !render_covered(cmd) {
                        if q.spec.is_m5_family() {
                            let depth = live.len() / q.render_pairs;
                            let start = rend_pair * depth;
                            deps.hazards[rend_pair] = prior_fragment(
                                &live[start..start + depth], &fp, retired, stamp_val,
                                q.render_pairs == 1,
                            );
                        }
                        if other_busy {
                            deps.hazards[other_pair] = q.render_overlap(g, &fp, Some(other_pair), 0)
                                .map(|(_, kick, _)| kick);
                        }
                    } else if let Some(target) = cross_pair_prior(cmd, true) {
                        if q.spec.is_m5_family() {
                            deps.hazards[rend_pair] = q
                                .render_overlap(g, &fp, Some(rend_pair), target)
                                .map(|(_, kick, _)| kick);
                        }
                        if other_busy {
                            let overlap = q.render_overlap(g, &fp, Some(other_pair), target)
                                .map(|(_, kick, _)| kick);
                            deps.other_fs_kick = g.render_log.render_wait(
                                target, other_pair, deps.other_fs_kick, overlap,
                            );
                        }
                    }
                }
            } else if paired_hal200 {
                apply_g17p_fallback_wait(q, g, cmd, other_pair, other_busy, is_replay, deps);
            }
            g.render_scratch_fp = Some(fp);
        }
        resolve_render_hazards(
            self, g, cmd, rend_pair, other_pair, other_busy, paired_hal200, has_replay,
            rend_slot.retired_lockless(), stamp_val, &mut deps,
        );
        let (ta_log_through, frag_log_through) = if is_m5_pre {
            (
                same_pair_log_through(
                    &g.render_log, cmd.rseq, cmd.render.ta_prior_render, rend_pair,
                ),
                same_pair_log_through(
                    &g.render_log, cmd.rseq, cmd.render.frag_prior_render, rend_pair,
                ),
            )
        } else if paired_hal200 {
            // `hazards` holds the waits of both stages.
            (Through::Nothing, Through::Newest)
        } else {
            let retired = rend_slot.retired_lockless();
            (hal200_ta_through(&g.render_log, cmd, rend_pair, retired), Through::Newest)
        };
        let sr: &mut SksmRenderGraph = g.render_graph(rend_pair)?;
        let wn_turn = match (wn, wn_share) {
            (Some(claim), _) => WnTurn::Own(claim),
            (None, Some(share)) => WnTurn::Shared(share),
            (None, None) => return Err(ENODEV),
        };
        let (ta_ids, fs_ids) = cmd::render_object_ids(sr.obj_pred).ok_or(EOVERFLOW)?;
        let sk_room = room.as_mut().ok_or(ENODEV)?;
        let is_m5 = sr.is_m5;
        let is_v26b123 = sr.is_v26b123;
        let is_hal400 = sr.is_hal400;
        let g17d = is_m5 && crate::chip::m5_board().g17d_forms;
        let j813 = is_m5 && self.spec.is_j813_forms();
        let m5_host = is_m5 && !j813;
        let SksmPolicy { prio, qos_class: row_qos_class, qos_share, .. } = self.policy;
        let qos_slot = sr.ctx.qos_id();
        let scheduler_va = sr.ctx.scheduler_va();
        let pb_va = sr.pb_graph.gpu_va;
        let bulk = sr.bulk.as_ref().ok_or(ENODEV)?;
        let layout = render_layout.ok_or(EINVAL)?;
        let ta_room = if sksm_render_uses_shared_work_ring(is_m5) {
            None
        } else {
            Some(room2.as_mut().ok_or(ENODEV)?)
        };
        let (state_cpu, state_gva) = (bulk.state_obj.cpu, bulk.state_obj.gpu_va);
        let ordinal = sr.submitted;
        let is_first = ordinal == 0;
        let rslot = (ordinal as usize) % sksm_render_slots(is_m5);
        let (rec_gva, rec_cpu, bytes) = sr.records_in_use(bulk);
        let clear = layout.clear_range(is_m5, rslot, sr.targets.stride() as usize, bytes)
            .ok_or(ERANGE)?;
        let render_meta = sr.targets.render_meta(rslot)?;
        let render_w = cmd.render.width_px.max(1);
        let render_h = cmd.render.height_px.max(1);
        if is_hal400 && !hal400::deflake_dims_valid(render_w, render_h) {
            return Err(EINVAL);
        }
        let rec_slot = (ordinal as usize) % SKSM_RENDER_REC_SLOTS;
        if render_power.is_some() { self.fw.sksm_render_powered()?; }
        rollback.commit();
        if crate::fw::sksm_idle_render_freelist_release(self.spec)
            && self.fw.claim_idle_fl_slot(sr.slot_id).is_some()
        {
            sr.fl_gen = next_freelist_gen(sr.fl_gen);
        }
        if !sr.tvb_published { sr.publish_tvb(&self.vm); sr.tvb_published = true; }
        let pub_now = shim::coarse_now_ns();
        sr.tvb_last_pub_ns = pub_now;
        self.arm_tvb_idle_work(TVB_SHRINK_IDLE_MS);
        let (wn_held, wn_kicks) = wn_turn.commit(
            rend_slot, stamp_val, sr.ctx.cpu(), sr.ctx.va(), prep_rgen, cmd.has_timestamps,
            RENDER_WN_KICKS,
        );
        let (wn_word, wn_idx) = (wn_held.word, wn_held.idx);
        render_wn[rend_pair].open = Some(wn_held);
        let cfg_update = sksm_render_cfg_identity_update(is_first, sr.needs_reconfig);
        let emit_cfg = j813 || (!is_m5 && cfg_update);
        sr.needs_reconfig = false;
        let (prev_ts, kick_ts) = self.fw.qid_next_ts(sr.ta_qid);
        let _ = self.fw.qid_next_ts(sr.fs_qid);
        commit_cmd_submit_meta(
            rend_slot, stamp_val, is_m5.then(|| fence::EngineKick::new(fs_qid)), kick_ts,
            long, false, core::ptr::null(),
            cmd, has_replay, head, prepared_ts,
        );
        let ancestor = (ordinal > 0).then(|| prev_ts.wrapping_sub(1) & ((1u64 << 40) - 1));
        let pass_seq = (kick_ts & 0xff) as u8;
        sr.submitted = sr.submitted.wrapping_add(1);
        sr.plan_pool_used = true;
        if let Some(p) = sr.plan_pool.as_mut() { p.fl_gen = sr.fl_gen; }
        sr.plan_pool_last_pub_ns = pub_now;
        let wn_off = 0x4000 + wn_idx * 0x100;
        let kick_record_va = sr.ctx.va() + wn_off as u64;
        let desc_off = rslot * SKSM_RENDER_DESC_STRIDE;
        let ta_desc_fw_va = sr.descriptors.gpu_va + desc_off as u64;
        let ta_desc_low_va = sr.desc_gva + desc_off as u64;
        let fs_desc_fw_va = ta_desc_fw_va + 0x4000;
        let fs_desc_low_va = ta_desc_low_va + 0x4000;
        let rec_off = rec_slot * SKSM_RENDER_REC_STRIDE;
        let ta_cfg_va = sr.records.gpu_va + rec_off as u64;
        let fs_cfg_va = sr.records.gpu_va + (rec_off + 0x100) as u64;
        let ta_ann_va = sr.records.gpu_va + (rec_off + 0x200) as u64;
        let fs_ann_va = sr.records.gpu_va + (rec_off + 0x300) as u64;
        let ts_va = sr.records.gpu_va + (rec_off + SKSM_REC_TS_OFF) as u64;
        let pb_counter_off: usize = if is_m5 { 0x200 } else { 0x28000 };
        let target_stamp = (stamp_val as u32).wrapping_mul(0x100);
        sr.last_target_stamp = Some(target_stamp);
        let prev_target = target_stamp.wrapping_sub(0x100);
        let busy = |support: &FwObj| {
            // SAFETY: the graph pins both support pages through publication.
            let raw = unsafe {
                core::ptr::read_volatile(support.cpu.add(SKSM_SUPPORT_STAMP_OFF).cast::<u32>())
            };
            !crate::target::stamp_passed(u32::from_le(raw), prev_target, is_m5)
        };
        let fragment_busy = ordinal > 0 && busy(&sr.fs_support);
        let m5_order = if is_m5 {
            m5_same_pair_order(
                ordinal, prev_ts, fragment_busy, cmd.render.ta_prior_render,
                cmd.render.frag_prior_render, deps.hazards[rend_pair].is_some(), ta_log_through,
                frag_log_through, rend_slot.retired_lockless(),
            )
        } else {
            M5SamePairOrder {
                ta_wait_ts: if ordinal == 0 {
                    None
                } else if paired_hal200 {
                    (cmd.render.ta_prior_render != 0).then_some(prev_ts)
                } else {
                    hal200_ta_fs_wait(
                        cmd, ta_log_through, &mut sr.tiling,
                        (prev_ts, stamp_val.saturating_sub(1)), rend_slot.retired_lockless(),
                    )
                },
                skip_same_pair_hazard_ta: false, fs_parent_class: 3, fs_aux_control: 3,
            }
        };
        let m5_pair_busy = is_m5 && fragment_busy && busy(&sr.ta_support);
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn encode_render_descriptors(
            q: &Queue, sr: &mut SksmRenderGraph, cmd: &DecodedCmd, rend_pair: usize,
            rend_held: usize,
            ta_desc_low_va: u64, fs_desc_low_va: u64, target_stamp: u32, ordinal: u64,
            kick_ts: u64, pass_seq: u8, pb_va: u64, kick_record_va: u64, ts_va: u64,
            state_cpu: *mut u8, state_gva: u64, rec_gva: u64, rec_cpu: *mut u8,
            layout: &SksmTargetLayout, clear: core::ops::Range<usize>,
            render_meta: Option<(u64, *mut u8)>, render_w: u32, render_h: u32,
            fragment_busy: bool, fs_aux_control: u64, rend_in_flight: usize,
            batch_renders: u16, render_backlog: usize, wn_word: u32, ta_ids: u64,
            fs_ids: u64, g17d: bool, j813: bool, mesh_storage: u64, desc_off: usize,
            rslot: usize,
        ) -> (cmd::KickSlots, cmd::KickSlots) {
            let is_m5 = sr.is_m5;
            let is_hal400 = sr.is_hal400;
            let is_v26b123 = sr.is_v26b123;
            let num_clusters: u32 = q.num_clusters;
            let state_off = rslot * sksm_state_slot_stride(is_hal400);
            let (ta_page, fs_page, aux_page) =
                sksm_state_pages_for(is_m5, is_hal400, num_clusters);
            let deflake_va = sr.state_gva + state_off as u64;
            let ta_status_va = deflake_va + ta_page as u64;
            let [ta_usage_fw_va, fs_usage_fw_va] = if is_m5 {
                let (off, usage) = m5_render_usage(sr.ta_support.gpu_va, rslot);
                // SAFETY: rslot owns this pair within the support page until
                // retirement. The ring publish orders these WC stores.
                unsafe { core::ptr::write_bytes(sr.ta_support.cpu.add(off), 0, 2 * M5_USAGE_BYTES); }
                usage
            } else { [0; 2] };
            let fs_status_va = deflake_va + fs_page as u64;
            let fs_status_fw_va = state_gva + (state_off + fs_page) as u64;
            let aux_fb_va = deflake_va + aux_page as u64;
            // SAFETY: offsets lie inside `sksm_state_slot_stride(is_hal400)` of `state_obj`.
            unsafe {
                core::ptr::write_bytes(state_cpu.add(state_off + ta_page), 0, 64);
                core::ptr::write_bytes(state_cpu.add(state_off + fs_page), 0, 64);
                let zero_deflake = sr.aux_fb_dirty[rslot];
                if zero_deflake {
                    let aux_bytes = if is_hal400 { hal400::AUX_FB_BYTES } else { 0x8000 };
                    core::ptr::write_bytes(state_cpu.add(state_off + aux_page), 0, aux_bytes);
                    sr.aux_fb_dirty[rslot] = false;
                }
                if is_hal400 {
                    let deflake = core::slice::from_raw_parts_mut(
                        state_cpu.add(state_off), hal400::DEFLAKE_BYTES,
                    );
                    let _ = hal400::write_deflake_viewport(deflake, render_w, render_h, zero_deflake);
                } else if !is_m5 && !is_v26b123 {
                    let vp = core::slice::from_raw_parts_mut(
                        state_cpu.add(state_off + 0x900), 0x28,
                    );
                    cmd::encode_sksm_viewport(vp, render_w, render_h, 0x0c00);
                } else if num_clusters <= 4 {
                    let vp_off = if num_clusters == 4 { 0x1000 } else { 0x9c0 };
                    let vp = core::slice::from_raw_parts_mut(
                        state_cpu.add(state_off + vp_off), 0x28,
                    );
                    cmd::encode_sksm_viewport(vp, render_w, render_h, 0x3000);
                }
            }
            let scene_idx = if is_m5 {
                SKSM_PB_FIRST_SCENE + ((ordinal as usize) % (SKSM_PB_SCENES - SKSM_PB_FIRST_SCENE))
            } else { SKSM_PB_FIRST_SCENE + rslot };
            let scene_table_off: usize = if is_m5 { 0x400 } else { 0x38000 };
            let scene_off = scene_table_off + scene_idx * cmd::SKSM_PB_SCENE_BYTES;
            // SAFETY: `scene_off + SKSM_PB_SCENE_BYTES` and `0x0c` lie inside `pb_graph`,
            // and `scene_idx` is retired and exclusively owned until ring publication.
            unsafe {
                let scene = &mut *sr
                    .pb_graph
                    .cpu
                    .add(scene_off)
                    .cast::<[u8; cmd::SKSM_PB_SCENE_BYTES]>();
                cmd::reset_sksm_pb_scene(scene, 1);
                core::ptr::write_volatile(sr.pb_graph.cpu.add(0x0c).cast::<u32>(), sr.pb_slot.to_le());
            }
            let scene_va = pb_va + (scene_off as u64);
            let scene_end_va = pb_va + (scene_table_off as u64) + (SKSM_PB_SCENES as u64) * 0x80;
            let (scratch_slots, scratch_stride, metric_stride) = if is_m5 {
                (SKSM_PB_SCENES, 64usize, 64usize)
            } else { (SKSM_G17P_PB_SCRATCH_SLOTS, 0x20usize, 4usize) };
            let (pm_scratch, pm_metric) = cmd::sksm_scene_registers(
                is_m5, scene_idx, sr.pb_scratch_gva, sr.metrics_client_gva, scratch_slots,
                scratch_stride, metric_stride,
            );
            let (tilemap_va, layermeta_va, heapmeta_va) = {
                let base_va = rec_gva + clear.start as u64;
                // SAFETY: clear_range checked the slot and backing before commit.
                // Publication orders the WC stores with the commands.
                unsafe { core::ptr::write_bytes(rec_cpu.add(clear.start), 0, clear.len()) };
                (base_va, base_va + layout.layer_off, base_va + layout.heap_off)
            };
            let tpc_size = layout.tpc;
            let tpc_va = sr.tpc_in_use();
            // Clustered tiling expects zeroed clustering metadata: give this render its slot's copy,
            // zeroed as its record is, never one an earlier or still-running render of the target
            // wrote. The render window (`render_depth`) has retired the slot's previous render
            // before this one is submitted.
            if let Some((_, cpu)) = render_meta {
                let max_pb_pages = (sr.pb_layout.slots * sr.pb_layout.block_pages()) as u64;
                for (off, len) in crate::target::meta_clear_ranges(num_clusters, max_pb_pages) {
                    // SAFETY: `render_meta` checked `[0, META_SLOT_BYTES)` lies in the copies'
                    // kernel mapping, and `meta_clear_ranges` bounds every `(off, len)` within it.
                    // Publication orders the WC stores with the commands.
                    unsafe { core::ptr::write_bytes(cpu.add(off), 0, len) };
                }
            }
            let gtp_va = sr.targets.geometry()
                .gtp_va_with_meta(tpc_va, sr.has_gtp, render_meta.map(|(gva, _)| gva));
            let (sgx_2104, sgx_210c) = q.fw.sgx_render_hw_ids();
            let rargs = SksmRenderArgs {
                pkt: &cmd.render,
                usc_exec_base: q.usc_exec_base,
                context_id: q.vm.asid(),
                context_generation: q.vm.asid_generation(),
                ta_qid: sr.ta_qid,
                render_channel: rend_pair as u32,
                fs_qid: sr.fs_qid,
                ta_desc_low_va,
                fs_desc_low_va,
                ta_stamp_va: sr.ta_support.gpu_va + SKSM_SUPPORT_STAMP_OFF as u64,
                ta_aux_stamp_va: sr.ta_support.gpu_va + (SKSM_SUPPORT_STAMP_OFF + 8) as u64,
                fs_stamp_va: sr.fs_support.gpu_va + SKSM_SUPPORT_STAMP_OFF as u64,
                fs_aux_stamp_va: sr.fs_support.gpu_va + (SKSM_SUPPORT_STAMP_OFF + 8) as u64,
                stamp_val: target_stamp,
                ordinal,
                ta_kick_ts: kick_ts,
                fs_kick_ts: kick_ts,
                pass_seq,
                pb_slot: sr.pb_slot,
                cluster_affinity: sr.cluster_affinity,
                pb_va,
                scene_va,
                scene_end_va,
                pm_scratch,
                pm_metric,
                fl_slot: sr.fl_slot,
                fl_ctrl_va: sr.fl_ctrl.gpu_va,
                kick_record_va,
                tilemap_va,
                heapmeta_va,
                layermeta_va,
                tpc_va,
                tpc_size,
                gtp_va,
                deflake_va,
                ta_status_va,
                ta_usage_fw_va,
                fs_status_va,
                fs_status_fw_va,
                fs_usage_fw_va,
                aux_fb_va,
                timestamp_va: ts_va,
                sgx_2104,
                sgx_210c,
                num_clusters,
                fragment_busy,
                fs_aux_control,
                ta_notify: sksm_render_ta_notify(
                    is_m5, rend_held, ordinal, rend_in_flight, batch_renders, render_backlog,
                ),
                work_state_word: wn_word,
                ta_ids,
                fs_ids,
                stages: if cmd.has_resources { cmd.render_plan.stages } else {
                    resources::RENDER_DEFAULT_STAGES
                },
                g17d,
                j813,
                g17p_regs: is_m5 && crate::chip::m5_board().g17p_regs,
                g18_has_resources: is_hal400 && cmd.has_resources,
                g18_usc_required: if is_hal400 && cmd.has_resources {
                    cmd.render_plan.g18_usc_required()
                } else {
                    hal400::RENDER_USC_REQUIRED
                },
                mesh_class: if cmd.has_resources { cmd.render_plan.mesh_class } else {
                    resources::MESH_CLASS_NONE
                },
                mesh_storage,
                ray: cmd.render_ray,
            };
            // SAFETY: the slot is host-owned until publication. TA occupies at most
            // 0x1000 bytes, FS at most 0x3000 at +0x4000, within the 0x8000-byte slot.
            unsafe {
                let ta = sr.descriptors.cpu.add(desc_off);
                let fs = ta.add(template::FRAGMENT_OFFSET);
                if let Some(tpl) = sr.template.as_deref_mut() {
                    let fs = &mut *fs.cast::<[u8; template::FRAGMENT_BYTES]>();
                    if is_m5 {
                        let ta = &mut *ta.cast::<[u8; template::TA_BYTES]>();
                        template::encode(ta, fs, rslot, &rargs, tpl).0
                    } else {
                        let ta = &mut *ta.cast::<[u8; template::G17P_TA_BYTES]>();
                        template::encode_g17p(ta, fs, rslot, &rargs, tpl).0
                    }
                } else {
                    let ta = core::slice::from_raw_parts_mut(ta, 0x1000);
                    let fs = core::slice::from_raw_parts_mut(fs, 0x3000);
                    if is_hal400 {
                        cmd::encode_sksm_render_m5_for(ta, fs, &rargs, true)
                    } else if is_v26b123 {
                        let ta_mode_1 = q.num_clusters >= 4 && q.num_cores > 32;
                        cmd::encode_sksm_render_v25g83_with(ta, fs, &rargs, ta_mode_1)
                    } else { cmd::encode_sksm_render_g17p(ta, fs, &rargs) }
                }
            }
        }
        let (ta_rce, fs_rce) = encode_render_descriptors(
            self, sr, cmd, rend_pair, rend_held, ta_desc_low_va, fs_desc_low_va, target_stamp,
            ordinal,
            kick_ts, pass_seq, pb_va, kick_record_va, ts_va, state_cpu, state_gva, rec_gva,
            rec_cpu, &layout, clear, render_meta, render_w, render_h, fragment_busy,
            if j813 { 0 } else { m5_order.fs_aux_control }, rend_in_flight, batch_renders,
            render_backlog, wn_word, ta_ids, fs_ids, g17d, j813, mesh_storage, desc_off, rslot,
        );
        let init_bm_va = sr.records.gpu_va + (rec_off + 0x400) as u64;
        let emit_init_bm = is_v26b123 && !sr.pb_initialized;
        let prev_seed = prev_ts | (u64::from(pass_seq.wrapping_sub(1)) << 40);
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn encode_sksm_render_records(
            q: &Queue, sr: &SksmRenderGraph, rec_off: usize, pb_va: u64, target_stamp: u32,
            emit_init_bm: bool, emit_cfg: bool, is_first: bool, cfg_update: bool,
            prev_seed: u64, m5_host: bool, prio: u8, kick_ts: u64,
        ) {
            // SAFETY: `rec_off + SKSM_REC_TS_OFF + 0x20 <= records.size`.
            unsafe {
                let rbase = sr.records.cpu.add(rec_off);
                core::ptr::write_bytes(rbase.add(SKSM_REC_TS_OFF), 0, 0x20);
                if emit_init_bm {
                    let init_bm = core::slice::from_raw_parts_mut(rbase.add(0x400), 0x18);
                    cmd::encode_sksm_init_buffer_manager(
                        init_bm, q.vm.asid(), sr.pb_slot, pb_va, target_stamp,
                    );
                }
                if emit_cfg {
                    let cfg = core::slice::from_raw_parts_mut(rbase, 0x1c0);
                    q.encode_render_configs(
                        sr, cfg, is_first, cfg_update, cfg_update.then_some([prev_seed; 2]),
                    );
                }
                let ta = core::slice::from_raw_parts_mut(rbase.add(0x200), 0x40);
                let fs = core::slice::from_raw_parts_mut(rbase.add(0x300), 0x40);
                if m5_host {
                    cmd::encode_sksm_kick_predecessor(ta, sr.ta_qid, kick_ts);
                    cmd::encode_sksm_kick_predecessor(fs, sr.fs_qid, kick_ts);
                } else {
                    cmd::encode_sksm_kick_announce(ta, sr.ta_qid, prio, 0, kick_ts);
                    cmd::encode_sksm_kick_announce(fs, sr.fs_qid, prio, 1, kick_ts);
                }
            }
        }
        encode_sksm_render_records(
            self, sr, rec_off, pb_va, target_stamp, emit_init_bm, emit_cfg, is_first,
            cfg_update, prev_seed, m5_host, prio, kick_ts,
        );
        let ke_off = kick_entry_off(kick_ts);
        let prior_render = if is_m5 {
            render_covered(cmd)
        } else if paired_hal200 {
            /* `deps.other_fs_kick` holds just what tiling waits for (`g17p_cross_pair_waits`). */
            true
        } else {
            cmd.render.ta_prior_render != 0
        };
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn encode_sksm_render_ta_kick(
            sr: &SksmRenderGraph, fw_waits: &mut FwWaits, rend_pair: usize,
            m5_order: &M5SamePairOrder, prior_render: bool, deps: &RenderKickDeps,
            j813: bool, g17d: bool, prio: u8, kick_ts: u64, prev_ts: u64,
            ke_off: usize, ta_desc_fw_va: u64, ta_desc_low_va: u64, qos_slot: u32,
            ta_rce: cmd::KickSlots, ray_scratch: bool, last: u64,
        ) {
            let is_m5 = sr.is_m5;
            let mut ta_deps = [(0u32, 0u64, 0u64);
                1 + RENDER_PAIRS_MAX + COMPUTE_CHANNELS_MAX + FW_WAITS];
            let mut ta_deps_len = 0usize;
            if let Some(wait_ts) = m5_order.ta_wait_ts {
                ta_deps[ta_deps_len] = (sr.fs_qid, wait_ts, 2u64);
                ta_deps_len += 1;
            }
            if let (true, Some((oqid, ots))) = (prior_render, deps.other_fs_kick) {
                ta_deps[ta_deps_len] = (oqid, ots, 2u64);
                ta_deps_len += 1;
            }
            for (pair_i, &hazard) in deps.hazards.iter().enumerate() {
                if let Some((hqid, hts)) = hazard {
                    if !(m5_order.skip_same_pair_hazard_ta && pair_i == rend_pair) {
                        ta_deps[ta_deps_len] = (hqid, hts, 2u64);
                        ta_deps_len += 1;
                    }
                }
            }
            for dep in &deps.ta_comp[..usize::from(deps.ta_comp_n)] {
                ta_deps[ta_deps_len] = *dep;
                ta_deps_len += 1;
            }
            let fw_taken = fw_waits.take(false, rend_pair, &mut ta_deps[ta_deps_len..]);
            ta_deps_len += fw_taken;
            if j813 {
                /*
                 * J813 common26: every TA/3D wait takes class 1, except
                 * cross-pair TA wait (class 2).
                 */
                for dep in &mut ta_deps[..ta_deps_len] {
                    dep.2 = 1;
                }
                if last != 0 {
                    let lqid = (last >> 40) as u32;
                    let lts = last & ((1u64 << 40) - 1);
                    if lqid != sr.fs_qid && lqid != sr.ta_qid {
                        if let Some(slot) = (0..ta_deps_len).find(|&i| ta_deps[i].0 == lqid) {
                            if lts.wrapping_sub(ta_deps[slot].1) < (1u64 << 39) {
                                ta_deps[slot].1 = lts;
                            }
                            ta_deps[slot].2 = 2;
                        } else if ta_deps_len < ta_deps.len() {
                            ta_deps[ta_deps_len] = (lqid, lts, 2);
                            ta_deps_len += 1;
                        }
                    }
                }
            }
            // SAFETY: each kick ring has 256 slots of 0x200 bytes.
            let ta = unsafe {
                core::slice::from_raw_parts_mut(sr.ta_kick_ring.cpu.add(ke_off), 0x200)
            };
            cmd::encode_sksm_render_kick_entry(
                ta, is_m5, false, sr.ta_qid, prio, kick_ts, prev_ts, &ta_deps[..ta_deps_len],
                ta_desc_fw_va, ta_desc_low_va, sr.ta_qva, qos_slot, ta_rce, g17d, None,
                ray_scratch,
            );
        }
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn encode_sksm_render_fs_kick(
            sr: &SksmRenderGraph, deps: &RenderKickDeps, is_m5: bool, j813: bool,
            g17d: bool, prio: u8, kick_ts: u64, prev_ts: u64, fs_parent_class: u64,
            ke_off: usize, fs_desc_fw_va: u64, fs_desc_low_va: u64, qos_slot: u32,
            fs_rce: cmd::KickSlots, ancestor: Option<u64>, ray_scratch: bool,
        ) {
            let mut fs_deps = [(0u32, 0u64, 0u64); 1 + COMPUTE_CHANNELS_MAX];
            fs_deps[0] = (sr.ta_qid, kick_ts, 1u64);
            for (i, dep) in deps.fs_comp[..usize::from(deps.fs_comp_n)].iter().enumerate() {
                fs_deps[1 + i] = *dep;
            }
            let fs_deps_len = 1 + usize::from(deps.fs_comp_n);
            let fs_parent_class = if j813 {
                for dep in &mut fs_deps[..fs_deps_len] {
                    dep.2 = 1;
                }
                1
            } else { fs_parent_class };
            // SAFETY: each kick ring has 256 slots of 0x200 bytes.
            let fs = unsafe {
                core::slice::from_raw_parts_mut(sr.fs_kick_ring.cpu.add(ke_off), 0x200)
            };
            cmd::encode_sksm_render_kick_entry_with_parent_class(
                fs, is_m5, true, sr.fs_qid, prio, kick_ts, prev_ts, fs_parent_class,
                &fs_deps[..fs_deps_len], fs_desc_fw_va, fs_desc_low_va, sr.fs_qva, qos_slot,
                fs_rce, g17d, if is_m5 { ancestor } else { None }, ray_scratch,
            );
        }
        let publish_qos = |sr: &SksmRenderGraph| {
            self.fw.sksm_qos_publish(
                rend_slot,
                stamp_val,
                &[
                    QosOwner { qid: sr.fs_qid as u8, qos: qos_slot as u8, dm: 1 },
                    QosOwner { qid: sr.ta_qid as u8, qos: qos_slot as u8, dm: 0 },
                ],
                scheduler_va,
                row_qos_class,
                qos_share,
            );
        };
        // The next render's tiling waits for this one's fragment kick, whoever submits it. Held from
        // reading the last kick until this one is published, so that two queues cannot both wait
        // for the same older kick and then overlap each other.
        let mut last_fragment = j813.then(|| self.fw.j813_last_fragment.lock());
        let last = last_fragment.as_ref().map_or(0, |last| **last);
        if is_m5 {
            encode_sksm_render_ta_kick(
                sr, fw_waits, rend_pair, &m5_order, prior_render, &deps, j813, g17d, prio,
                kick_ts, prev_ts, ke_off, ta_desc_fw_va, ta_desc_low_va, qos_slot, ta_rce,
                cmd.render_ray[0].scratch(), last,
            );
            encode_sksm_render_fs_kick(
                sr, &deps, is_m5, j813, g17d, prio, kick_ts, prev_ts, m5_order.fs_parent_class,
                ke_off, fs_desc_fw_va, fs_desc_low_va, qos_slot, fs_rce, ancestor,
                cmd.render_ray[1].scratch(),
            );
        } else {
            encode_sksm_render_fs_kick(
                sr, &deps, is_m5, j813, g17d, prio, kick_ts, prev_ts, m5_order.fs_parent_class,
                ke_off, fs_desc_fw_va, fs_desc_low_va, qos_slot, fs_rce, ancestor,
                cmd.render_ray[1].scratch(),
            );
            encode_sksm_render_ta_kick(
                sr, fw_waits, rend_pair, &m5_order, prior_render, &deps, j813, g17d, prio,
                kick_ts, prev_ts, ke_off, ta_desc_fw_va, ta_desc_low_va, qos_slot, ta_rce,
                cmd.render_ray[0].scratch(), last,
            );
            publish_qos(sr);
            if sr.registered != Some(prio) {
                db.flush();
                if is_v26b123 {
                    self.register_mailbox(
                        sr.fs_qid, sr.fs_kick_gva, 1, prio, "FS KSM mailbox register refused",
                    );
                    self.register_mailbox(
                        sr.ta_qid, sr.ta_kick_gva, 0, prio, "TA KSM mailbox register refused",
                    );
                } else {
                    self.fw.sksm_register_render_pair_g17p(
                        sr.fs_qid, sr.fs_kick_gva, sr.ta_qid, sr.ta_kick_gva, prio,
                    );
                }
                sr.registered = Some(prio);
            }
        }
        // SAFETY: the context covers 48 KiB, wn_idx < 63, and the free-list
        // and PB counter offsets lie inside the graph's live DMA allocations.
        unsafe {
            publish_sksm_work_node_wc(
                sr.ctx.cpu(), sr.ctx.va(), wn_idx, wn_word, RENDER_WN_KICKS, wn_kicks,
            );
            let fp = sr.fl_state.cpu.cast::<u64>();
            let fv = u64::from_le(core::ptr::read_volatile(fp)).wrapping_add(2);
            core::ptr::write_volatile(fp, fv.to_le());
            let pb_cnt = sr.pb_graph.cpu.add(pb_counter_off).cast::<u32>();
            let pnv = u32::from_le(core::ptr::read_volatile(pb_cnt)).wrapping_add(1);
            core::ptr::write_volatile(pb_cnt, pnv.to_le());
        }
        if !is_m5 {
            sr.append_fs_item(fs_desc_fw_va);
            if emit_cfg { sr.append_fs_item(fs_cfg_va); }
            sr.append_fs_item(fs_ann_va);
            if emit_init_bm { sr.append_ta_item(init_bm_va); sr.pb_initialized = true; }
            sr.append_ta_item(ta_desc_fw_va);
            if emit_cfg { sr.append_ta_item(ta_cfg_va); }
            sr.append_ta_item(ta_ann_va);
            sr.publish_item_prods();
            sr.ta_rec_item_end[rec_slot] = Some(sr.ta_item_prod);
            sr.fs_rec_item_end[rec_slot] = Some(sr.fs_item_prod);
            drop(render_power.take());
            if let Some(ta_room) = ta_room {
                let ring = 1u8 << prio;
                self.fw.submit_sksm_work_pair_g17p(
                    sk_room, ta_room, sr.fs_qva, sr.fs_qid, sr.fs_item_prod as u16, sr.ta_qva,
                    sr.ta_qid, sr.ta_item_prod as u16, sr.started & ring == 0,
                );
                sr.started |= ring;
            } else {
                shim::dsb_st();
            }
            let next = cmds.get(ci + 1);
            db.publish(
                DoorbellKey { compute: false, dm: sksm_render_doorbell_dm(false, false), prio },
                may_defer_doorbell(true, rend_busy, next, false),
            );
        } else if j813 {
            shim::dsb_st();
            publish_qos(sr);
            if emit_cfg {
                sr.append_fs_item(fs_cfg_va);
                sr.append_ta_item(ta_cfg_va);
            }
            sr.append_fs_item(fs_desc_fw_va);
            sr.append_fs_item(fs_ann_va);
            sr.append_ta_item(ta_desc_fw_va);
            sr.append_ta_item(ta_ann_va);
            sr.publish_item_prods();
            sr.ta_rec_item_end[rec_slot] = Some(sr.ta_item_prod);
            sr.fs_rec_item_end[rec_slot] = Some(sr.fs_item_prod);
            if crate::fw::sksm_idle_render_freelist_release(self.spec) {
                self.fw.arm_idle_fl_slot(
                    sr.slot_id,
                    IdleFlEntry {
                        ta_qid: sr.ta_qid,
                        fs_qid: sr.fs_qid,
                        fl_gen: sr.fl_gen,
                        fl_slot: sr.fl_slot,
                        ta_prod: sr.ta_item_prod,
                        fs_prod: sr.fs_item_prod,
                        stamp: stamp_val,
                        rgen: prep_rgen,
                    },
                );
            }
            let ring = 1u8 << prio;
            self.fw.submit_sksm_work_pair_m5(
                sk_room, sr.fs_qva, sr.fs_qid, sr.fs_item_prod as u16, sr.ta_qva, sr.ta_qid,
                sr.ta_item_prod as u16, sr.started & ring == 0,
            );
            sr.started |= ring;
            db.publish(
                DoorbellKey { compute: false, dm: sksm_render_doorbell_dm(true, !is_hal400), prio },
                may_defer_doorbell(true, rend_busy, cmds.get(ci + 1), false),
            );
            if let Some(mut last) = last_fragment.take() {
                *last = crate::fw::j813_fragment_token(sr.fs_qid, kick_ts);
            }
        } else {
            shim::dsb_st();
            publish_qos(sr);
            let configure = sr.registered != Some(prio);
            let invalidate = m5_render_ksm_invalidate(sr.registered, prio);
            if m5_pair_busy && !configure && !g17d {
                db.flush();
                // `sksm_try_advance_m5_render_pair` pokes KSM hardware immediately even when
                // `db` had no pending doorbells or falls back to the work ring; record a ring
                // so `kick_core` closes all open `SharedWn`s after this submit.
                db.note_hw_ring();
                // SAFETY: `fs_support` & `ta_support` cover `SKSM_SUPPORT_STAMP_OFF`.
                let (fs_sp, ta_sp) = unsafe {
                    (
                        sr.fs_support.cpu.add(SKSM_SUPPORT_STAMP_OFF),
                        sr.ta_support.cpu.add(SKSM_SUPPORT_STAMP_OFF),
                    )
                };
                if self.fw.sksm_try_advance_m5_render_pair(
                    sr.fs_qid, sr.ta_qid, fs_sp, ta_sp, prev_target,
                ) {
                    self.fw.note_m5_submission_history(2);
                } else {
                    sr.append_ta_item(ta_ann_va);
                    sr.append_fs_item(fs_ann_va);
                    sr.publish_item_prods();
                    let (work_first, next_started) =
                        sksm_work_ring_activation(sr.started, prio, true);
                    sr.ta_rec_item_end[rec_slot] = Some(sr.ta_item_prod);
                    sr.fs_rec_item_end[rec_slot] = Some(sr.fs_item_prod);
                    self.fw.submit_sksm_work_pair_m5(
                        sk_room, sr.fs_qva, sr.fs_qid, sr.fs_item_prod as u16, sr.ta_qva,
                        sr.ta_qid, sr.ta_item_prod as u16, work_first,
                    );
                    sr.started = next_started;
                    self.fw.note_m5_submission_history(2);
                    db.publish(
                        DoorbellKey {
                            compute: false, dm: sksm_render_doorbell_dm(true, false), prio,
                        },
                        may_defer_doorbell(
                            is_m5, rend_busy && m5_pair_busy, cmds.get(ci + 1), drained,
                        ),
                    );
                }
            } else {
                sr.append_ta_item(ta_ann_va);
                sr.append_fs_item(fs_ann_va);
                sr.publish_item_prods();
                let (work_first, next_started) = sksm_work_ring_activation(sr.started, prio, true);
                sr.ta_rec_item_end[rec_slot] = Some(sr.ta_item_prod);
                sr.fs_rec_item_end[rec_slot] = Some(sr.fs_item_prod);
                self.fw.submit_sksm_m5_render_pair_and_work(
                    sk_room, sr.fs_qva, sr.fs_qid, sr.fs_item_prod as u16, sr.fs_kick_gva,
                    sr.ta_qva, sr.ta_qid, sr.ta_item_prod as u16, sr.ta_kick_gva, prio, configure,
                    invalidate, work_first,
                );
                sr.started = next_started;
                sr.registered = Some(prio);
                self.fw.note_m5_submission_history(2);
                db.publish(
                    DoorbellKey { compute: false, dm: sksm_render_doorbell_dm(true, false), prio },
                    may_defer_doorbell(is_m5, rend_busy && m5_pair_busy, cmds.get(ci + 1), drained),
                );
            }
        }
        let fs_qid_rec = sr.fs_qid;
        g.last_fs_kick[rend_pair] = Some((fs_qid_rec, kick_ts));
        if paired_hal200 { G17P_PAIR_STATS.note_kick(rend_pair); }
        g.published_render(
            cmd,
            RenderMark {
                seq: cmd.rseq, pair: rend_pair as u8, kick: kick_ts, stamp: stamp_val,
                initbm: false,
            },
        );
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn retain_non_m5_render_fences(
            q: &Queue, g: &mut QueueInner, fw_waits: &FwWaits, cmd: &DecodedCmd,
            rend_slot: &Arc<StampSlot>, rend_pair: usize, other_pair: usize,
            paired_hal200: bool, stamp_val: u64, producer: Option<Fence>,
            other_stamp: Option<u64>,
        ) -> bool {
            let other = paired_hal200.then(|| {
                if other_pair == 0 { Some(&*q.render_stamp_slot) } else {
                    g.render_sibling.as_ref().map(|s| &*s.slot)
                }
            }).flatten();
            let (saved, has_host_ts) = collect_non_m5_render_producers(
                &q.stamp_slot, other, fw_waits, rend_slot, paired_hal200, stamp_val, producer,
                other_stamp,
            );
            g.retain(render_engine(rend_pair), stamp_val, cmd, saved);
            has_host_ts
        }
        let rend_has_host_ts = (!is_m5).then(|| {
            retain_non_m5_render_fences(
                self, g, fw_waits, cmd, rend_slot, rend_pair, other_pair,
                paired_hal200, stamp_val, producer, deps.other_stamp,
            )
        });
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn record_sksm_render_live(
            render_pairs: usize, g: &mut QueueInner, cmd: &DecodedCmd,
            rend_pair: usize, stamp_val: u64, fs_qid_rec: u32, kick_ts: u64,
        ) {
            g.render_live_seq = g.render_live_seq.wrapping_add(1);
            let seq = g.render_live_seq;
            let has_fp = core::mem::take(&mut g.render_scratch_fp_valid);
            if let Some(live) = g.render_live.as_mut() {
                let per_pair = live.len() / render_pairs;
                let slot = &mut live[rend_pair * per_pair + (stamp_val as usize) % per_pair];
                if has_fp {
                    if let Some(fp) = g.render_scratch_fp.as_ref() {
                        if let Some(existing) = slot.as_mut() {
                            existing.stamp = stamp_val;
                            existing.seq = seq;
                            existing.ord = cmd.rseq;
                            existing.fs_kick = (fs_qid_rec, kick_ts);
                            fp.copy_into(&mut existing.footprint);
                        } else {
                            *slot = Some(LiveRender {
                                stamp: stamp_val,
                                seq,
                                ord: cmd.rseq,
                                fs_kick: (fs_qid_rec, kick_ts),
                                footprint: **fp,
                            });
                        }
                        return;
                    }
                }
                *slot = None;
            }
        }
        record_sksm_render_live(
            self.render_pairs, g, cmd, rend_pair, stamp_val, fs_qid_rec, kick_ts,
        );
        if self.spec.firmware_render_cross_waits() && fw_waits.has_host_ts() {
            g.foreign_ts_writers.record(fw_waits);
        }
        if self.spec.firmware_render_cross_waits() {
            fence::export_source(
                &fence,
                FwSource {
                    qid: fs_qid_rec, ts: kick_ts, render: true, vm: self.vm.id, gen: prep_rgen,
                    has_host_ts: rend_has_host_ts
                        .unwrap_or_else(|| rend_slot.host_timestamps_pending()),
                },
            );
        }
        if cmd.has_timestamps { g.pending_render_ts = true; }
        g.last_was_compute = false;
        Ok(fence)
    }

    #[inline(never)]
    pub(super) fn find_sksm_render_join(&self, g: &mut QueueInner, cmd: &DecodedCmd) -> Option<usize> {
        let overlap = if g.render_live.is_some() && cmd.attachments.count != 0 {
            if let Some(after) = cross_pair_prior(cmd, true) {
                if let Some(mut fp) = g.render_scratch_fp.take() {
                    fp.fill_in_vm(cmd, &self.vm);
                    let pair = self.render_overlap(g, &fp, None, after).map(|(pair, _, _)| pair);
                    g.render_scratch_fp = Some(fp);
                    g.render_scratch_fp_valid = true;
                    pair
                } else {
                    None
                }
            } else {
                None
            }
        } else {
            None
        };
        m5_dep_render_join(
            self.spec.is_m5_family(),
            &g.render_log,
            self.render_retired(g),
            cmd,
            overlap,
        )
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn choose_sksm_render_pair(
        &self,
        g: &mut QueueInner,
        cmd: &DecodedCmd,
        layout: &SksmTargetLayout,
        cmds: &[DecodedCmd],
        ci: usize,
        from_ring: bool,
        unclaim_sibling: &mut bool,
    ) -> Result<(usize, usize)> {
        if self.render_pairs <= 1 {
            return Ok((0, 1));
        }
        let sibling_ready = if let Some(sib) = g.render_sibling.as_ref() {
            let need_mesh = self.spec.is_m5_family()
                && cmd.has_resources
                && cmd.render_plan.mesh_class == resources::MESH_CLASS_TASK;
            let m5_need = if self.spec.is_m5_family() {
                Some(self.m5_render_need(cmd)?)
            } else {
                None
            };
            let g17p_need = if self.spec.is_m5_family() {
                0
            } else {
                self.g17p_render_need()?
            };
            sib.graph.ready_for_render(layout, need_mesh, m5_need.as_ref(), g17p_need)
        } else {
            false
        };
        let overlap = self.find_sksm_render_join(g, cmd);
        let g17p = !self.spec.is_m5_family();
        let prefix = if overlap.is_none() && g17p {
            self.g17p_prefix_pair(g, cmd)
        } else { None };
        let join = overlap.or(prefix);
        let spread = g.render_sibling.is_some() && independent_render_burst(cmds, ci);
        let burst = || independent_render_burst(cmds, ci);
        let (rend_pair, rend_held) = self
            .pick_render_pair(g, join, spread, burst, sibling_ready, from_ring, unclaim_sibling)
            .unwrap_or((0, 1));
        if g17p && g.render_sibling.is_some() {
            let s = &G17P_PAIR_STATS;
            bump(match (overlap, prefix) {
                (Some(_), _) => &s.place_overlap,
                (None, Some(_)) => &s.place_prefix,
                (None, None) if spread => &s.spread,
                _ => &s.place_load,
            });
        }
        Ok((rend_pair, rend_held))
    }

    pub(super) fn compute_pending_of(&self, g: &QueueInner) -> [Option<Fence>; COMPUTE_CHANNELS_MAX] {
        let mut pending = [const { None }; COMPUTE_CHANNELS_MAX];
        pending[0] = self.latest_compute(g);
        for (p, sib) in pending[1..].iter_mut().zip(g.sksm_siblings.iter()) {
            *p = sib.slot.latest_pending();
        }
        pending
    }
    pub(super) fn compute_ts_writers_of(&self, g: &QueueInner) -> [Option<Fence>; COMPUTE_CHANNELS_MAX] {
        let mut writers = [const { None }; COMPUTE_CHANNELS_MAX];
        writers[0] = if self.spec.is_classic() {
            g.own_compute.timestamps_writer(&self.stamp_slot)
        } else { self.stamp_slot.host_timestamps_writer() };
        for (w, sib) in writers[1..].iter_mut().zip(g.sksm_siblings.iter()) {
            *w = sib.slot.host_timestamps_writer();
        }
        writers
    }
    pub(super) fn render_ts_writers_of(&self, g: &QueueInner) -> [Option<Fence>; RENDER_PAIRS_MAX] {
        [
            if self.spec.is_classic() {
                self.vm.classic_render_ts_writer()
            } else {
                self.render_stamp_slot.host_timestamps_writer()
            },
            g.render_sibling
                .as_ref()
                .and_then(|sib| sib.slot.host_timestamps_writer()),
        ]
    }
    pub(super) fn render_pending_of(&self, g: &QueueInner) -> [Option<Fence>; RENDER_PAIRS_MAX] {
        let mut pending = [const { None }; RENDER_PAIRS_MAX];
        pending[0] = if self.spec.is_classic() {
            self.vm.latest_classic_render_fence()
        } else { self.render_stamp_slot.latest_pending() };
        pending[1] = g.render_sibling.as_ref().and_then(|sib| sib.slot.latest_pending());
        pending
    }
    pub(super) fn render_overlap(
        &self, g: &QueueInner, footprint: &Footprint, pair: Option<usize>, after: u64,
    ) -> Option<(usize, (u32, u64), u64)> {
        let live = g.render_live.as_ref()?;
        find_live_render_overlap(
            live, self.render_pairs, self.render_retired(g), footprint, pair, after,
        )
    }
    pub(super) fn render_retired(&self, g: &QueueInner) -> [u64; RENDER_PAIRS_MAX] {
        [
            self.render_stamp_slot.retired_lockless(),
            g.render_sibling.as_ref().map_or(u64::MAX, |sib| sib.slot.retired_lockless()),
        ]
    }
    /// G17P with two render pairs: the pair whose in-flight renders the prefix of `cmd` covers
    /// entirely, the one with the newest such render if both do.
    fn g17p_prefix_pair(&self, g: &QueueInner, cmd: &DecodedCmd) -> Option<usize> {
        let target = render_prefix_target(cmd);
        if target == 0 {
            return None;
        }
        let retired = self.render_retired(g);
        let held = if g.render_sibling.is_some() { 2 } else { 1 };
        let mut best: Option<(u64, usize)> = None;
        for (pair, &done) in retired.iter().enumerate().take(held) {
            let Some(m) = g.render_log.newest_live(pair, done) else { continue; };
            if m.seq <= target && best.is_none_or(|(seq, _)| m.seq > seq) {
                best = Some((m.seq, pair));
            }
        }
        best.map(|(_, pair)| pair)
    }
    fn g17p_uncovered_overlap_fence(
        &self, g: &mut QueueInner, cmd: &DecodedCmd, other_pair: usize, slot: &StampSlot,
    ) -> Option<Fence> {
        let QueueInner {
            render_log,
            render_live,
            render_live_forgotten,
            last_fs_kick,
            render_scratch_fp,
            render_scratch_fp_valid,
            ..
        } = g;
        let other_live = render_live.as_ref().and_then(|live| {
            let per_pair = live.len().checked_div(self.render_pairs).filter(|&n| n != 0)?;
            live.get(other_pair * per_pair..(other_pair + 1) * per_pair)
        });
        g17p_uncovered_overlap_wait(
            render_log,
            other_live,
            slot,
            last_fs_kick[other_pair],
            cmd.rseq,
            other_pair,
            render_live_forgotten[other_pair],
            render_scratch_fp.as_deref_mut(),
            |fp| {
                if !*render_scratch_fp_valid {
                    if cmd.attachments.count != 0 {
                        fp.fill_in_vm(cmd, &self.vm);
                    } else {
                        fp.fill_empty(cmd.attachments);
                    }
                    *render_scratch_fp_valid = true;
                }
            },
        )
    }
    #[inline(never)]
    pub(super) fn g17p_missing_kick_wait(
        &self, g: &mut QueueInner, cmd: &DecodedCmd, is_compute: bool, rend_pair: usize,
        is_replay: bool,
    ) -> Option<Fence> {
        if is_compute {
            let target = ring::render_target(cmd)?;
            for pair in 0..self.render_pairs {
                let slot = match pair {
                    0 => &self.render_stamp_slot,
                    _ => match g.render_sibling.as_ref() {
                        Some(sib) => &sib.slot,
                        None => continue,
                    },
                };
                if g.last_fs_kick[pair].is_some() && !slot.has_recovery_cancelled() {
                    continue;
                }
                if !self.render_busy(g, pair) {
                    continue;
                }
                let through = g.render_log.through(target, pair);
                if let Some(f) = g17p_uncovered_render_fence(slot, g.last_fs_kick[pair], through) {
                    return Some(f);
                }
            }
            return None;
        }
        let (ta, frag) = ring::render_compute_targets(cmd);
        if let Some(target) = ta.max(frag) {
            if (g.last_comp_kick[0].is_none() || self.stamp_slot.has_recovery_cancelled())
                && self.stamp_slot.in_flight() > 0
            {
                let through = g.comp_log.through(target, 0);
                if let Some(f) =
                    g17p_uncovered_compute_fence(&self.stamp_slot, g.last_comp_kick[0], through)
                {
                    return Some(f);
                }
            }
        }
        // Replayed renders already waited on their recorded cross-pair `producers` before
        // entering the submit loop, and may be older than pending work on `other_pair`.
        if self.render_pairs > 1 && !is_replay {
            let other_pair = 1 - rend_pair;
            let slot = match other_pair {
                0 => Some(&self.render_stamp_slot),
                _ => g.render_sibling.as_ref().map(|sib| &sib.slot),
            };
            if let Some(slot) = slot {
                if (g.last_fs_kick[other_pair].is_none() || slot.has_recovery_cancelled())
                    && self.render_busy(g, other_pair)
                {
                    let prefix = render_prefix_target(cmd);
                    if prefix != 0 {
                        let through = g.render_log.through(prefix, other_pair);
                        if let Some(f) =
                            g17p_uncovered_render_fence(slot, g.last_fs_kick[other_pair], through)
                        {
                            return Some(f);
                        }
                    }
                    let slot = slot.clone();
                    if let Some(f) = self.g17p_uncovered_overlap_fence(g, cmd, other_pair, &slot) {
                        return Some(f);
                    }
                }
            }
        }
        None
    }
    pub(super) fn keep_surviving_kicks(&self, g: &mut QueueInner) {
        let QueueInner { last_comp_kick, last_fs_kick, sksm_siblings, render_sibling, .. } = g;
        for (ch, last) in last_comp_kick.iter_mut().enumerate() {
            let slot = match ch {
                0 => Some(&*self.stamp_slot),
                _ => sksm_siblings.get(ch - 1).map(|sib| &*sib.slot),
            };
            *last = surviving_kick(*last, slot.and_then(StampSlot::surviving_kick));
        }
        for (pair, last) in last_fs_kick.iter_mut().enumerate() {
            let slot = match pair {
                0 => Some(&*self.render_stamp_slot),
                _ => render_sibling.as_ref().map(|sib| &*sib.slot),
            };
            *last = surviving_kick(*last, slot.and_then(StampSlot::surviving_kick));
        }
    }
    pub(super) fn render_busy(&self, g: &QueueInner, pair: usize) -> bool {
        match pair {
            0 => self.render_stamp_slot.in_flight() > 0,
            _ => g.render_sibling.as_ref().is_some_and(|sib| sib.slot.in_flight() > 0),
        }
    }
    #[allow(clippy::type_complexity)]
    pub(super) fn pending(&self) -> (
        [Option<Fence>; COMPUTE_CHANNELS_MAX], [Option<Fence>; RENDER_PAIRS_MAX],
        [Option<Fence>; FOREIGN_TS_MAX],
    ) {
        let mut g = self.inner.lock();
        (
            self.compute_pending_of(&g), self.render_pending_of(&g),
            g.foreign_ts_writers.snapshot_pending(),
        )
    }
    pub(super) fn pick_render_pair(
        &self,
        g: &mut QueueInner,
        join: Option<usize>,
        spread: bool,
        burst: impl FnOnce() -> bool,
        sibling_ready: bool,
        from_kick: bool,
        unclaim_sibling: &mut bool,
    ) -> Option<(usize, usize)> {
        let mut pairs = [(0usize, 0u64, false); RENDER_PAIRS_MAX];
        let own = &self.render_stamp_slot;
        pairs[0] = (own.in_flight(), g.render_order[0], own.sustained());
        let is_m5 = self.spec.is_m5_family();
        let now = shim::timer_ns();
        if let Some(sib) = g.render_sibling.as_ref() {
            pairs[1] = (sib.slot.in_flight(), g.render_order[1], sib.slot.sustained());
            if !is_m5 && pairs[1].0 == 0 {
                if self.fw.g17p_pool_pressure_recent() {
                    g.render_sibling_drop = SiblingDrop::Pressure;
                } else if g.render_sibling_drop != SiblingDrop::Pressure
                    && now.saturating_sub(g.render_sibling_used_ns) >= G17P_SIBLING_IDLE_NS
                {
                    g.render_sibling_drop = SiblingDrop::Idle;
                }
            }
        } else if is_m5 {
            if !from_kick {
                if g.render_sibling_claimed {
                    *unclaim_sibling = true;
                    g.render_sibling_claimed = false;
                }
            } else if !g.render_sibling_claimed
                && now >= g.render_sibling_backoff_until
                && render_sibling_demand(pairs[0].0, !g.backlog[LANE_RENDER].is_empty(), burst())
            {
                g.render_sibling_claimed = self.try_claim_render_sibling();
            }
        } else if !g.render_sibling_claimed && now >= g.render_sibling_backoff_until && from_kick {
            let want = if !pairs[0].2 {
                bump(&G17P_PAIR_STATS.sibling_light);
                false
            } else if !g17p_sibling_demand(
                pairs[0], render_depth(false, 1), join, burst,
            ) {
                bump(&G17P_PAIR_STATS.sibling_no_demand);
                false
            } else {
                match self.g17p_sibling_room(g) {
                    G17pSiblingRoom::Ready => true,
                    G17pSiblingRoom::NoRoom => {
                        bump(&G17P_PAIR_STATS.sibling_no_room);
                        g.render_sibling_backoff_until =
                            now.saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                        false
                    }
                    G17pSiblingRoom::Contended => {
                        g.render_sibling_backoff_until =
                            now.saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                        false
                    }
                }
            };
            if want && self.try_claim_render_sibling() {
                g.render_sibling_claimed = true;
                g.render_indep_demand_ns = now;
            }
        }
        let sibling_claimed =
            g.render_sibling_claimed && g.render_sibling_drop == SiblingDrop::None;
        let held = usable_render_pairs(
            sibling_claimed,
            self.fw.first_graph_waits().load(Ordering::Acquire) != 0,
            sibling_ready,
        );
        let spread = spread && g.render_sibling.is_some() && held == 2;
        let join = join.filter(|&p| p < held);
        let pair = render_pair_for(
            &pairs[..held],
            sksm_render_window_depth(is_m5, self.render_pairs, held),
            join,
            spread,
            is_m5,
        );
        if pair == 1 {
            g.render_sibling_used_ns = now;
            if !is_m5 {
                g.render_indep_demand_ns = now;
            }
            g.render_sibling_renders = g.render_sibling_renders.saturating_add(1);
        }
        g.render_seq = g.render_seq.wrapping_add(1);
        g.render_order[pair] = g.render_seq;
        Some((pair, held))
    }
    /// Whether the G17P pool window and `sksm_target_arena` both have headroom for this queue's
    /// second render pair beside open queues, and no pool placement found the window full lately.
    /// Uses non-blocking arena room lookup because `Queue::inner` is held by callers, distinguishing
    /// lock contention (`Contended`) from genuine lack of pool or arena room (`NoRoom`).
    fn g17p_sibling_room(&self, g: &QueueInner) -> G17pSiblingRoom {
        if self.fw.g17p_pool_pressure_recent() { return G17pSiblingRoom::NoRoom; }
        let Ok(blocks) = self.g17p_render_need() else { return G17pSiblingRoom::NoRoom; };
        if blocks != 0 {
            let bytes = SksmPoolLayout::g17p_with_blocks(true, 0, blocks).total as u64;
            let (free, largest) = self.fw.g17p_pool_room();
            let open = self.fw.sksm_queue_count() as u64;
            if largest < bytes || free < bytes.saturating_mul(open.saturating_add(1)) {
                return G17pSiblingRoom::NoRoom;
            }
        }
        if let Some(sr) = g.sksm_render.as_deref() {
            let grown = sr.tvb_growth.lock().grown;
            if grown > 0 {
                let base = sr.tvb_blocks;
                let pair0_blocks = base.saturating_add(grown);
                let pair0_peak = sr.g17p_live_peak_blocks(pair0_blocks);
                let chunk = (TVB_EXTENSION_BLOCKS as u64).saturating_mul(sr.tvb_stride);
                let Some((arena_bytes, free_bytes, chunk_free_bytes)) =
                    self.fw.try_target_arena_tvb_room(chunk, 0x8000)
                else {
                    return G17pSiblingRoom::Contended;
                };
                let (grown_blocks, grown_heaps) = self.fw.g17p_tvb_budget_snapshot();
                let next_heaps = grown_heaps.saturating_add(1);
                if g17p_sibling_tvb_target(
                    pair0_blocks, pair0_peak, base, arena_bytes, free_bytes, chunk_free_bytes,
                    sr.tvb_stride, grown_blocks, next_heaps, 2,
                ).is_none() {
                    return G17pSiblingRoom::NoRoom;
                }
            }
        }
        G17pSiblingRoom::Ready
    }
}

#[derive(Copy, Clone, PartialEq, Eq)]
enum G17pSiblingRoom {
    Ready,
    NoRoom,
    Contended,
}
