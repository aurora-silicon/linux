// SPDX-License-Identifier: GPL-2.0-only

//! RTKit dual-ASC and Classic 27.2 firmware boot and init-data setup.

use super::*;

/// Whether an SKSM chip defers `EP_FIRMWARE`/`EP_DOORBELL` start until after `EP_CRASHLOG`
/// log buffer publication (required on T8142/J813/J704).
#[inline]
pub(crate) const fn sksm_j813_defer_eps(spec: &ChipSpec) -> bool {
    spec.is_j813_forms()
}

/// Whether a v26B123 SKSM firmware defers `EP_FIRMWARE`/`EP_DOORBELL` start until after UAT
/// root adoption and InitData publication (matching `drm/asahi` `g17/mod.rs` `Gpu::boot`).
#[inline]
pub(crate) const fn sksm_v26b123_defer_eps(spec: &ChipSpec) -> bool {
    spec.is_sksm_v26b123()
}

/// Boot stage at which an SKSM chip clears `SGX_G17_GATING_CTRL` (`0x6` -> `0`), matching
/// `drm/asahi` (`g17/mod.rs` `boot_m5` / `M5Preparation` / `boot`):
/// - `PostAsc`: right after both ASCs start (T8142 / J813 / J704).
/// - `PostInit`: before InitData publication (T6050 via `prepare_m5_firmware`, T8140 via
///   `fabric_bridge`).
/// - `None`: untouched (T6040 / T6041, T8152 / HAL400, and Classic).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum SksmGatingClear {
    None,
    PostAsc,
    PostInit,
}

#[inline]
pub(crate) const fn sksm_gating_clear_stage(spec: &ChipSpec) -> SksmGatingClear {
    if spec.is_hal400() {
        SksmGatingClear::None
    } else if spec.is_j813_forms() {
        SksmGatingClear::PostAsc
    } else if spec.has_flag(CHIP_F_M5_FW_PREP | CHIP_F_FABRIC_BRIDGE) {
        SksmGatingClear::PostInit
    } else {
        SksmGatingClear::None
    }
}

extern "C" fn rtkit_crashed_cb(cookie: *mut c_void, crashlog: *const c_void, size: usize) {
    if cookie.is_null() { return; }
    // SAFETY: `cookie` is a heap-allocated `RtkitCookie` valid until `apple_rtkit_free`.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    fw.crashed.store(1, Ordering::Release);
    fw.fault_count.fetch_add(1, Ordering::Relaxed);
    if fw.healthy.load(Ordering::Acquire) {
        fw.fail_stop("Aurora GPU firmware crashed; aborting in-flight fences");
    } else {
        if let Some(dev) = fw.dev() {
            dev_err!(dev, "Aurora GPU firmware crashed; aborting in-flight fences\n");
        }
        fw.abort_all_slots(EIO);
    }
    if let Some(dev) = fw.dev() {
        let role = if c.is_secondary { "secondary" } else { "primary" };
        if crashlog.is_null() || size == 0 {
            dev_err!(dev, "GPU firmware ({}) left no readable crash log\n", role);
        } else {
            dev_err!(dev, "GPU firmware ({}) crash log: {} bytes\n", role, size);
        }
    }
    /* Only once every fence is signalled: this allocates, and reclaim may wait for a fence. */
    shim::save_crash_log(fw.raw_dev, crashlog, size);
}

extern "C" fn rtkit_recv_early_cb(cookie: *mut c_void, ep: u8, msg: u64) -> bool {
    if cookie.is_null() { return false; }
    // SAFETY: `cookie` is live while RTKit callbacks are registered.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    shim::allow_spinlocks(|| fw.handle_msg_irq(c.is_secondary, ep, msg))
}

extern "C" fn rtkit_recv_cb(cookie: *mut c_void, ep: u8, msg: u64) {
    if cookie.is_null() { return; }
    // SAFETY: `cookie` is live while RTKit callbacks are registered.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    let _ = fw.handle_msg_irq(c.is_secondary, ep, msg);
}

pub(crate) const MAX_RTKIT_SHMEM_BYTES: usize = 64 << 20;

pub(crate) const fn rtkit_shmem_aligned_size(raw: usize) -> Option<usize> {
    if raw == 0 || raw > MAX_RTKIT_SHMEM_BYTES { return None; }
    match raw.checked_add(PAGE_SIZE - 1) {
        Some(s) => Some(s & !(PAGE_SIZE - 1)),
        None => None,
    }
}

extern "C" fn rtkit_shmem_setup_cb(
    cookie: *mut c_void, bfr: *mut bindings::apple_rtkit_shmem,
) -> core::ffi::c_int {
    if cookie.is_null() || bfr.is_null() { return EINVAL.to_errno(); }
    // SAFETY: RTKit passes the cookie it was registered with, live until `apple_rtkit_free`.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    // SAFETY: RTKit passes a buffer descriptor it owns, exclusively for this call.
    let b = unsafe { &mut *bfr };

    if b.size == 0 { return EINVAL.to_errno(); }

    if b.iova != 0 {
        if b.iova >= 0x8_0000_0000 && b.iova < 0x1000_0000_0000 && b.size <= 0x10_0000 {
            let mapped = shim::memremap(b.iova, b.size, false);
            if !mapped.is_null() { b.iomem = mapped.cast::<c_void>(); }
        }
        b.is_mapped = true;
        fw.shmem_ready.store(1, Ordering::Release);
        return 0;
    }

    let Some(size) = rtkit_shmem_aligned_size(b.size) else { return EINVAL.to_errno(); };
    let Some((cpu, dma)) = shim::dma_alloc(fw.raw_dev, size) else { return ENOMEM.to_errno(); };
    let Ok(va) = fw.reserve_rtkit_iova(size) else {
        shim::dma_free(fw.raw_dev, size, cpu, dma);
        return ENOMEM.to_errno();
    };
    let rel = va.wrapping_sub(fw.spec.ttb1_base);
    if let Err(e) = fw.uat.map_kernel_fw_range(rel, dma, size as u64, PTE_FW_SHARED_RW) {
        shim::dma_free(fw.raw_dev, size, cpu, dma);
        return e.to_errno();
    }
    fw.uat.sync_and_mirror();

    b.iova = va & FW_ADDR_LOW44_MASK;
    b.buffer = cpu.cast::<c_void>();
    b.private = dma as usize as *mut c_void;
    b.is_mapped = false;
    fw.shmem_ready.store(1, Ordering::Release);
    0
}

extern "C" fn rtkit_shmem_destroy_cb(cookie: *mut c_void, bfr: *mut bindings::apple_rtkit_shmem) {
    if cookie.is_null() || bfr.is_null() { return; }
    // SAFETY: RTKit passes the cookie it was registered with, live until `apple_rtkit_free`.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    // SAFETY: RTKit passes a buffer descriptor it owns, exclusively for this call.
    let b = unsafe { &mut *bfr };
    if b.is_mapped && !b.iomem.is_null() {
        shim::mem_unmap(b.iomem.cast::<u8>(), false);
        b.iomem = core::ptr::null_mut();
        b.is_mapped = false;
    } else if !b.is_mapped && !b.buffer.is_null() {
        if let Some(size) = rtkit_shmem_aligned_size(b.size) {
            let va = b.iova | (fw.spec.ttb1_base & !FW_ADDR_LOW44_MASK);
            let rel = va.wrapping_sub(fw.spec.ttb1_base);
            fw.uat.unmap_kernel_fw_range(rel, size as u64);
            fw.uat.sync_and_mirror();
            let dma = b.private as usize as u64;
            shim::dma_free(fw.raw_dev, size, b.buffer.cast::<u8>(), dma);
        }
        b.buffer = core::ptr::null_mut();
        b.private = core::ptr::null_mut();
    }
}

const fn rtkit_ops(flags: u32) -> bindings::apple_rtkit_ops {
    bindings::apple_rtkit_ops {
        flags,
        syslog_is_debug: None,
        syslog_rx: None,
        crashed: Some(rtkit_crashed_cb),
        recv_message: Some(rtkit_recv_cb),
        recv_message_timed: None,
        recv_message_early: Some(rtkit_recv_early_cb),
        polled_ack: None,
        shmem_setup: Some(rtkit_shmem_setup_cb),
        shmem_setup_ep: None,
        shmem_destroy: Some(rtkit_shmem_destroy_cb),
        protocol_version: 12,
    }
}

/* Classic 27.2: NO APPLE_RTKIT_RECV_EARLY_RAW (proven on M4 mini + M3 Pro!) */
static CLASSIC_RTKIT_OPS: bindings::apple_rtkit_ops =
    rtkit_ops(bindings::APPLE_RTKIT_COPROC_PLACES_BUFFERS);

/* Handling events takes `spinlock_t` locks. They sleep with PREEMPT_RT, so there the events come
 * from the mailbox's interrupt thread (see `shim::allow_spinlocks`). */
static SKSM_RTKIT_OPS: bindings::apple_rtkit_ops = rtkit_ops(
    bindings::APPLE_RTKIT_COPROC_PLACES_BUFFERS
        | if cfg!(CONFIG_PREEMPT_RT) { 0 } else { bindings::APPLE_RTKIT_RECV_EARLY_RAW },
);

impl Firmware {
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn boot(
        raw_dev: *mut bindings::device, profile: &'static AbiProfile,
        spec: &'static ChipSpec, topo: &Topology, opp: &OppTable, uat: Arc<Uat>,
        ledger: Arc<crate::gem::Ledger>, asc: IoRegion, sgx: IoRegion,
    ) -> Result<Arc<Self>> {
        let pool = FwPool::new(raw_dev, spec, uat.clone())?;
        let directory = kernel::debugfs::Dir::new(c"drm-aurora");
        let view = CachedPoolView(pool.clone());
        let debugfs_state = DebugfsState::new(spec)?;
        let debugfs_files = create_debugfs_files(&directory, &debugfs_state)?;
        let progress = shim::Progress::new()?;
        let classic_engine_track_init = ClassicEngineTrack::new_boxed()?;
        let mbox_pri = if !spec.is_classic_or_tier3() {
            shim::mbox_get(raw_dev, 0)
        } else { core::ptr::null_mut() };
        let mbox_sec = if !spec.is_classic_or_tier3() && spec.has_flag(CHIP_F_DUAL_ASC) {
            shim::mbox_get(raw_dev, 1)
        } else { core::ptr::null_mut() };
        let sgx_phys = sgx.phys;
        let sgx_base = sgx.base;
        let sgx_size = sgx.size;
        let asc_base = asc.base;
        let asc_size = asc.size;
        /* G13/G14 (Tier 3) SGX windows do not carry these G15+ registers. */
        let sgx_2104_val = if !spec.is_tier3() && !sgx.base.is_null() && sgx.size > 0xe01420 {
            sgx.read32(0xe0141c) & 1
        } else { 0 };
        let sgx_210c_val = if !spec.is_tier3() && !sgx.base.is_null() && sgx.size > 0xe01484 {
            sgx.read32(0xe01480) & 0xf
        } else { 0 };
        let sksm_qos = new_sksm_qos()?;
        let classic_initbm_live = Arc::new(AtomicU32::new(0), GFP_KERNEL)?;
        let (max_non_top_cap, top_cap) = shim::cpu_capacity_bounds();
        let wait_util_min = top_cpu_util_min(max_non_top_cap, top_cap);
        let backlog_util_min = backlog_cpu_util_min(max_non_top_cap, top_cap);
        let backlog_pool = Arc::new(shim::BacklogPool::new()?, GFP_KERNEL)?;
        let sksm_pblock_cpu_init =
            KBox::init(pin_init::init_array_from_fn(|_| 0usize), GFP_KERNEL)?;
        let sksm_queue_va_init =
            KBox::init(pin_init::init_array_from_fn(|_| AtomicU64::new(0)), GFP_KERNEL)?;
        let qid_ts_init =
            KBox::init(pin_init::init_array_from_fn(|_| AtomicU64::new(0)), GFP_KERNEL)?;
        let classic_comp_pipes_init =
            KBox::init(pin_init::init_array_from_fn(|_| None), GFP_KERNEL)?;
        let classic_producers_init =
            KBox::init(pin_init::init_array_from_fn(|_| None), GFP_KERNEL)?;
        let classic_render_pipes_init = KBox::init(
            init!(ClassicRenderPipePool {
                in_use: 0,
                pipes <- pin_init::init_array_from_fn(|_| None),
            }),
            GFP_KERNEL,
        )?;
        let classic_scs_bound_init = KBox::init(
            pin_init::init_array_from_fn(|_| ScsBinding::NONE),
            GFP_KERNEL,
        )?;
        let sksm_tvb_queue_init = KBox::init(
            init!(TvbGrowQueue {
                owners <- pin_init::init_array_from_fn(|_| None),
                ring <- pin_init::init_array_from_fn(|_| TvbGrowReq::default()),
                blocked: false,
                head: 0,
                tail: 0,
                history <- init!(HeapHistory {
                    events <- pin_init::init_array_from_fn(|_| tvb::HeapEvent::default()),
                    next: 0,
                }),
            }),
            GFP_KERNEL,
        )?;
        let classic_tx_init = alloc_classic_tx()?;
        let sksm_tx_init = KBox::init(
            init!(SksmTxState {
                work_prod: [0; 12],
                work_reserved: [0; 12],
                work_states: [core::ptr::null_mut(); 12],
                work_rings: [core::ptr::null_mut(); 12],
                devctl_prod: u32::from(!spec.is_sksm_v26b123()),
                devctl_posted: u64::from(!spec.is_sksm_v26b123()),
                control_released: 0,
            }),
            GFP_KERNEL,
        )?;
        let killed_cookies_init = KBox::init(
            init!(KilledCookies {
                ring <- pin_init::init_array_from_fn(|_| 0u64),
                head: 0,
            }),
            GFP_KERNEL,
        )?;
        let sksm_comp_graphs_init = KBox::init(
            init!(IdlePool {
                slots <- pin_init::init_array_from_fn(|_| None),
            }),
            GFP_KERNEL,
        )?;
        let sksm_render_graphs_init = KBox::init(
            init!(SksmRenderGraphPool {
                in_use: 0,
                graphs <- init!(IdlePool {
                    slots <- pin_init::init_array_from_fn(|_| None),
                }),
            }),
            GFP_KERNEL,
        )?;
        let tier3_parked_list = KVec::with_capacity(crate::chip::MAX_ASIDS, GFP_KERNEL)?;
        let quarantined_classic_comp_init =
            KBox::init(pin_init::init_array_from_fn(|_| None), GFP_KERNEL)?;
        let quarantined_classic_render_init =
            KBox::init(pin_init::init_array_from_fn(|_| None), GFP_KERNEL)?;
        let quarantined_sksm_comp_init =
            KBox::init(pin_init::init_array_from_fn(|_| None), GFP_KERNEL)?;
        let quarantined_sksm_render_init =
            KBox::init(pin_init::init_array_from_fn(|_| None), GFP_KERNEL)?;
        let channel_acks_init = KBox::init(
            init!(ChannelAcks {
                ring <- pin_init::init_array_from_fn(|_| ChannelAckEntry::default()),
                head: 0,
                tail: 0,
                overflow <- pin_init::init_array_from_fn(|_| 0u64),
                consumed_at: 0,
                next_report_s: 0,
            }),
            GFP_KERNEL,
        )?;
        let idle_fl_init = KBox::init(
            init!(IdleFlTable {
                slots <- pin_init::init_array_from_fn(|_| IdleFlSlot::Inactive),
            }),
            GFP_KERNEL,
        )?;
        let slots_init = KBox::init(pin_init::init_array_from_fn(|_| None), GFP_KERNEL)?;
        let vacated_pools_init = KBox::new(VacatedPoolHistory::new(), GFP_KERNEL)?;
        let stage_a_init = KBox::new(crate::sleep::StageAController::new(), GFP_KERNEL)?;
        let m5_thermal_init = KBox::new(M5ThermalState::new(), GFP_KERNEL)?;
        let agx_stats_init = KBox::new(
            AgxStats::new(
                !spec.is_tier3(),
                if spec.is_g17p_silicon() {
                    STATS_UTIL_PERIOD_TICKS_16MS
                } else {
                    STATS_UTIL_PERIOD_TICKS_8MS
                },
                if spec.is_g17p_silicon() {
                    STATS_UTIL_MAX_AGE_NS_16MS
                } else {
                    STATS_UTIL_MAX_AGE_NS_8MS
                },
            ),
            GFP_KERNEL,
        )?;
        let classic_power_init = KBox::new(
            ClassicPower {
                gov: Governor::new(power::FLOOR),
                clpc_busy: power::ClpcBusyShare::new(),
                sksm_clpc_deadline_ns: None,
                effective: 1,
                ready: false,
                cooling_load_active: false,
            },
            GFP_KERNEL,
        )?;
        let state_mhz = if spec.is_hal400() {
            let n = spec.m5.map_or(14, |b| (b.perf_state_count as usize + 1).min(14));
            Some(&crate::chip::J873_STATE_MHZ[..n])
        } else if spec.is_g17p_silicon() && spec.is_m5_family() {
            Some(&crate::chip::J700_STATE_MHZ[..11])
        } else if spec.is_m5_family() {
            let n = spec.m5.map_or(14, |b| (b.perf_state_count as usize + 1).min(14));
            Some(&crate::chip::M5_STATE_MHZ[..n])
        } else { None };
        let g18_sma_masks = crate::hal400::sma_masks_from_topology(
            &topo.core_masks, topo.num_clusters_total, topo.num_cores_per_cluster,
        );
        let g18_dir_lanes = crate::hal400::sma_dir_lanes(g18_sma_masks);
        let g18_cores_per_cluster = topo.num_cores_per_cluster;
        let pool_windows = crate::queue::sksm_pool_windows(spec, topo.num_clusters_total);
        let fw = Arc::pin_init(
            pin_init!(Self {
                raw_dev, spec, profile, uat, ledger,
                _cached_pool <- directory.read_only_file(c"cached_pool", view),
                debugfs_state, _debugfs_files: debugfs_files,
                pool, _sgx: sgx, _asc: asc, sgx_phys, sgx_base, sgx_size, asc_base, asc_size,
                mbox_pri, mbox_sec, rtk_pri: AtomicU64::new(0), rtk_sec: AtomicU64::new(0),
                rtk_users: AtomicU32::new(0), cookie_pri: AtomicU64::new(0),
                cookie_sec: AtomicU64::new(0),
                rtkit_iova_cursor: AtomicU64::new(if spec.is_tier3() {
                    TIER3_RTKIT_IOVA_BASE
                } else {
                    spec.fw_host_va_base + 0x4000_0000
                }),
                event_state_ptr: AtomicU64::new(0), event_ring_ptr: AtomicU64::new(0),
                sec_event_state_ptr: AtomicU64::new(0), sec_event_ring_ptr: AtomicU64::new(0),
                trace_state_ptr: AtomicU64::new(0), sec_trace_state_ptr: AtomicU64::new(0),
                stats_state_ptr: AtomicU64::new(0), sec_stats_state_ptr: AtomicU64::new(0),
                stats_draining: AtomicBool::new(false), last_report_drain_ns: AtomicU64::new(0),
                state_mhz,
                opp_mhz: [const { AtomicU32::new(0) }; STATS_STATE_CAP],
                opp_mhz_len: AtomicU32::new(0),
                pstate: FwPstate::new(),
                agx_stats <- new_spinlock_irq!(agx_stats_init),
                v26_temp_epoch_gen: AtomicU32::new(0),
                v26_temp_need_bump: AtomicBool::new(false),
                priv_cpu_ptr: AtomicU64::new(0),
                priv_gpu_va: AtomicU64::new(0), classic_sched_ctx_va: AtomicU64::new(0),
                sksm_zero_cpu: AtomicU64::new(0), sksm_csched_va: AtomicU64::new(0), sksm_qos,
                sksm_pp_cpu: AtomicU64::new(0), sksm_pb_cpu: AtomicU64::new(0),
                sksm_bundle_cpu: AtomicU64::new(0), sksm_policy_cpu: AtomicU64::new(0),
                m5_status_cfg_cpu: AtomicU64::new(0), m5_hist_seq: AtomicU32::new(0),
                m5_hist_gen: AtomicU32::new(0), m5_hist_period: AtomicU64::new(0),
                m5_hist_count: AtomicU64::new(0),
                clpc_ctx <- new_spinlock_irq!(None),
                clpc_set_lock <- new_mutex!(()),
                m5_effort <- new_spinlock_irq!(power::M5Effort::new()),
                m5_effort_fast: power::M5EffortFastpath::new(),
                clpc_raw: AtomicU64::new(0), clpc_poking: AtomicU32::new(0),
                clpc_effort_table: [const { AtomicU32::new(0) }; power::CLPC_EFFORT_TABLE_MAX],
                clpc_effort_count: AtomicU32::new(0),
                clpc_effort_base_bounded: AtomicBool::new(false),
                clpc_compute_only_until: AtomicU64::new(0),
                pmp_floor_busy <- new_spinlock_irq!(false),
                // Avoid staging the per-ASID arrays on the stack before pinning.
                feed: const { FeedDetector::new_gated(crate::fence::COMMAND_TIMESTAMP_HZ) },
                feed_qos: AtomicU64::new(0), feed_work: AtomicU64::new(0),
                rx_util_applied: AtomicI32::new(-1),
                wait_util_min, backlog_util_min,
                backlog_pool, sgx_2104: AtomicU32::new(sgx_2104_val),
                sgx_210c: AtomicU32::new(sgx_210c_val),
                g18_sma_masks,
                g18_dir_lanes,
                g18_cores_per_cluster,
                sksm_compute_active: AtomicBool::new(false),
                m5_gating_held: AtomicBool::new(false), shmem_ready: AtomicI32::new(0),
                crashed: AtomicI32::new(0), init_acked: AtomicBool::new(false),
                power_on_done: AtomicBool::new(false), healthy: AtomicBool::new(false),
                shutdown_done: AtomicBool::new(false), halted: AtomicBool::new(false),
                fault_count: AtomicU64::new(0),
                fault_banks: usize::from(spec.fault_banks).min(8),
                fw_event_log_budget: AtomicU32::new(16),
                fw_event_log_last_tick: AtomicU64::new(0), reset_gen: AtomicU64::new(0),
                classic_recovery_work: AtomicU64::new(0), classic_reclaim_work: AtomicU64::new(0),
                progress_watchdog: AtomicU64::new(0), wedged_work: AtomicU64::new(0),
                wedge_target <- new_mutex!(None),
                classic_power <- new_spinlock_irq!(classic_power_init),
                classic_cooling <- new_mutex!(ClassicCooling {
                    cooling: core::ptr::null_mut(),
                    zone_backstop: power::ZoneBackstop::new(),
                    last_cooling_ns: None,
                    last_cap_ns: None,
                    cached_cooling_level: 0,
                    cached_cap_level: 0,
                    cached_cap_max: 0,
                    force_sample: false,
                    long_poll_queued: false,
                }),
                classic_power_work: AtomicU64::new(0), classic_scrub_work: AtomicU64::new(0),
                idle_vms: SetOnce::new(),
                classic_waiter_work: AtomicU64::new(0),
                classic_power_steady: AtomicU64::new(0), classic_globals_cpu: AtomicU64::new(0),
                power_epoch: Instant::now(), classic_recovery_active: AtomicBool::new(false),
                tier3 <- new_spinlock_irq!(None), tier3_event_work: AtomicU64::new(0),
                tier3_recheck_timer: AtomicU64::new(0),
                classic_coalesce_timer: AtomicU64::new(0),
                classic_doorbell_work: AtomicU64::new(0),
                classic_doorbell_retry_mask: AtomicU32::new(0),
                classic_doorbell_retry_active: AtomicBool::new(false),
                classic_doorbell_lock <- new_mutex!(()),
                classic_coalesce_err: AtomicI32::new(0),
                tier3_recheck_step: AtomicU8::new(0),
                tier3_epilogue_tries: AtomicU8::new(0),
                tier3_open_queues: AtomicU32::new(0),
                tier3_parked <- ParkedVms::new(tier3_parked_list),
                kick_in_flight: AtomicU32::new(0), classic_last_fault_info: AtomicU64::new(0),
                classic_last_fault_addr: AtomicU64::new(0),
                classic_fault_read_deferred: AtomicBool::new(false),
                classic_auto_pm <- new_mutex!(ClassicAutoPm { enabled: false, holds: 0 }),
                classic_last_blamed_qid: AtomicI32::new(-1),
                classic_last_blamed_gen: AtomicU64::new(0),
                classic_last_fault_gen: AtomicU64::new(0), slot_reg_gen: AtomicU64::new(1),
                sksm_rt_worker: AtomicU64::new(0), sksm_event_work: AtomicU64::new(0),
                sksm_parked: AtomicBool::new(false), event_pass_work: AtomicU64::new(0),
                sksm_shrink_work: AtomicU64::new(0), sksm_scrub_work: AtomicU64::new(0),
                pressure_shrink: AtomicBool::new(false),
                channel_ack_work: AtomicU64::new(0),
                m5_idle_work: AtomicU64::new(0), m5_last_busy: AtomicU64::new(0),
                m5_thermal_work: AtomicU64::new(0), m5_thermal_armed: AtomicBool::new(false),
                m5_thermal_active: AtomicBool::new(false),
                m5_thermal_last_activity_ns: AtomicU64::new(0),
                m5_thermal <- new_mutex!(m5_thermal_init),
                render_release_pending: AtomicBool::new(false), sksm_pb_token: AtomicU64::new(1),
                sksm_pblock_cpu <- new_mutex!(sksm_pblock_cpu_init),
                sksm_queue_va: sksm_queue_va_init,
                init_store <- new_mutex!(None),
                classic_boot_graph <- new_mutex!(None),
                classic_base_bound <- new_mutex!(ScsBinding::NONE),
                classic_base_bound_ptr: AtomicU64::new(0),
                classic_base_has_replaced: AtomicBool::new(false),
                classic_comp_pipes <- new_mutex!(classic_comp_pipes_init),
                classic_producers <- new_spinlock_irq!(classic_producers_init),
                classic_render_pipes <- new_mutex!(classic_render_pipes_init),
                quarantined_classic_comp <- new_mutex!(quarantined_classic_comp_init),
                quarantined_classic_render <- new_mutex!(quarantined_classic_render_init),
                classic_quarantine_waiting: QuarantineWaiting::new(),
                classic_engine_track <- new_spinlock_irq!(classic_engine_track_init),
                classic_waiter_count: AtomicU32::new(0),
                classic_scs_bound <- new_mutex!(classic_scs_bound_init),
                progress,
                mesh_admission <- new_mutex!(Admission::new()),
                mesh_busy: AtomicBool::new(false),
                sksm_comp_graphs <- new_mutex!(sksm_comp_graphs_init),
                sksm_comp_scrub_asid: AtomicU32::new(0),
                killed_sched_pages <- new_mutex!(KilledSchedPages::new()),
                sksm_render_graphs <- new_mutex!(sksm_render_graphs_init),
                quarantined_sksm_comp <- new_mutex!(quarantined_sksm_comp_init),
                quarantined_sksm_render <- new_mutex!(quarantined_sksm_render_init),
                sksm_quarantine_waiting: QuarantineWaiting::new(),
                held_kills <- new_mutex!(KVec::new()),
                kill_beside_at: AtomicU64::new(0), sksm_queues: AtomicU32::new(0),
                first_graph_waits: AtomicU32::new(0),
                render_sibling_owners <- new_mutex!(KVec::new()),
                sksm_park_owners <- new_mutex!(KVec::new()),
                sksm_park_turn <- new_mutex!(()),
                sksm_target_arena <- new_mutex!(VaArena::new(
                    target_arena_start(spec.is_m5_family(), spec.is_g17p_silicon()),
                    target_arena_end(spec.is_m5_family(), spec.is_g17p_silicon()),
                )),
                sksm_pool_arenas <- new_mutex!([
                    VaArena::new(pool_windows[0].start, pool_windows[0].end),
                    VaArena::new(pool_windows[1].start, pool_windows[1].end),
                ]),
                sksm_tvb_queue <- new_spinlock_irq!(sksm_tvb_queue_init),
                vacated_pools <- new_spinlock_irq!(vacated_pools_init),
                classic_tx <- new_spinlock_irq!(classic_tx_init),
                classic_devctl_prod <- new_mutex!(1u32),
                classic_draws: AtomicU64::new(0), classic_computes: AtomicU64::new(0),
                classic_initbm_live,
                sksm_tx <- new_mutex!(sksm_tx_init),
                j813_last_fragment <- new_mutex!(0),
                sksm_last_retire_ns: AtomicU64::new(0),
                sksm_wedge <- new_mutex!(SksmWedgeTracker::new()),
                qids <- new_spinlock_irq!(QidPool {
                    bitmap: [0; 2],
                }),
                qid_ts: qid_ts_init,
                killed_cookies <- new_spinlock_irq!(killed_cookies_init),
                channel_acks <- new_spinlock_irq!(channel_acks_init),
                channel_ack_post <- new_mutex!(()),
                idle_fl <- new_spinlock_irq!(idle_fl_init),
                idle_fl_post <- new_mutex!(()),
                event7_logged: AtomicBool::new(false),
                slots <- new_spinlock_irq!(slots_init),
                active_slots: ActiveSlotMask::new(),
                aux_slot_aliases: AuxSlotAliases::new(),
                event_lock <- new_spinlock_irq!(()),
                comp_records_cpu: AtomicU64::new(0),
                comp_scan <- new_spinlock_irq!(CompScan::empty()),
                open_files: AtomicU32::new(0),
                stage_a <- new_mutex!(stage_a_init),
                stage_a_sram <- new_mutex!(None),
                stage_a_commit: AtomicU64::new(0), stage_a_saved_ps: AtomicU32::new(0),
                sleep_paused: AtomicBool::new(false), sleep_drained: AtomicBool::new(false),
                sleep_refused: AtomicBool::new(false), s2idle_paused: AtomicBool::new(false),
                sleep_epoch: AtomicU64::new(0),
                hib_state: AtomicU8::new(crate::sleep::HibState::Running as u8),
            }),
            GFP_KERNEL,
        )?;
        fw.render_sibling_owners.lock().reserve(SKSM_RENDER_GRAPH_SLOTS, GFP_KERNEL)?;
        fw.sksm_park_owners.lock().reserve(SKSM_QUEUE_LIMIT, GFP_KERNEL)?;
        let ctx = Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void;
        let put_ptr = |slot: &AtomicU64, p: *mut c_void| -> Result {
            if p.is_null() { return Err(ENOMEM); }
            store_ptr(slot, p);
            Ok(())
        };
        let add_work = |slot: &AtomicU64, cb| put_ptr(slot, shim::work_alloc(cb, ctx).cast());
        let add_dwork =
            |slot: &AtomicU64, cb| put_ptr(slot, shim::delayed_work_alloc(cb, ctx).cast());
        add_work(&fw.classic_recovery_work, classic_recovery_work_cb)?;
        add_work(&fw.wedged_work, report_wedged_work_cb)?;
        add_dwork(&fw.progress_watchdog, progress_watchdog_cb)?;
        add_dwork(&fw.classic_power_work, classic_power_work_cb)?;
        add_work(&fw.feed_work, feed_work_cb)?;
        store_ptr(&fw.feed_qos, shim::feed_qos_alloc(u32::from(spec.feed_floor_pct)));
        if spec.is_tier3() {
            add_work(&fw.tier3_event_work, tier3_event_work_cb)?;
            put_ptr(
                &fw.tier3_recheck_timer,
                shim::hrtimer_alloc(tier3_recheck_timer_cb, ctx).cast(),
            )?;
            fw.boot_tier3(topo, &fw._asc, &fw._sgx)?;
        } else if spec.is_classic() {
            add_work(&fw.classic_reclaim_work, classic_reclaim_work_cb)?;
            add_work(&fw.classic_doorbell_work, classic_doorbell_work_cb)?;
            add_dwork(&fw.classic_scrub_work, classic_scrub_work_cb)?;
            add_dwork(&fw.classic_waiter_work, classic_waiter_work_cb)?;
            put_ptr(
                &fw.classic_coalesce_timer,
                shim::hrtimer_alloc(classic_coalesce_timer_cb, ctx).cast(),
            )?;
            fw.boot_classic(topo, opp, &fw._asc)?;
        } else {
            let rtw = shim::rt_worker_alloc();
            put_ptr(&fw.sksm_rt_worker, rtw.cast())?;
            put_ptr(&fw.sksm_event_work, shim::work_alloc_rt(rtw, sksm_event_work_cb, ctx).cast())?;
            put_ptr(&fw.event_pass_work, shim::work_alloc_rt(rtw, event_pass_work_cb, ctx).cast())?;
            add_dwork(&fw.sksm_shrink_work, sksm_idle_shrink_work_cb)?;
            add_dwork(&fw.sksm_scrub_work, sksm_scrub_work_cb)?;
            add_dwork(&fw.channel_ack_work, channel_ack_work_cb)?;
            if spec.is_m5_family() {
                add_dwork(&fw.m5_idle_work, m5_gating_idle_work_cb)?;
                add_dwork(&fw.m5_thermal_work, m5_thermal_work_cb)?;
            }
            fw.boot_sksm(topo, opp, &fw._asc)?;
        }
        if fw.crashed.load(Ordering::Acquire) != 0 {
            fw.shutdown();
            return Err(EIO);
        }
        fw.healthy.store(true, Ordering::Release);
        #[cfg(CONFIG_APPLE_PMP_REPORT)]
        fw.request_pmp_agx();
        Ok(fw)
    }

    fn reserve_rtkit_iova(&self, size: usize) -> Result<u64> {
        let aligned = ((size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1)) as u64;
        let va = self.rtkit_iova_cursor.fetch_add(aligned + PAGE_SIZE as u64, Ordering::Relaxed);
        Ok(va)
    }

    #[inline(never)]
    fn alloc_and_init_classic(
        &self, topo: &Topology, opp: &OppTable,
    ) -> Result<KBox<OwnedInitData>> {
        if !initdata::validate_classic_fabric(self.spec, opp, topo.num_cores_total) {
            return Err(EOPNOTSUPP);
        }
        let p = self.profile;
        let cl = self.spec.classic_layout();
        let mut owned = new_owned_init_data(p)?;
        owned._objs.reserve(10, GFP_KERNEL)?;
        let wc = |size: usize, pte: u64| self.pool.alloc_raw_wc(size, pte, true);
        let push_buf = |objs: &mut KVec<FwObj>, obj: FwObj| -> Result<FwBuf> {
            let buf = obj.as_fw_buf();
            objs.push(obj, GFP_KERNEL)?;
            Ok(buf)
        };
        owned.data.root = push_buf(&mut owned._objs, wc(p.initdata_root_size, PTE_FW_SHARED_RW)?)?;
        owned.data.region_a = push_buf(&mut owned._objs, wc(0x4000, PTE_FW_SHARED_RW)?)?;
        owned.data.fwctl = push_buf(&mut owned._objs, wc(0x4000, PTE_FW_SHARED_RW)?)?;
        let log_idx = owned._objs.len();
        owned.data.log_buf =
            push_buf(&mut owned._objs, wc(initdata::CLASSIC_LOG_BUF_SIZE, PTE_FW_SHARED_RW)?)?;
        owned.data.bundle = push_buf(&mut owned._objs, wc(0x8000, PTE_FW_CACHED_RW)?)?;
        owned.data.priv_cluster = push_buf(
            &mut owned._objs,
            self.pool.alloc_raw_with(
                initdata::CLASSIC_PRIV_CLUSTER_SIZE, true, true, classic_priv_cluster_pte,
            )?,
        )?;
        owned.data.hwdata_b =
            push_buf(&mut owned._objs, wc(cl.power_alloc_bytes, PTE_FW_SHARED_RW)?)?;
        owned.data.policy = push_buf(&mut owned._objs, wc(0x4000, PTE_FW_SHARED_RW)?)?;
        owned.data.lower_uma = push_buf(&mut owned._objs, wc(0x8000, PTE_GPU_FW_SHARED_RW)?)?;
        owned.data.lower_param = push_buf(&mut owned._objs, wc(0x8000, PTE_GPU_FW_SHARED_RW)?)?;
        initdata::populate_mmio_regmap(
            self.spec, self.sgx_phys, Some(&self.uat),
            // SAFETY: each `InitData` buffer is its own allocation and this is its only live slice.
            unsafe { owned.data.bundle.as_mut_slice() },
        );
        initdata::populate_classic_bundle(
            self.spec, self.sgx_phys, Some(&self.uat), opp, topo.num_cores_total, &mut owned.data,
        );
        let ceiling = (opp.count.saturating_sub(1)).clamp(1, 10);
        self.store_opp_mhz(ceiling + 1, |i| if i == 0 { 0 } else { opp.freq_mhz[i] });
        for (i, obj) in owned._objs.iter().enumerate() {
            if i != log_idx { obj.clean_all(); }
        }
        Ok(owned)
    }

    #[inline(never)]
    fn populate_sksm_v26b123(
        &self, _topo: &Topology, cal_chip: &crate::chip::T6040Calibration, extra: &V26Buffers,
        data: &mut InitData,
    ) -> Result {
        struct V26PopulateScratch {
            cal: v26::V26b123Calibration,
            opps: [v26::V26b123Opp; v26::V26B123_RAW_OPPS],
            cs_opps: [v26::V26b123Opp; v26::V26B123_AUX_PERF_STATES],
            afr_opps: [v26::V26b123Opp; v26::V26B123_AUX_PERF_STATES],
            windows: [v26::V26b123Window; v26::T6040_REGISTER_WINDOWS.len()],
        }
        let V26Buffers {
            hwdata, power_cfg, power_state, aon, aux, fw_area, views,
            ..
        } = extra;
        // SAFETY: each buffer is a distinct, unpublished DMA allocation.
        unsafe {
            for buf in [&data.region_a, &data.fwctl, &data.bundle, &data.priv_cluster, &data.qos] {
                buf.as_mut_slice().fill(0);
            }
            for obj in core::iter::Iterator::chain([aux, fw_area].into_iter(), views) {
                core::slice::from_raw_parts_mut(obj.cpu, obj.size).fill(0);
            }
            let pb = data.pb_desc.as_mut_slice();
            pb.fill(0);
            put_u32(pb, 0x00, 0x1_9000);
            put_u32(pb, 0x04, 0x20);
            put_u32(pb, 0x10, 0x7_7000);
            put_u32(pb, 0x14, 0x80);
            put_u32(pb, 0x18, 0x17);
            put_u32(pb, 0x1c, 0x17);
            let pp = data.page_pool_desc.as_mut_slice();
            pp.fill(0);
            let page_list = |addr: u64| (0x4_0000u64 << 41) | (addr >> 7);
            put_u64(pp, 0x00, page_list(initdata::LOW_RENDER_PAGE_LIST));
            put_u64(pp, 0x08, 0x3d40_0000_3400);
            put_u64(pp, 0x10, 0x1d00);
            let c_pages: u64 = 21 * 0x100;
            put_u64(pp, 0x20, page_list(initdata::LOW_COMPUTE_POOL_PAGE_LIST));
            put_u64(pp, 0x28, c_pages << 33);
            put_u64(pp, 0x30, c_pages);
        }
        for (va, buf) in [
            (initdata::LOW_PB_DESCRIPTORS, &data.pb_desc),
            (initdata::LOW_PAGE_POOL_DESCRIPTORS, &data.page_pool_desc),
        ] { self.uat.map_lower_fw_pages(va, buf.pages(), PTE_GPU_SHARED_RW)?; }
        let profile = v26::v26b123_profile(cal_chip.clusters)?;
        let mut scratch = KBox::init(
            init!(V26PopulateScratch {
                cal: v26::V26b123Calibration {
                    states_a: cal_chip.states_a, states_b: cal_chip.states_b,
                    relative_a: cal_chip.relative_a, relative_b: cal_chip.relative_b,
                    sram_min_mv: cal_chip.sram_min_mv, leakage: cal_chip.leakage,
                    max_power_mw: cal_chip.max_power_mw, active_mcc_mask: cal_chip.active_mcc_mask,
                    aon_table: cal_chip.aon_table, clusters: cal_chip.clusters,
                },
                opps: [v26::V26b123Opp::default(); v26::V26B123_RAW_OPPS],
                cs_opps: [v26::V26b123Opp::default(); v26::V26B123_AUX_PERF_STATES],
                afr_opps: [v26::V26b123Opp::default(); v26::V26B123_AUX_PERF_STATES],
                windows: *profile.windows,
            }),
            GFP_KERNEL,
        )?;
        let V26PopulateScratch { cal, opps, cs_opps, afr_opps, windows } = &mut *scratch;
        for (i, slot) in opps.iter_mut().enumerate() {
            slot.freq_hz = u64::from(cal_chip.opp_freq_mhz[i]) * 1_000_000;
            for lane in 0..cal.clusters {
                slot.volt_uv[lane] = cal_chip.opp_volt_mv[i][lane] * 1000;
            }
            slot.cells = cal.clusters;
        }
        self.store_opp_mhz(v26::V26B123_PERF_STATES, |i| {
            if i == 0 { 0 } else { cal_chip.opp_freq_mhz[usize::from(cal_chip.states_a[i])] }
        });
        // Derive the active OPP effort table from the DT OPP table on SKSM 26B123 chips.
        // `clpc_effort_table()` derives eligibility and whether index 0 is an ultra-low
        // base rung (`base_bounded`) directly from the table's base-to-active spacing.
        let mut effort_table = [0u32; power::CLPC_EFFORT_TABLE_MAX];
        let (effort_count, base_bounded) = if self.spec.is_sksm_v26b123() {
            power::clpc_effort_table(
                &cal_chip.opp_freq_mhz,
                &cal_chip.states_a,
                1,
                &mut effort_table,
            )
        } else {
            (0, false)
        };
        for (slot, &val) in self.clpc_effort_table.iter().zip(effort_table.iter()) {
            slot.store(val, Ordering::Relaxed);
        }
        self.clpc_effort_base_bounded
            .store(base_bounded, Ordering::Relaxed);
        self.clpc_effort_count
            .store(effort_count as u32, Ordering::Release);
        self.classic_power
            .lock()
            .clpc_busy
            .set_idle_reset_below_top(effort_count != 0);
        let fill_aux = |out: &mut [v26::V26b123Opp], freq: &[u32], volt: &[u32]| {
            for (i, slot) in out.iter_mut().enumerate() {
                slot.freq_hz = u64::from(freq[i]) * 1_000_000;
                slot.volt_uv[0] = volt[i] * 1000;
                slot.cells = 1;
            }
        };
        let cs = &mut cs_opps[..cal_chip.cs_count];
        let afr = &mut afr_opps[..cal_chip.afr_count];
        fill_aux(cs, &cal_chip.cs_freq_mhz, &cal_chip.cs_volt_mv);
        fill_aux(afr, &cal_chip.afr_freq_mhz, &cal_chip.afr_volt_mv);
        let sgx_phys = if self.sgx_phys != 0 { self.sgx_phys } else { self.spec.default_sgx_phys };
        cal.apply_mcc(windows, sgx_phys)?;
        let gptbat_va = windows.iter()
            .find(|w| w.phys == v26::GPTBAT_PHYS && w.size >= v26::GPTBAT_SIZE).ok_or(EINVAL)?.va;
        // SAFETY: `hwdata` is an exclusive `V26B123_HWDATA_ALLOC_SIZE` DMA allocation.
        let hw_buf = unsafe { core::slice::from_raw_parts_mut(hwdata.cpu, hwdata.size) };
        v26::populate_v26b123_register_table(
            hw_buf, windows, sgx_phys,
            |va, phys, span, flags| {
                let attrs = if flags != 0 { PTE_FW_MMIO_RW } else { PTE_FW_MMIO_RO };
                self.uat.map_kernel_fw_range(va - self.spec.ttb1_base, phys, span, attrs)
            },
        )?;
        v26::populate_v26b123_hwdata(
            hw_buf,
            &v26::V26b123HwDataArgs {
                chip_id: self.spec.chip_id, active_cores: cal_chip.core_mask.count_ones(),
                opps, cs_opps: Some(cs), afr_opps: afr, cal,
                perf_a_replicate_lanes: false, gptbat_va, gptbat_size: v26::GPTBAT_SIZE,
                completion_low: initdata::LOW_COMPLETION_RINGS,
                completion_high: [data.comp_ring0.gpu_va, data.comp_ring1.gpu_va],
                qos_va: data.qos.gpu_va, auxiliary_va: aux.gpu_va, relative_words: None,
                legacy_hw_overlay: &[], overrides: profile.hwdata_overrides,
            },
        )?;
        let config_va = data.priv_cluster.gpu_va + v26::CONFIG_OFF as u64;
        // SAFETY: plain kernel entropy helper.
        let startup_word = unsafe { bindings::get_random_u32() };
        let loader_aon = cal_chip.aon_table.as_ref().map(v26::v26b123_aon_sensors_from_table);
        let aon_sensors: &[v26::V26b123AonSensor] = match &loader_aon {
            Some(rows) => rows.as_slice(),
            None => profile.aon_sensors,
        };
        // SAFETY: each `FwObj` below is an exclusive DMA allocation.
        unsafe {
            v26::populate_v26b123_aon_table(
                core::slice::from_raw_parts_mut(aon.cpu, aon.size), aon_sensors,
            )?;
            v26::populate_v26b123_power_config(
                core::slice::from_raw_parts_mut(power_cfg.cpu, power_cfg.size),
                &v26::V26b123PowerConfigArgs {
                    config_va, aon_va: aon.gpu_va, startup_word, max_power_mw: cal.max_power_mw,
                    leakage: &cal.leakage, legacy_power_overlay: profile.power_overlay,
                },
            )?;
            v26::populate_v26b123_power_state(
                core::slice::from_raw_parts_mut(power_state.cpu, power_state.size),
                cal.max_power_mw, profile.power_state_overrides,
            )?;
            v26::populate_v26b123_region_c(
                data.policy.as_mut_slice(), profile.region_c, cal.max_power_mw,
            )?;
            let priv_buf = data.priv_cluster.as_mut_slice();
            put_u32(priv_buf, v26::STATUS_A_OFF + 0x04, 1);
            put_u32(priv_buf, v26::STATUS_B_OFF + 0x04, 1);
            put_u32(priv_buf, v26::CONFIG_TEMP_GEN_OFF, 1);
            put_u64(priv_buf, v26::STATUS_B_OFF + v26::STATUS_B_FWCTL_STATE_OFF, data.fwctl.gpu_va);
            put_u64(
                priv_buf, v26::STATUS_B_OFF + v26::STATUS_B_FWCTL_RING_OFF,
                data.fwctl.gpu_va + v26::FWCTL_RING_OFF,
            );
            let bundle_buf = data.bundle.as_mut_slice();
            let main_va = data.bundle.gpu_va + v26::MAIN_CONFIG_OFF as u64;
            let status_a_va = data.priv_cluster.gpu_va + v26::STATUS_A_OFF as u64;
            let status_b_va = data.priv_cluster.gpu_va + v26::STATUS_B_OFF as u64;
            v26::populate_v26b123_main_config(
                &mut bundle_buf[v26::MAIN_CONFIG_OFF..v26::MAIN_CONFIG_OFF + v26::MAIN_CONFIG_SIZE],
                &v26::V26b123MainConfigArgs {
                    hw_data_va: hwdata.gpu_va, main_config_va: main_va,
                    state_grid_va: data.priv_cluster.gpu_va, status_a_va,
                    work_rings_va: data.bundle.gpu_va + v26::WORK_RINGS_OFF as u64,
                    view_va: core::array::from_fn(|i| views[i].gpu_va),
                    firmware_area_va: [fw_area.gpu_va; 2], zero_page_va: data.zero_page.gpu_va,
                    pb_descriptors_low_va: initdata::LOW_PB_DESCRIPTORS,
                    pb_descriptors_va: data.pb_desc.gpu_va,
                    page_pool_descriptors_low_va: initdata::LOW_PAGE_POOL_DESCRIPTORS,
                    page_pool_descriptors_va: data.page_pool_desc.gpu_va,
                    power_config_va: power_cfg.gpu_va,
                },
            )?;
            v26::populate_v26b123_merged_root(
                data.root.as_mut_slice(),
                &v26::V26b123MergedRootArgs {
                    region_a_va: data.region_a.gpu_va, main_config_va: main_va,
                    region_c_va: data.policy.gpu_va, status_a_va, status_b_va,
                    power_state_va: power_state.gpu_va, config_va,
                    uat_ias: self.spec.uat_ias_bits, uat_oas: self.spec.uat_oas_bits,
                },
            )?;
        }
        let grid = data.priv_cluster.cpu;
        let bundle = data.bundle.cpu;
        // SAFETY: the v26 offsets lie in the private cluster and bundle allocated below.
        unsafe {
            for ch in 0..data.work_states.len() {
                data.work_states[ch] = grid.add(v26::v26b123_work_state_offset(ch)).cast();
                data.work_rings[ch] = bundle.add(v26::v26b123_work_ring_offset(ch)).cast();
            }
            data.pri_ctrl_state = grid.add(v26::V26B123_CONTROL_STATE_OFF).cast();
            data.pri_devctl_ring = bundle.add(v26::DEVCTL_RING_OFF).cast();
            let status = grid.add(v26::STATUS_A_OFF);
            data.event_state = status.add(0x40).cast();
            data.event_ring = status.add(0x2c0).cast();
            data.ready_ctrl_word = status.add(0x14).cast();
        }
        Ok(())
    }

    #[inline(never)]
    fn alloc_and_init_sksm(
        &self, topo: &Topology, opp: &OppTable, preboot_lower: Option<FwObj>,
    ) -> Result<KBox<OwnedInitData>> {
        let p = self.profile;
        let (bundle_size, priv_size, cal) = if self.spec.is_sksm_v26b123() {
            let cal = opp.t6040_cal.as_deref().ok_or(EINVAL)?;
            (v26::V26B123_BUNDLE_SIZE, v26::V26B123_PRIV_CLUSTER_SIZE, Some(cal))
        } else { (0x34000, 0x180000, None) };
        let is_m5 = cal.is_none() && self.spec.is_m5_family();
        let mut owned = new_owned_init_data(p)?;
        owned._objs.reserve(18, GFP_KERNEL)?;
        if let Some(lower) = preboot_lower {
            owned._objs.push(lower, GFP_KERNEL)?;
        }
        let wc = |size| self.pool.alloc_raw_wc(size, PTE_FW_SHARED_RW, true);
        let page = || wc(0x4000);
        let push_buf = |objs: &mut KVec<FwObj>, obj: FwObj| -> Result<FwBuf> {
            let buf = obj.as_fw_buf();
            objs.push(obj, GFP_KERNEL)?;
            Ok(buf)
        };
        owned.data.root = push_buf(&mut owned._objs, wc(p.initdata_root_size)?)?;
        owned.data.region_a = push_buf(&mut owned._objs, page()?)?;
        owned.data.fwctl = push_buf(&mut owned._objs, page()?)?;
        owned.data.log_buf =
            push_buf(&mut owned._objs, self.pool.alloc(0x10000, PTE_FW_SHARED_RW)?)?;
        let (bundle_pte, completion_pte) = sksm_ring_ptes(self.spec);
        let bundle_idx = owned._objs.len();
        let bundle_obj = if is_m5 {
            self.pool.alloc(bundle_size, bundle_pte)?
        } else { self.pool.alloc_raw_wc(bundle_size, bundle_pte, true)? };
        owned.data.bundle = push_buf(&mut owned._objs, bundle_obj)?;
        owned.bundle_idx = Some(bundle_idx);
        if is_m5 {
            let rings_idx = owned._objs.len();
            let rings_obj = self.pool.alloc_raw_wc(
                initdata::SKSM_RINGS_SIZE, sksm_work_ring_pte(self.spec), true,
            )?;
            owned.data.sksm_rings = push_buf(&mut owned._objs, rings_obj)?;
            owned.sksm_rings_idx = Some(rings_idx);
        }
        owned.data.priv_cluster = push_buf(&mut owned._objs, wc(priv_size)?)?;
        let mut clean_indices = [usize::MAX; 7];
        let mut clean_len = 0usize;
        let mut mark_clean = |idx: usize| {
            if clean_len < clean_indices.len() {
                clean_indices[clean_len] = idx;
                clean_len += 1;
            }
        };
        if is_m5 { mark_clean(bundle_idx); }
        if cal.is_some() {
            let fw_wc = |size| self.pool.alloc_raw_wc(size, PTE_FW_CACHED_RW, true);
            let fw_page = || fw_wc(0x4000);
            let mut views = KVec::with_capacity(5, GFP_KERNEL)?;
            for _ in 0..5 { views.push(fw_page()?, GFP_KERNEL)?; }
            owned._v26 = Some(KBox::try_init(
                try_init!(V26Buffers {
                    hwdata: fw_wc(v26::V26B123_HWDATA_ALLOC_SIZE)?,
                    power_cfg: wc(v26::V26B123_POWER_CONFIG_ALLOC_SIZE)?,
                    power_state: wc(v26::V26B123_POWER_STATE_ALLOC_SIZE)?, policy: page()?,
                    aon: fw_page()?, aux: fw_page()?, fw_area: fw_page()?,
                    views,
                }? Error),
                GFP_KERNEL,
            )?);
            if let Some(v) = owned._v26.as_deref() {
                owned.data.policy = v.policy.as_fw_buf();
            }
        } else {
            mark_clean(owned._objs.len());
            owned.data.policy =
                push_buf(&mut owned._objs, self.pool.alloc(0x4000, PTE_FW_SHARED_RW)?)?;
        }
        owned.data.qos = push_buf(&mut owned._objs, page()?)?;
        mark_clean(owned._objs.len());
        owned.data.zero_page =
            push_buf(&mut owned._objs, self.pool.alloc(PAGE_SIZE, PTE_GPU_FW_SHARED_RW)?)?;
        let compute_sched = self.pool.alloc(PAGE_SIZE, PTE_FW_SHARED_RW)?;
        // SAFETY: `compute_sched.cpu` is a 16 KiB coherent DMA allocation.
        unsafe {
            let cs = core::slice::from_raw_parts_mut(compute_sched.cpu, 0x40);
            cs.fill(0);
            put_u64(cs, 0x00, 0x0000_0100_0000_ffff);
            put_u64(cs, 0x20, 0x0002_0000_0000_0000);
            put_u64(cs, 0x30, 0x0000_0000_ff00_0000);
        }
        let compute_sched_gpu_va = compute_sched.gpu_va;
        mark_clean(owned._objs.len());
        owned._objs.push(compute_sched, GFP_KERNEL)?;
        let desc = || { self.pool.alloc_raw_wc(PAGE_SIZE, PTE_GPU_FW_SHARED_RW, true) };
        owned.data.pb_desc = push_buf(&mut owned._objs, desc()?)?;
        let pp_obj = if self.spec.is_hal400() {
            self.pool.alloc_raw_wc(0x8000, PTE_GPU_FW_SHARED_RW, true)?
        } else {
            desc()?
        };
        owned.data.page_pool_desc = push_buf(&mut owned._objs, pp_obj)?;
        let alloc_ring = |low_va, size| -> Result<FwObj> {
            let mut ring = self.pool.alloc(size, completion_pte)?;
            if !is_m5 {
                self.uat.map_lower_fw_pages(low_va, &ring.pages, PTE_GPU_SHARED_RW)?;
                ring.lower_va = low_va;
            }
            Ok(ring)
        };
        let [low0, low1] = initdata::LOW_COMPLETION_RINGS;
        let ring0_idx = owned._objs.len();
        mark_clean(ring0_idx);
        owned.data.comp_ring0 =
            push_buf(&mut owned._objs, alloc_ring(low0, if is_m5 { 0xa0000 } else { 0x24000 })?)?;
        owned.comp_ring0_idx = Some(ring0_idx);
        let ring1_idx = owned._objs.len();
        mark_clean(ring1_idx);
        owned.data.comp_ring1 =
            push_buf(&mut owned._objs, alloc_ring(low1, if is_m5 { PAGE_SIZE } else { 0x24000 })?)?;
        owned.comp_ring1_idx = Some(ring1_idx);
        if is_m5 {
            mark_clean(owned._objs.len());
            owned.data.lower_uma =
                push_buf(&mut owned._objs, self.pool.alloc(PAGE_SIZE, PTE_GPU_FW_SHARED_RW)?)?;
        }
        {
            let owned_ref = &mut *owned;
            if let (Some(cal), Some(extra)) = (cal, owned_ref._v26.as_deref()) {
                self.populate_sksm_v26b123(topo, cal, extra, &mut owned_ref.data)?;
            } else {
                initdata::populate_mmio_regmap(
                    self.spec, self.sgx_phys, Some(&self.uat),
                    // SAFETY: the unpublished bundle has no other live slice.
                    unsafe { owned_ref.data.bundle.as_mut_slice() },
                );
                initdata::populate_sksm_bundle(
                    self.spec, topo, Some(&self.uat), opp, &mut owned_ref.data,
                );
            }
        }
        for &idx in &clean_indices[..clean_len] {
            if let Some(obj) = owned._objs.get(idx) { obj.clean_all(); }
        }
        store_ptr(&self.sksm_zero_cpu, owned.data.zero_page.cpu);
        let seen = KVec::from_elem(0u64, COMP_RECORDS, GFP_KERNEL)?;
        *self.comp_scan.lock() = CompScan { seen, ..CompScan::empty() };
        store_ptr(&self.comp_records_cpu, owned.data.comp_ring0.cpu);
        self.sksm_csched_va.store(compute_sched_gpu_va, Ordering::Release);
        self.sksm_qos.set_table(owned.data.qos.cpu);
        store_ptr(&self.sksm_pp_cpu, owned.data.page_pool_desc.cpu);
        store_ptr(&self.sksm_pb_cpu, owned.data.pb_desc.cpu);
        store_ptr(&self.sksm_bundle_cpu, owned.data.bundle.cpu);
        store_ptr(&self.sksm_policy_cpu, owned.data.policy.cpu);
        if is_m5 && !self.spec.is_j813_forms() {
            // SAFETY: `priv_cluster` is `0x180000` bytes; M5 `status_config` starts at `0x00ea80`.
            store_ptr(
                &self.m5_status_cfg_cpu,
                unsafe { owned.data.priv_cluster.cpu.add(0x00ea80) },
            );
            self.m5_hist_seq.store(0, Ordering::Release);
        }
        let status_cfg = if is_m5 && !owned.data.priv_cluster.cpu.is_null()
            && owned.data.priv_cluster.size >= 0x00ea80 + 0x790
        {
            // SAFETY: bounds checked above against `priv_cluster.size`.
            (unsafe { owned.data.priv_cluster.cpu.add(0x00ea80).cast_const() }, 0x790usize)
        } else {
            (core::ptr::null(), 0)
        };
        let hw_data_len = if is_m5 { 0x2850usize } else { owned.data.bundle.size };
        self.debugfs_state.attach(
            owned.data.log_buf, true, owned.data.bundle, hw_data_len,
            owned.data.policy, owned._v26.is_none(), status_cfg,
        );
        {
            let mut tx = self.sksm_tx.lock();
            tx.work_states = owned.data.work_states;
            tx.work_rings = owned.data.work_rings;
            if owned._v26.is_some() {
                tx.work_prod = [0; 12];
                tx.work_reserved = [0; 12];
                tx.devctl_prod = 0;
                tx.devctl_posted = 0;
            }
        }
        Ok(owned)
    }

    pub(super) fn init_rtkit_instance(
        &self, mbox_idx: i32, is_secondary: bool, classic: bool,
    ) -> Result<*mut bindings::apple_rtkit> {
        let cookie = KBox::new(
            RtkitCookie { fw: core::ptr::from_ref::<Self>(self), is_secondary }, GFP_KERNEL,
        )?;
        let cookie_raw = KBox::into_raw(cookie);
        let ops = if classic { &CLASSIC_RTKIT_OPS } else { &SKSM_RTKIT_OPS };
        // SAFETY: `raw_dev`, `cookie_raw`, and static `ops` remain valid until `apple_rtkit_free`.
        let rtk = unsafe {
            bindings::apple_rtkit_init(
                self.raw_dev, cookie_raw.cast::<c_void>(), core::ptr::null(), mbox_idx, ops,
            )
        };
        if rtk.is_null() || (rtk as isize) < 0 && (rtk as isize) >= -4095 {
            // SAFETY: reclaim cookie on init error.
            let _ = unsafe { KBox::from_raw(cookie_raw) };
            return Err(EIO);
        }
        if is_secondary {
            self.cookie_sec.store(cookie_raw as u64, Ordering::Release);
            self.rtk_sec.store(rtk as u64, Ordering::Release);
        } else {
            self.cookie_pri.store(cookie_raw as u64, Ordering::Release);
            self.rtk_pri.store(rtk as u64, Ordering::Release);
        }
        Ok(rtk)
    }

    fn classic_enable_axi2af(&self) {
        if !self.spec.has_flag(CHIP_F_AXI2AF) || self.sgx_size <= 0x0100_0108 { return; }
        for off in [regs::SGX_G16_AXI2AF_0, regs::SGX_G16_AXI2AF_1] {
            self.sgx_rmw32(off, 0, 1, false);
        }
        shim::dsb_sy();
    }

    fn classic_publish_host_block(&self) {
        const G16G_OFFS: [usize; 13] = [
            0x00, 0x20, 0x40, 0x08, 0x28, 0x48, 0x10, 0x30, 0x50, 0x18, 0x38, 0x58, 0x60,
        ];
        const G15S_OFFS: [usize; 3] = [0x00, 0x1808, 0x3010];
        if self.sgx_base.is_null() || self.sgx_size <= 0x00d6_40c4 { return; }
        let is_mc_hb = matches!(self.spec.host_block, HostBlockMode::MultiCluster3);
        let offs: &[usize] = if is_mc_hb { &G15S_OFFS } else { &G16G_OFFS };
        for &o in offs {
            // SAFETY: bounds checked above.
            unsafe {
                let p = self.sgx_base.add(regs::SGX_SCRATCH_BASE + o).cast::<u32>();
                let _ = core::ptr::read_volatile(p);
                core::ptr::write_volatile(p, 0);
            }
        }
        if !is_mc_hb {
            // SAFETY: bounds checked above.
            unsafe {
                let _ = core::ptr::read_volatile(
                    self.sgx_base.add(regs::SGX_SCRATCH_STATUS).cast::<u32>(),
                );
                let r = self.sgx_base.add(regs::SGX_SCRATCH_READY).cast::<u32>();
                let _ = core::ptr::read_volatile(r);
                core::ptr::write_volatile(r, 1);
            }
        }
        shim::dsb_sy();
    }

    /// Publishes the device-control generation. Under [`PoweredAccess::AutoPmHold`], once
    /// automatic PM is on, the GPU is held powered for the write, and `EAGAIN` while it is off
    /// (stock g16/boot.rs `set_generation`). Before that the bootloader's PMGR state keeps the
    /// GPU powered. Process context.
    fn classic_set_generation(&self, gen: u32) -> Result {
        if matches!(self.spec.host_block, HostBlockMode::MultiCluster3) { return Ok(()); }
        if self.sgx_base.is_null() || self.sgx_size <= 0x00d6_0004 { return Ok(()); }
        let write = || {
            // SAFETY: bounds checked above.
            unsafe {
                core::ptr::write_volatile(
                    self.sgx_base.add(regs::SGX_SCRATCH_BASE).cast::<u32>(), gen,
                );
            }
            shim::dsb_sy();
        };
        if self.spec.powered_access() != PoweredAccess::AutoPmHold
            || !self.classic_auto_pm.lock().enabled
        {
            write();
            return Ok(());
        }
        read_while_powered(|| self.gpu_pstate(), || self.hold_auto_pm(), write).ok_or(EAGAIN)
    }

    fn boot_classic(&self, topo: &Topology, opp: &OppTable, asc: &IoRegion) -> Result {
        let is_ring_hdr = self.spec.has_classic_ring_header_tx();
        let capture = self.stage_a_mmio_supported()
            && crate::sleep::FabricSnapshot::supported(self.spec, self.sgx_size)
            && shim::g16_hold_for_snapshot(self.raw_dev).is_ok();
        self.classic_enable_axi2af();
        if capture {
            self.stage_a.lock().fabric =
                crate::sleep::FabricSnapshot::capture(self.spec, self.sgx_size, |off| {
                    // SAFETY: capture checks the complete window in the live SGX mapping.
                    unsafe { bindings::readl(self.sgx_base.add(off).cast()) }
                });
        }
        let rtk = self.init_rtkit_instance(0, false, true)?;
        let owned = self.alloc_and_init_classic(topo, opp)?;
        let (root_va, log_va, log_sz) =
            (owned.data.root.gpu_va, owned.data.log_buf.gpu_va, owned.data.log_buf.size);
        let (ctrl_state, devctl_ring, ready_word) = (
            owned.data.pri_ctrl_state, owned.data.pri_devctl_ring, owned.data.ready_ctrl_word,
        );
        self.publish_init_ptrs(&owned.data);
        // SAFETY: `priv_cluster` is `CLASSIC_PRIV_CLUSTER_SIZE` (0x100000) B; stats state at +0xc0.
        store_ptr(&self.stats_state_ptr, unsafe { owned.data.priv_cluster.cpu.add(0x00c0) });
        self.reset_statistics();
        self.debugfs_state.attach(
            owned.data.log_buf, false, owned.data.bundle, owned.data.bundle.size,
            owned.data.policy, false, (core::ptr::null(), 0),
        );
        *self.init_store.lock() = Some(owned);
        self.uat.pre_run_ppl_bootstrap();
        /* Assert ASC_CPU_RUN AFTER apple_rtkit_init & PPL handoff publish */
        // SAFETY: `rtk` is live.
        unsafe { bindings::apple_rtkit_set_recv_enabled(rtk, true) };
        if asc.size >= (regs::ASC_CPU_CONTROL + 4) as u64 {
            let v = asc.read32(regs::ASC_CPU_CONTROL);
            asc.write32(regs::ASC_CPU_CONTROL, v | regs::ASC_CPU_RUN);
            shim::dsb_sy();
        }
        if let Err(e) = self.uat.await_ppl_magic() {
            if let Some(dev) = self.dev().filter(|_| asc.size >= (regs::ASC_CPU_STATUS + 4) as u64)
            {
                dev_warn!(
                    dev, "PPL handshake timed out (asc_ctl={:#x} asc_st={:#x})\n",
                    asc.read32(regs::ASC_CPU_CONTROL), asc.read32(regs::ASC_CPU_STATUS),
                );
            }
            return Err(e);
        }
        let log_msg = (0x9u64 << 52) | ((((log_sz >> 12) as u64) & 0xff) << 44)
            | (log_va & FW_ADDR_LOW44_MASK);
        shim::rtkit_boot_with_log(rtk, log_msg, &self.shmem_ready, &self.crashed)?;
        self.classic_publish_host_block();
        // SAFETY: `rtk` is live.
        unsafe {
            to_result(bindings::apple_rtkit_start_ep(rtk, regs::EP_FIRMWARE))?;
            to_result(bindings::apple_rtkit_start_ep(rtk, regs::EP_DOORBELL))?;
            rtkit_send(rtk, regs::EP_FIRMWARE, regs::rtkit_msg_initdata(root_va))?;
        }
        let (init_db, recv_db) = if is_ring_hdr {
            (regs::RTKIT_DB_DEVCTL_27_2, regs::RTKIT_DB_G15S_RECV)
        } else { (regs::RTKIT_DB_DEVCTL_INIT, regs::RTKIT_DB_G16G_RECV) };
        self.classic_set_generation(1)?;
        self.send_classic_devctl_doorbell(rtk, init_db)?;
        self.wait_classic_devctl(ctrl_state, ready_word, 1, true)?;
        self.submit_classic_devctl_rec(
            rtk, ctrl_state, devctl_ring, abi::DEVCTL_IMPORT_GLOBALS, 0,
        )?;
        let allow_idle = self.spec.idle_power_off();
        self.classic_write_globals(&[(0x30, u32::from(allow_idle))]);
        self.submit_classic_devctl_rec(
            rtk, ctrl_state, devctl_ring, abi::DEVCTL_IDLE_POWER_OFF, u32::from(allow_idle),
        )?;
        self.send_classic_devctl_doorbell(rtk, recv_db)?;
        for _ in 0..20 {
            if self.crashed.load(Ordering::Acquire) != 0 { return Err(EIO); }
            fsleep(Delta::from_micros(1000));
        }
        self.register_classic_context(self.spec.is_classic_g15())?;
        let top = power::top_of(opp.count as u32);
        if let Some(owned) = self.init_store.lock().as_ref() {
            if !owned.data.policy.cpu.is_null() && owned.data.policy.size >= 0x100 {
                store_ptr(&self.classic_globals_cpu, owned.data.policy.cpu);
            }
        }
        {
            let mut p = self.classic_power.lock();
            p.gov = Governor::new(top);
            let _ = self.feed.take_clpc_exec();
            p.clpc_busy.clear_active();
            p.ready = true;
        }
        if allow_idle {
            self.enable_auto_pm();
        }
        if let Some(dev) = self.dev() {
            dev_info!(dev,
                "Classic 27.2 p-state governed from S{} to S{} ({} to {} MHz), S1 until the first work\n",
                power::FLOOR, top, opp.freq_mhz[power::FLOOR as usize], opp.freq_mhz[top as usize],
            );
        }
        Ok(())
    }

    fn classic_write_globals(&self, words: &[(usize, u32)]) {
        let store = self.init_store.lock();
        let Some(ref owned) = *store else { return; };
        let glob = owned.data.policy;
        if glob.cpu.is_null() { return; }
        for &(off, val) in words {
            if off + 4 > glob.size { continue; }
            // SAFETY: `policy` (`globals`) is a live coherent DMA buffer of `size` bytes.
            unsafe {
                core::ptr::write_volatile(glob.cpu.add(off).cast::<u32>(), val.to_le());
                shim::clean_range(glob.cpu.add(off & !63), 64);
            }
        }
        shim::dsb_sy();
    }

    fn register_classic_context(&self, is_g15s: bool) -> Result {
        // Page 0 holds the device-lifetime ASC-cached sched_ctx (0x443, WB); pages 1..4 stay
        // uncached (0x44b) for the one-shot registration queue and boot poll.
        let reg = self.pool.alloc_raw_with(0x10000, false, true, classic_boot_reg_pte)?;
        let base_va = reg.gpu_va;
        let sched_ctx_va = base_va;
        let qstate_va = base_va + 0x4100;
        let job_list_va = base_va + 0x4200;
        let zero_va = base_va + 0x4300;
        let barrier_va = base_va + 0x4400;
        let ring_va = base_va + 0x4800;
        let qinfo_va = base_va + 0x6000;
        // SAFETY: `reg.cpu` is a 64 KiB coherent DMA allocation.
        unsafe {
            let buf = core::slice::from_raw_parts_mut(reg.cpu, 0x10000);
            buf.fill(0);
            crate::cmd::encode_classic_sched_ctx(&mut buf[0x0000..0x0038]);
            put_u32(buf, 0x4100 + 0x50, 256); /* qstate.CAP */
            put_u64(buf, 0x4200 + 0x08, job_list_va); /* job_list.SELF */
            put_u32(buf, 0x4400, 4); /* BARRIER op */
            put_u64(buf, 0x4400 + 0x04, zero_va);
            put_u64(buf, 0x4400 + 0x0c, zero_va);
            put_u32(buf, 0x4400 + 0x20, 0x80);
            put_u64(buf, 0x4800, barrier_va); /* ring[0] */
            crate::cmd::encode_classic_qinfo(
                &mut buf[0x6000..0x6000 + 0x24c0], is_g15s, qstate_va, ring_va, job_list_va,
                qinfo_va, sched_ctx_va,
            );
        }
        reg.clean_all();
        // SAFETY: `reg.cpu` is valid; publish qstate.WRITE = 1 after ring[0].
        unsafe {
            core::ptr::write_volatile(reg.cpu.add(0x4100 + 0x40).cast::<u32>(), 1u32.to_le());
        }
        reg.clean_range(0x4100, 0x60);
        let mut room = self.reserve_room(SubmitRing::Classic(0), 1)?;
        self.submit_classic_work(&mut room, qinfo_va, 1, 0, true)?;
        let mut ctx_word = 0u32;
        self.poll_boot(2000, 1000, || {
            self.drain_events_hardirq();
            shim::flush_inval_range(reg.cpu, 0x40);
            // SAFETY: `reg.cpu` covers sched_ctx (+0x0000) and qstate (+0x4100).
            let (ctx, qread) = unsafe {
                shim::flush_inval_range(reg.cpu.add(0x4100), 0x60);
                (rd_u32(reg.cpu), rd_u32(reg.cpu.add(0x4130)))
            };
            ctx_word = ctx;
            (ctx & 0xff) != 0xff && ((ctx >> 8) & 0xff) != 0xff
                && ((ctx >> 16) & 0xff) == 4 && qread == 1
        })?;
        self.classic_sched_ctx_va.store(sched_ctx_va, Ordering::Release);
        *self.classic_boot_graph.lock() = Some(reg);
        if let Some(dev) = self.dev() {
            dev_info!(
                dev, "Classic 27.2 scheduler context registered (sched_ctx={:#x}, state={:#x})\n",
                sched_ctx_va, ctx_word,
            );
        }
        Ok(())
    }

    pub(super) fn submit_classic_devctl_rec(
        &self, rtk: *mut bindings::apple_rtkit, ctrl_state: *mut FwRingState,
        devctl_ring: *mut FwDevctlRec, opcode: u32, arg0: u32,
    ) -> Result {
        if devctl_ring.is_null() || ctrl_state.is_null() { return Ok(()); }
        let target = {
            let mut devctl_prod = self.classic_devctl_prod.lock();
            let slot = (*devctl_prod & 0xff) as usize;
            let next = devctl_prod.wrapping_add(1);
            // SAFETY: `slot < 256` inside 256-slot devctl ring.
            unsafe {
                let rec = devctl_ring.add(slot);
                core::ptr::write_bytes(rec, 0, 1);
                core::ptr::write_volatile(&raw mut (*rec).opcode, opcode.to_le());
                core::ptr::write_volatile(&raw mut (*rec).arg0, arg0.to_le());
                shim::clean_range(rec.cast::<u8>(), core::mem::size_of::<FwDevctlRec>());
            }
            // Nothing is posted without the generation: the record stays behind the producer.
            self.classic_set_generation(next)?;
            *devctl_prod = next;
            // SAFETY: `ctrl_state` is the live devctl ring state.
            unsafe {
                core::ptr::write_volatile(&raw mut (*ctrl_state).producer, next.to_le());
                shim::clean_range(ctrl_state.cast::<u8>(), core::mem::size_of::<FwRingState>());
            }
            next
        };
        self.send_classic_devctl_doorbell(rtk, regs::RTKIT_DB_DEVCTL_27_2)?;
        self.wait_classic_devctl(ctrl_state, core::ptr::null_mut(), target, false)
    }

    fn send_classic_devctl_doorbell(&self, rtk: *mut bindings::apple_rtkit, msg: u64) -> Result {
        // SAFETY: `rtk` is live.
        unsafe { rtkit_send(rtk, regs::EP_DOORBELL, msg) }
    }

    fn wait_classic_devctl(
        &self, ctrl_state: *mut FwRingState, ready_word: *mut u32, target: u32, check_ready: bool,
    ) -> Result {
        if ctrl_state.is_null() { return Ok(()); }
        let is_ring_hdr = self.spec.has_classic_ring_header_tx();
        let mut stable_ms = 0u32;
        self.poll_boot(1000, 1000, || {
            shim::flush_inval_range(ctrl_state.cast::<u8>(), core::mem::size_of::<FwRingState>());
            // SAFETY: `ctrl_state` and `ready_word` are valid coherent pointers.
            let (cons, comp, ready) = unsafe {
                let c = u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_state).consumer));
                let k = if is_ring_hdr {
                    rd_u32(ctrl_state.cast::<u8>().add(8))
                } else {
                    u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_state).completion))
                };
                let r = if check_ready && !ready_word.is_null() {
                    shim::flush_inval_range(ready_word.cast::<u8>(), 4);
                    rd_u32(ready_word.cast())
                } else { 1 };
                (c, k, r)
            };
            if cons >= target && comp >= target && ready == 1 {
                if !check_ready { return true; }
                stable_ms += 1;
                stable_ms >= 50
            } else {
                stable_ms = 0;
                false
            }
        })
    }

    fn t8142_power_on_gfx(&self) {
        const PS_CLEAR: u32 = 0x1000_1f0f;
        const PS_ACTIVE: u32 = 0xf;
        if self.sgx_base.is_null() || self.sgx_size <= (regs::SGX_T8142_PS_GFX + 4) as u64 {
            return;
        }
        // SAFETY: bounds checked above (`sgx_size > SGX_T8142_PS_GFX + 4`).
        let ps = unsafe { self.sgx_base.add(regs::SGX_T8142_PS_GFX).cast::<u32>() };
        // SAFETY: `ps` is a live MMIO register inside the mapped SGX BAR.
        let cur = unsafe { core::ptr::read_volatile(ps) };
        if ((cur >> 4) & 0xf) == PS_ACTIVE && (cur & (1 << 28)) == 0 {
            return;
        }
        // SAFETY: writes T8142 PMGR GFX power-state register to active with auto-PM off.
        unsafe { core::ptr::write_volatile(ps, (cur & !PS_CLEAR) | PS_ACTIVE) };
        shim::dsb_sy();
        for _ in 0..200 {
            // SAFETY: reads T8142 PMGR GFX power-state register.
            if ((unsafe { core::ptr::read_volatile(ps) } >> 4) & 0xf) == PS_ACTIVE {
                break;
            }
            fsleep(Delta::from_micros(100));
        }
    }

    pub(super) fn sksm_preboot_hw_setup(&self) -> Result {
        if self.spec.has_flag(CHIP_F_PSD_POWER) {
            if !self.sgx_base.is_null()
                && self.spec.has_flag(CHIP_F_M5_FW_PREP)
                && self.sgx_size > (regs::SGX_G17_M5_PREP + 4) as u64
            {
                self.sgx_rmw32(regs::SGX_G17_M5_PREP, 0, 1, false);
                shim::dsb_sy();
            }
            shim::psd_set(self.raw_dev, c"psd-gfx1-asc", 2)?;
            shim::psd_set(self.raw_dev, c"psd-gfx-asc", 2)?;
        } else if self.spec.is_j813_forms() && !self.sgx_base.is_null() {
            self.t8142_power_on_gfx();
            if self.spec.has_flag(CHIP_F_M5_FW_PREP)
                && self.sgx_size > (regs::SGX_G17_M5_PREP + 4) as u64 {
                self.sgx_rmw32(regs::SGX_G17_M5_PREP, 0, 1, false);
            }
            shim::dsb_sy();
        }
        if self.spec.has_flag(CHIP_F_FABRIC_BRIDGE) && !self.sgx_base.is_null()
            && self.sgx_size >= (regs::SGX_G17_BRIDGE_CTRL_1 + 4) as u64 {
            for off in [regs::SGX_G17_BRIDGE_CTRL_0, regs::SGX_G17_BRIDGE_CTRL_1] {
                self.sgx_rmw32(off, 0, 1, false);
            }
            shim::dsb_sy();
        }
        Ok(())
    }

    fn sksm_postboot_hw_setup(&self) {
        if self.sgx_base.is_null() || self.spec.is_j813_forms() { return; }
        if self.spec.has_flag(CHIP_F_M5_FW_PREP)
            && self.sgx_size >= (regs::SGX_G17_M5_PREP + 4) as u64 {
            self.sgx_rmw32(regs::SGX_G17_M5_PREP, 0, 1, false);
        }
        /* Cold boot and WakeStep::Gating run with no submitters active. */
        if sksm_gating_clear_stage(self.spec) == SksmGatingClear::PostInit
            && self.sgx_size >= (regs::SGX_G17_GATING_CTRL + 4) as u64 {
            self.sgx_rmw32(regs::SGX_G17_GATING_CTRL, 0x6, 0, true);
            self.m5_gating_held.store(false, Ordering::Release);
            self.debugfs_state.set_gating_held(false);
        }
        shim::dsb_sy();
    }

    pub(super) fn reset_statistics(&self) {
        for cutoff in &self.pstate.cutoff { cutoff.store(STATS_NO_CUTOFF, Ordering::Relaxed); }
        self.pstate.powered.store(true, Ordering::Relaxed);
        let mut st = self.agx_stats.lock();
        let v = st.pstate_epoch.end_epoch(false);
        self.pstate.view.store(v, Ordering::Release);
        st.invalidate();
        self.last_report_drain_ns.store(0, Ordering::Relaxed);
        self.v26_temp_epoch_gen.store(0, Ordering::Release);
        self.v26_temp_need_bump.store(true, Ordering::Release);
    }

    fn start_sksm_eps(rtk: *mut bindings::apple_rtkit) -> Result {
        // SAFETY: `rtk` is live.
        unsafe {
            to_result(bindings::apple_rtkit_start_ep(rtk, regs::EP_FIRMWARE))?;
            to_result(bindings::apple_rtkit_start_ep(rtk, regs::EP_DOORBELL))
        }
    }

    fn start_sksm_asc(
        rtk: *mut bindings::apple_rtkit, mbox: *mut AppleMbox, asc: Option<&IoRegion>,
        start_eps: bool, use_boot: bool,
    ) -> Result {
        // SAFETY: `rtk` is live.
        unsafe { bindings::apple_rtkit_set_recv_enabled(rtk, true) };
        if !mbox.is_null() {
            shim::mbox_start_cpu(mbox)?;
        } else if let Some(asc) = asc.filter(|a| a.size >= (regs::ASC_CPU_CONTROL + 4) as u64) {
            let v = asc.read32(regs::ASC_CPU_CONTROL);
            asc.write32(regs::ASC_CPU_CONTROL, v | regs::ASC_CPU_RUN);
        }
        // SAFETY: `rtk` is live.
        unsafe {
            to_result(if use_boot {
                bindings::apple_rtkit_boot(rtk)
            } else {
                bindings::apple_rtkit_wake(rtk)
            })?
        };
        if start_eps {
            Self::start_sksm_eps(rtk)?;
        }
        Ok(())
    }

    fn boot_sksm(&self, topo: &Topology, opp: &OppTable, asc: &IoRegion) -> Result {
        let dual_asc = self.spec.has_flag(CHIP_F_DUAL_ASC);
        let await_ack = self.spec.has_flag(CHIP_F_SKSM_AWAIT_ACK);
        let j813 = sksm_j813_defer_eps(self.spec);
        let hal400 = self.spec.is_hal400();
        let is_v26b123 = sksm_v26b123_defer_eps(self.spec);
        /*
         * Map PM_METRICS_VA in the kernel lower root before starting the ASC CPU:
         * v26B123 firmware samples the lower root's top-level entries at startup
         * (matching drm/asahi g17/mod.rs).
         */
        let pm_metrics = if is_v26b123 {
            Some(self.pool.alloc_lower_only_wc(
                v26::PM_METRICS_VA, v26::PM_METRICS_SIZE, PTE_GPU_FW_SHARED_RW,
            )?)
        } else { None };
        self.sksm_preboot_hw_setup()?;
        let rtk_pri = self.init_rtkit_instance(0, false, false)?;
        let rtk_sec = dual_asc.then(|| self.init_rtkit_instance(1, true, false)).transpose()?;
        if j813 {
            if let Some(sec) = rtk_sec {
                Self::start_sksm_asc(sec, self.mbox_sec, None, false, hal400)?;
            }
            Self::start_sksm_asc(rtk_pri, self.mbox_pri, Some(asc), false, hal400)?;
            if sksm_gating_clear_stage(self.spec) == SksmGatingClear::PostAsc
                && !self.sgx_base.is_null()
                && self.sgx_size > (regs::SGX_G17_GATING_CTRL + 4) as u64 {
                self.sgx_rmw32(regs::SGX_G17_GATING_CTRL, 0x6, 0, false);
                shim::dsb_sy();
            }
        } else {
            Self::start_sksm_asc(rtk_pri, self.mbox_pri, Some(asc), !is_v26b123, false)?;
            if let Some(sec) = rtk_sec {
                Self::start_sksm_asc(sec, self.mbox_sec, None, !is_v26b123, false)?;
            }
        }
        /* 5. Adopt PublishedRoots L1[2] BEFORE allocating & mapping InitData */
        if self.spec.uat_mode == UatMode::PublishedRoots {
            let (roots, fw_l2) = self.uat.post_wake_adopt_published_roots()?;
            if let Some(dev) = self.dev() {
                dev_info!(
                    dev, "UAT PublishedRoots adopted: root[0..2]={:#x} {:#x} {:#x} (fw_l2={:#x})\n",
                    roots[0], roots[1], roots[2], fw_l2,
                );
            }
        }
        self.pool.reset_cached_released();
        let owned = self.alloc_and_init_sksm(topo, opp, pm_metrics)?;
        let (root_va, log_va, pri_ctrl, sec_ctrl, ready_word) = (
            owned.data.root.gpu_va, owned.data.log_buf.gpu_va, owned.data.pri_ctrl_state,
            owned.data.sec_ctrl_state, owned.data.ready_ctrl_word,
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
        self.reset_statistics();
        if self.spec.is_sksm_v26b123() {
            self.v26_temp_need_bump.store(false, Ordering::Release);
        }
        *self.init_store.lock() = Some(owned);
        self.uat.sync_and_mirror();
        self.sksm_postboot_hw_setup();
        if hal400 {
            Self::start_sksm_eps(rtk_pri)?;
            self.send_sksm_initdata(rtk_pri, root_va, await_ack)?;
            if let Some(sec) = rtk_sec {
                Self::start_sksm_eps(sec)?;
                self.send_sksm_initdata(sec, root_va + 0x8000, await_ack)?;
            }
            for rtk in [Some(rtk_pri), rtk_sec].into_iter().flatten() {
                // SAFETY: both RTKit instances are live during boot.
                unsafe {
                    rtkit_send(rtk, regs::EP_DOORBELL, regs::RTKIT_MSG_POWER_ON_DONE)
                }?;
            }
        } else if j813 {
            /* Publish T8142 crashlog buffers (0x8000 each) in secondary-then-primary order. */
            if let Some(sec) = rtk_sec {
                // SAFETY: `sec` is live and `log_va` is a mapped 64 KiB FW buffer.
                unsafe {
                    rtkit_send(sec, regs::EP_CRASHLOG, regs::rtkit_msg_log_buffer(log_va, 0x8000))
                }?;
            }
            // SAFETY: `rtk_pri` is live and `log_va + 0x8000` is mapped.
            unsafe {
                rtkit_send(
                    rtk_pri, regs::EP_CRASHLOG, regs::rtkit_msg_log_buffer(log_va + 0x8000, 0x8000),
                )
            }?;
            if let Some(sec) = rtk_sec {
                Self::start_sksm_eps(sec)?;
                self.send_sksm_initdata(sec, root_va + 0x8000, await_ack)?;
                // SAFETY: `sec` is live during boot.
                let _ = unsafe {
                    rtkit_send_raw(sec, regs::EP_DOORBELL, regs::RTKIT_MSG_POWER_ON_DONE)
                };
            }
            Self::start_sksm_eps(rtk_pri)?;
            self.send_sksm_initdata(rtk_pri, root_va, await_ack)?;
            // SAFETY: `rtk_pri` is live during boot.
            let _ = unsafe {
                rtkit_send_raw(rtk_pri, regs::EP_DOORBELL, regs::RTKIT_MSG_POWER_ON_DONE)
            };
            for rtk in [Some(rtk_pri), rtk_sec].into_iter().flatten() {
                // SAFETY: both RTKit instances are live during boot.
                let _ = unsafe {
                    rtkit_send_raw(rtk, regs::EP_DOORBELL, regs::RTKIT_MSG_POWER_ON_DONE)
                };
            }
        } else {
            if is_v26b123 {
                Self::start_sksm_eps(rtk_pri)?;
            }
            self.send_sksm_initdata(rtk_pri, root_va, await_ack)?;
            if is_v26b123 {
                return self.poll_boot(3000, 1000, || {
                    if ready_word.is_null() { return false; }
                    shim::flush_inval_range(ready_word.cast::<u8>(), 4);
                    // SAFETY: `ready_word` is `priv_cluster + STATUS_A_OFF + 0x14`.
                    unsafe { rd_u32(ready_word.cast()) == 1 }
                });
            }
            if let Some(sec) = rtk_sec {
                self.send_sksm_initdata(sec, root_va + 0x8000, await_ack)?;
            }
            if await_ack {
                for rtk in [Some(rtk_pri), rtk_sec].into_iter().flatten() {
                    // SAFETY: both RTKit instances are live during boot.
                    let _ = unsafe {
                        rtkit_send_raw(rtk, regs::EP_DOORBELL, regs::RTKIT_MSG_POWER_ON_DONE)
                    };
                }
            }
        }
        let retired_at = |ctrl: *mut FwRingState, target: u32| {
            if ctrl.is_null() { return true; }
            shim::flush_inval_range(ctrl.cast::<u8>(), core::mem::size_of::<FwRingState>());
            // SAFETY: both controllers point into live coherent ring state during boot.
            unsafe {
                u32::from_le(core::ptr::read_volatile(&raw const (*ctrl).consumer)) == target
                    && u32::from_le(core::ptr::read_volatile(&raw const (*ctrl).completion))
                        == target
            }
        };
        let retire_polls = if hal400 { 1000 } else { 100 };
        self.poll_boot(retire_polls, 1000, || {
            retired_at(pri_ctrl, 1) && (!dual_asc || retired_at(sec_ctrl, 1))
        })
            .inspect_err(|&e| {
                if e == ETIMEDOUT {
                    if let Some(dev) = self.dev() {
                        dev_err!(dev, "Firmware did not retire its opening records\n");
                    }
                }
            })?;
        if hal400 {
            /* Wake GPU cores via IdlePowerOff(0), then restore ordinary idle power-off (1). */
            self.healthy.store(true, Ordering::Release);
            let wake_res = (|| -> Result {
                let wake_next = self.sksm_post_idle_power(false, true)?;
                self.poll_boot(1000, 1000, || retired_at(pri_ctrl, wake_next))?;
                let idle_next = self.sksm_post_idle_power(true, true)?;
                self.poll_boot(1000, 1000, || retired_at(pri_ctrl, idle_next))
            })();
            if let Err(e) = wake_res {
                self.healthy.store(false, Ordering::Release);
                return Err(e);
            }
        }
        Ok(())
    }

    fn send_sksm_initdata(
        &self, rtk: *mut bindings::apple_rtkit, root_va: u64, await_ack: bool,
    ) -> Result {
        if self.crashed.load(Ordering::Acquire) != 0 { return Err(EIO); }
        if await_ack { self.init_acked.store(false, Ordering::Release); }
        // SAFETY: `rtk` is live.
        unsafe { rtkit_send(rtk, regs::EP_FIRMWARE, regs::rtkit_msg_initdata(root_va)) }?;
        if await_ack {
            return self.poll_boot(4000, 500, || self.init_acked.load(Ordering::Acquire));
        }
        if self.crashed.load(Ordering::Acquire) != 0 { Err(EIO) } else { Ok(()) }
    }
}
