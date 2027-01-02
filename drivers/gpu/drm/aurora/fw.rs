// SPDX-License-Identifier: GPL-2.0-only

//! Firmware memory pool, RTKit dual-ASC / Classic 27.2 boot runtime,
//! direct lockless doorbell submission, and hard-IRQ event retirement.

use core::ffi::c_void;
use core::sync::atomic::{AtomicBool, AtomicI32, AtomicU32, AtomicU64, AtomicU8, Ordering};
use kernel::bindings;
use kernel::dma_fence::{Fence, FenceContexts, FenceObject, FenceOps, RawDmaFence};
use kernel::error::to_result;
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::sync::{new_mutex, new_spinlock_irq, Arc, Mutex, SetOnce, SpinLockIrq};
use kernel::time::{
    delay::{fsleep, udelay},
    Delta, Instant, Monotonic,
};

use crate::abi::{
    self, put_u32, put_u64, AbiProfile, FwDevctlRec, FwEventRecord, FwRingState, SksmWorkSlot,
};
use crate::admission::{Admission, Job, Ticket};
use crate::chip::{
    ChipSpec, HostBlockMode, OppTable, PoweredAccess, Topology, UatMode, CHIP_F_AXI2AF,
    CHIP_F_DUAL_ASC, CHIP_F_FABRIC_BRIDGE, CHIP_F_M5_FW_PREP, CHIP_F_PSD_POWER,
    CHIP_F_SKSM_AWAIT_ACK, MAX_QIDS, PAGE_SIZE,
};
use crate::fence::{ComputeOwner, StampSlot};
use crate::file::QuotaClaim;
use crate::initdata::{self, FwBuf, InitData};
use crate::power::{self, Governor};
use crate::qos::{QosOwner, SksmQos};
use crate::regs;
use crate::shim::{self, AppleMbox, IoRegion};
use crate::t6040_v26b123 as v26;
use crate::target::tvb::HeapHistory;
use crate::target::{
    target_arena_end, target_arena_start, tvb, PoolArenaStats, VaArena,
};
use crate::uat::{
    Uat, PTE_FW_CACHED_RW, PTE_FW_MMIO_RO, PTE_FW_MMIO_RW, PTE_FW_SHARED_RW, PTE_GPU_CACHED_RW,
    PTE_GPU_FW_SHARED_RW, PTE_GPU_SHARED_RW,
};
use crate::vm::{OpenPairStep, ParkVerdict, ParkedVms};


mod boot;
mod classic;
mod debugfs;
mod events;
mod memory;
mod pm;
mod recovery;
mod sksm;
mod sleep;
mod submit;
mod telemetry;
mod tier3;

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::boot::{
    sksm_j813_defer_eps, sksm_v26b123_defer_eps, SksmGatingClear, sksm_gating_clear_stage,
    rtkit_shmem_aligned_size,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::classic::{
    CL_PIPE_SCRATCH_BYTES, CL_PIPE_CACHED_BYTES, CL_WORK_BASE_GVA, CL_WORK_TOTAL_BYTES,
    CLASSIC_MAX_COMP_RING_ENTRIES, CL_R_GRAPH_BYTES, CL_R_CACHED_BYTES, CL_R_TA_JOB_LIST_OFF,
    CL_R_WORK_BASE_GVA,
    CL_R_WORK_TOTAL_BYTES, CLASSIC_ACTIVITY_PAGE, classic_comp_ring_ready,
    CLASSIC_RENDER_TRIM_IDLE, classic_stamp_done, classic_pipe_reclaimable, PairLease,
    pair_lease, classic_pair_ready, classic_pair_pick, CachedPairStep, cached_pair_step_ex,
    cached_pair_step, ClassicWaitKind, ClassicCompTiming, CLASSIC_LONG_COMPUTE_EMA_US,
    CLASSIC_LONG_COMPUTE_INFLIGHT_NS, CLASSIC_LONG_COMPUTE_GAP_NS, classic_sends_long_compute,
    classic_long_compute_inflight_ns, classic_compute_is_long,
    classic_long_compute_gap_deadline, CLASSIC_AGE_TURNS, classic_effective_prio,
    CLASSIC_WAITER_GRACE_NS, CLASSIC_SHARE_WINDOW_NS, classic_share_contended,
    classic_compute_share_capped, classic_waiter_live, classic_outranked, vm_pipe_blocker,
    rt_compute_blocker, mesh_behind, admit_or_wait, KickGateStep, kick_gate_step, AtSleep,
    kick_gate_sleep_step, pin_classic_producer_in, clear_classic_producer_vm,
};
pub(crate) use self::classic::{
    CL_USER_STAMP_OFF, CL_THRESHOLD_OFF, CL_QSTATE_OFF, CL_FW_STAMP_OFF, CL_RING_OFF,
    CL_NOTIFIER_OFF, CL_QINFO_OFF, CL_WORK_SLOTS, CL_WORK_SLOT_STRIDE, CL_R_TA_USER_STAMP_OFF,
    CL_R_FS_USER_STAMP_OFF, CL_R_TA_FW_STAMP_OFF, CL_R_THRESHOLD_OFF, CL_R_TA_QSTATE_OFF,
    CL_R_FS_QSTATE_OFF, CL_R_TA_NOTIFIER_OFF, CL_R_FS_FW_STAMP_OFF, CL_R_TA_RING_OFF,
    CL_R_FS_RING_OFF, CL_R_FS_NOTIFIER_OFF, CL_R_TA_QINFO_OFF, CL_R_FS_QINFO_OFF,
    CL_R_WORK_SLOT_STRIDE, classic_priv_cluster_pte, classic_boot_reg_pte,
    CLASSIC_DRAIN_POLL_US, ClassicPipePin, ClassicPipePinGuard, ClassicCompPipe,
    ClassicRenderPipe, CLASSIC_RENDER_MAX_PAIRS, WARM_POOL_IDLE, CLASSIC_COMP_MAX_PIPES,
    QuarantineWaiting, ClassicEngineTrack, ClassicTurn, select_unambiguous_fault, ScsBinding,
    classic_long_deadline_ms, MeshAdmission, ClassicClaim, ClassicSubmitGuard, KickGateGuard,
    reclaim_ready,
};
use self::classic::{
    ClassicCompQuarantine, ClassicRenderQuarantine, ClassicRenderPipePool,
    KICK_GATE_DRAIN_MS,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::debugfs::{
    m5_status_cfg_target_offsets, debugfs_effort_offset, debugfs_used_len, DebugfsBuffers,
};
pub(crate) use self::debugfs::region_c_effort_offset;
use self::debugfs::{CachedPoolView, DebugfsState, DebugfsFiles, create_debugfs_files};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::events::{
    decode_compute_record_control, WAIT_UTIL_MIN_BASE, SYNCOBJ_WAIT_HINT_SHORT_MS,
    SYNCOBJ_WAIT_HINT_LONG_MS, syncobj_wait_hint_ms, take_event,
    any_active_slot_in_flight_except,
};
pub(crate) use self::events::{
    top_cpu_util_min, backlog_cpu_util_min, ActiveSlotMask, AuxSlotAliases, FeedDetector,
    slots_work_left_except,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::events::CompScan;
#[cfg(not(CONFIG_KUNIT = "y"))]
use self::events::CompScan;
use self::events::COMP_RECORDS;
pub(crate) use self::memory::{
    SKSM_COMP_QID_BASE, SKSM_COMP_GRAPH_SLOTS, KilledSchedPages, avoid_mask, pick_qid,
    PooledGraph, IdlePool, ShrinkStep, FwObj, CachedFamily, SKSM_RENDER_QUEUE_SIZE, FwPool,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::memory::{
    fw_obj_wc_pte, FW_OBJ_WC_FW_CACHED_PTE, FW_CACHED_QREC_MAX, FW_CACHED_CTX_MAX,
    FW_CACHED_DESC_MAX_BYTES, FW_CACHED_MAX_OBJS, FwCachedBudget, render_queue_pte,
    sksm_context_page_pte, RetainedFwObj, FwPoolInner,
};
pub(crate) use self::pm::{
    ClassicPower, RenderPowerHold, M5ThermalState, sksm_ring_ptes, sksm_work_ring_pte,
    ClassicAutoPm, read_while_powered,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::pm::{
    sksm_power_assert_tally_off_for, M5GatingIdleAction, m5_gating_idle_action, M5PowerProfile,
    M5FanRequest, m5_history_slot, AutoPm,
};
use self::pm::{
    ClassicCooling, M5_BUNDLE_POLICY_OFF, M5_REGION_C_POWER_BUDGET, M5_POLICY_LIMITER_MASK,
    M5_POLICY_LIMITER_LIMIT, M5_POLICY_GPU_POWER,
};
pub(crate) use self::recovery::{
    sksm_recovery_phase_off, restart_blamed_qid, HeadWatch, sksm_allowance_ms, ProgressWatch,
    SksmWatch, SksmWedgeTracker, ClassicWait, FailedHead, GoneHeads,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::recovery::{
    fault_va_in_g17p_wide_pool, G17P_RECOVERY_VALID, G17P_RECOVERY_CANCELLED, G17pRecoveryRecord,
    decode_g17p_recovery_record, apply_g17p_recovery_records, M5Blame, m5_restart_blame,
    sksm_head_watch, Renewal, SKSM_SAME_VM_SHARED, SksmPeerHead, sksm_head_in_own_budget,
    sksm_head_in_bounded_share, sksm_head_shares, collect_sksm_timeout_kills, sksm_renewal,
    sksm_renewal_behind_failed, Progress, progress_verdict, g17p_progress_verdict,
    SKSM_WEDGE_MIN_ASIDS, SKSM_WEDGE_MIN_TIMEOUTS, SKSM_WEDGE_MIN_SPAN_NS, SKSM_WEDGE_MAX_GAP_NS,
    SksmWedgeAction, classic_wait_since,
};
use self::recovery::{CLASSIC_RECOVERY_PHASE_OFF, SKSM_LIVENESS_NS};
pub(crate) use self::sksm::{
    VACATED_POOL_HISTORY, VacatedPoolKind, VacatedPoolRecord, VacatedPoolHistory,
    SKSM_RENDER_GRAPH_SLOTS, SKSM_QUEUE_LIMIT, sksm_render_pair_qids, sksm_render_pair_of,
    sksm_idle_render_freelist_release, is_sksm_render_qid, j813_fragment_token, IdleFlEntry,
    IdleFlSlot, IdleFlTable, idle_fl_entry_retired, SKSM_GRAPH_IDLE_SHRINK, TvbGrowReq,
    TvbGrowQueue,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::sksm::{
    IdleFlClaim, render_checkout_slot, KillNow, sksm_kill_now, HeldKillAction,
    sksm_held_kill_action, j813_fragment_qid, j813_clear_last_fragment_mask,
    QuarantinedKillMasks, QuarantinedKillRole, quarantined_graph_kill_role,
};
use self::sksm::{
    M5_GATING_IDLE_MS, HeldKill, HeldKillMode, ChannelAck, ChannelAckEntry, ChannelAcks,
    SksmRenderGraphPool, KilledCookies,
};
pub(crate) use self::submit::{
    SubmitRing, RingRoom, classic_ioctl_coalesce_eligible, ClassicTxCoalesceOutcome,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::submit::{
    encode_g17p_page_pool_desc, classic_tx_remaining_mask, ClassicRenderTxMarks,
    ClassicComputeTxMarks, CLASSIC_COALESCE_MAX_CMDS, CLASSIC_COALESCE_MAX_ENTRIES,
    PendingClassicTx, ClassicTxCoalescer, devctl_try_advance, devctl_witnessed, devctl_fence,
};
use self::submit::{ClassicTxState, alloc_classic_tx, SksmTxState};
pub(crate) use self::telemetry::{
    STATS_UTIL_PERIOD_TICKS_8MS, STATS_UTIL_PERIOD_TICKS_16MS, STATS_UTIL_MAX_AGE_NS_8MS,
    STATS_UTIL_MAX_AGE_NS_16MS, AgxStats,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::telemetry::{
    PSTATE_UNAVAILABLE, PSTATE_VALID, PSTATE_STALE, PSTATE_GATED, FwPstateEpoch,
    STATS_UNAVAILABLE, STATS_VALID, STATS_STALE, STATS_UNSUPPORTED, pstate_report,
    state_frequency,
};
use self::telemetry::{STATS_STATE_CAP, STATS_NO_CUTOFF, FwPstate};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::tier3::tier3_queue_try_inc;

const FW_ADDR_LOW44_MASK: u64 = 0x0000_0fff_ffff_ffff;

/// Tier 3 (G13/G14, 39-bit TTB1) RTKit buffer IOVA window, above the 39-bit host VA base.
const TIER3_RTKIT_IOVA_BASE: u64 = 0xffff_ffae_0000_0000;

const CLASSIC_DOORBELL_PREFIX: u64 = 0x0083_0000_0000_0000;

const CLASSIC_DEVCTL_DB: u64 = 0x0084_0000_0000_0011;

#[inline(always)]
fn load_ptr<T>(a: &AtomicU64) -> *mut T { a.load(Ordering::Acquire) as usize as *mut T }

#[inline(always)]
fn store_ptr<T>(a: &AtomicU64, p: *mut T) { a.store(p as usize as u64, Ordering::Release); }

#[inline(always)]
fn swap_ptr<T>(a: &AtomicU64) -> *mut T { a.swap(0, Ordering::AcqRel) as usize as *mut T }

#[inline(always)]
fn queue_work(a: &AtomicU64) { let _ = shim::work_queue(load_ptr(a)); }

#[inline(always)]
fn qid_mask(qid: u32) -> (u64, u64) {
    let bit = 1u64 << (qid & 63);
    if qid < 64 { (bit, 0) } else { (0, bit) }
}

#[inline(always)]
const fn ksm_prio_term(prio: u8) -> u64 { (3u64 * (4 - (prio as u64)) + 0x3fe).wrapping_shl(54) }

/// 32-byte-aligned kick GVA mask in `KSM_SLOT_DESCRIPTOR` (bits `[42:5]`).
pub(crate) const KSM_SLOT_ADDRESS_MASK: u64 = 0x0000_07ff_ffff_ffe0;

/// Hardware-maintained slot state bits `[4:0]` in `KSM_SLOT_DESCRIPTOR`,
/// excluded from software writes by [`KSM_SLOT_ADDRESS_MASK`].
pub(crate) const KSM_SLOT_STATE_MASK: u64 = 0x1f;

/// Bounded poll budget (in microseconds) waiting for `KSM_RUNNING` to clear
/// after `KSM_RUN_CLEAR` before rewriting `KSM_SLOT_DESCRIPTOR`.
pub(crate) const KSM_RUN_CLEAR_POLL_US: u32 = 100;

/// Encodes software-defined bits `[63:5]` (`dm`, `prio`, `kick_gva`) of a
/// `KSM_SLOT_DESCRIPTOR` register word.
#[inline]
pub(crate) const fn ksm_slot_descriptor(kick_gva: u64, dm: u64, prio: u8) -> u64 {
    ((dm + 1) << 60) | kick_gva | ksm_prio_term(prio)
}

/// Returns whether a `KSM_SLOT_DESCRIPTOR` readback matches `expected` across
/// all software-defined bits `[63:5]` (`dm`, `prio`, `kick_gva`), masking out
/// hardware-maintained slot state bits `[4:0]`.
#[inline]
pub(crate) const fn ksm_slot_descriptor_matches(expected: u64, readback: u64) -> bool {
    (readback & !KSM_SLOT_STATE_MASK) == expected
}

/// Programs a KSM queue slot descriptor through the mailbox with direct fallback.
/// Returns `Ok(())` once `KSM_SLOT_DESCRIPTOR` matches on `[63:5]`, or
/// `Err(readback)` if neither path accepted the descriptor.
pub(crate) fn ksm_program_slot_descriptor(
    qid: u32, descriptor: u64, mut read64: impl FnMut(usize) -> u64,
    mut write64: impl FnMut(usize, u64), mut barrier: impl FnMut(), mut delay_us: impl FnMut(),
) -> core::result::Result<(), u64> {
    let tag = |reg: u64| reg | regs::KSM_MAILBOX_FLAGS | (u64::from(qid) << 43);
    let bit = 1u64 << (qid & 63);
    let (low, high) = qid_mask(qid);
    let running = regs::KSM_RUNNING[usize::from(qid >= 64)];
    if (read64(running) & bit) != 0 {
        write64(regs::KSM_RUN_CLEAR + 8, high);
        write64(regs::KSM_RUN_CLEAR, low);
        barrier();
        for _ in 0..KSM_RUN_CLEAR_POLL_US {
            if (read64(running) & bit) == 0 {
                break;
            }
            delay_us();
        }
    }
    write64(regs::KSM_MAILBOX_TAG, tag(regs::KSM_SLOT_DESCRIPTOR));
    write64(regs::KSM_MAILBOX_DATA, descriptor);
    write64(regs::KSM_MAILBOX_TAG, tag(regs::KSM_SLOT_TIMESTAMP));
    let _ = read64(regs::KSM_MAILBOX_DATA);
    write64(regs::KSM_MAILBOX_TAG, tag(regs::KSM_SLOT_DESCRIPTOR));
    let mut readback = read64(regs::KSM_MAILBOX_DATA);
    if !ksm_slot_descriptor_matches(descriptor, readback) {
        write64(regs::KSM_SELECT, u64::from(qid));
        write64(regs::KSM_SLOT_DESCRIPTOR as usize, descriptor);
        readback = read64(regs::KSM_SLOT_DESCRIPTOR as usize);
    }
    if !ksm_slot_descriptor_matches(descriptor, readback) {
        return Err(readback);
    }
    if (read64(running) & bit) == 0 {
        write64(regs::KSM_RUN_SET + 8, high);
        write64(regs::KSM_RUN_SET, low);
    }
    write64(regs::KSM_MAILBOX_TAG, tag(regs::KSM_SLOT_TIMESTAMP));
    let _ = read64(regs::KSM_MAILBOX_DATA);
    barrier();
    Ok(())
}

/// # Safety
/// `p` is valid for a volatile 32-bit read.
#[inline(always)]
unsafe fn rd_u32(p: *const u8) -> u32 {
    // SAFETY: caller guarantees `p` is valid for a volatile u32 read.
    u32::from_le(unsafe { core::ptr::read_volatile(p.cast::<u32>()) })
}

/// # Safety
/// `p` is valid for a volatile 64-bit read.
#[inline(always)]
unsafe fn rd_u64(p: *const u8) -> u64 {
    // SAFETY: caller guarantees `p` is valid for a volatile u64 read.
    u64::from_le(unsafe { core::ptr::read_volatile(p.cast::<u64>()) })
}

/// # Safety
/// `p` is valid for a volatile 32-bit write.
#[inline(always)]
unsafe fn wr_u32(p: *mut u8, val: u32) {
    // SAFETY: caller guarantees `p` is valid for a volatile u32 write.
    unsafe { core::ptr::write_volatile(p.cast::<u32>(), val.to_le()) };
}

/// # Safety
/// `rtk` is a live `apple_rtkit` instance.
#[inline(always)]
unsafe fn rtkit_send_raw(rtk: *mut bindings::apple_rtkit, ep: u8, msg: u64) -> core::ffi::c_int {
    // SAFETY: caller guarantees `rtk` is live.
    unsafe { bindings::apple_rtkit_send_message(rtk, ep, msg, core::ptr::null_mut(), false) }
}

/// # Safety
/// `rtk` is a live `apple_rtkit` instance.
#[inline(always)]
unsafe fn rtkit_send_raw_atomic(
    rtk: *mut bindings::apple_rtkit, ep: u8, msg: u64,
) -> core::ffi::c_int {
    // SAFETY: caller guarantees `rtk` is live.
    unsafe { bindings::apple_rtkit_send_message(rtk, ep, msg, core::ptr::null_mut(), true) }
}

/// # Safety
/// `rtk` is a live `apple_rtkit` instance.
#[inline(always)]
unsafe fn rtkit_send(rtk: *mut bindings::apple_rtkit, ep: u8, msg: u64) -> Result {
    // SAFETY: caller guarantees `rtk` is live.
    to_result(unsafe { rtkit_send_raw(rtk, ep, msg) })
}

macro_rules! fw_work_cb {
    ($($name:ident => |$fw:ident| $body:expr;)*) => {
        $(extern "C" fn $name(ctx: *mut c_void) {
            if ctx.is_null() { return; }
            // SAFETY: `ctx` is `&Firmware`; shutdown/drop disables or cancels before free.
            let $fw = unsafe { &*(ctx.cast::<Firmware>()) };
            $body
        })*
    };
}

struct RtkitCookie {
    fw: *const Firmware,
    is_secondary: bool,
}

fw_work_cb! {
    report_wedged_work_cb => |fw| fw.report_wedged();
    progress_watchdog_cb => |fw| fw.check_progress();
    classic_recovery_work_cb => |fw| fw.run_classic_recovery();
    classic_reclaim_work_cb => |fw| {
        if !fw.is_classic_recovering() { fw.reclaim_quarantined_classic(); }
    };
    classic_doorbell_work_cb => |fw| fw.run_classic_doorbell_retry();
    event_pass_work_cb => |fw| if fw.is_healthy() { fw.drain_events_hardirq(); };
    sksm_event_work_cb => |fw| {
        fw.post_channel_error_acks();
        fw.run_sksm_tvb_grow();
        fw.run_idle_fl_releases();
        fw.reclaim_quarantined_sksm();
    };
    channel_ack_work_cb => |fw| { fw.post_channel_error_acks(); fw.reclaim_quarantined_sksm(); };
    classic_scrub_work_cb => |fw| fw.run_classic_scrub();
    classic_waiter_work_cb => |fw| fw.classic_wake_next_waiter();
    classic_power_work_cb => |fw| {
        if fw.spec.is_classic() {
            fw.classic_power_service(false);
        } else {
            fw.sksm_clpc_busy_service();
        }
    };
    m5_gating_idle_work_cb => |fw| fw.run_m5_gating_idle();
    m5_thermal_work_cb => |fw| fw.run_m5_thermal_tick();
    sksm_idle_shrink_work_cb => |fw| fw.run_sksm_idle_shrink();
    sksm_scrub_work_cb => |fw| fw.run_sksm_scrub();
    feed_work_cb => |fw| fw.run_feed_work();
    tier3_event_work_cb => |fw| {
        let rt = fw.tier3.lock().clone();
        if let Some(rt) = rt {
            let more = rt.service_events(
                |cs, rs| fw.retire_tier3_slots_values(cs, rs),
                || fw.is_healthy(),
            );
            if !rt.healthy.load(Ordering::Acquire) {
                /* The parked VMs below still need their verdict: no later event may come. */
                fw.fail_stop("Tier 3 recovery failed");
            } else if more {
                queue_work(&fw.tier3_event_work);
            } else if rt.recheck_due() {
                // A wakeup can cover a compute or render batch of which only a prefix
                // has retired, and the rest may arrive without another notification.
                // Arm an adaptive hardirq hrtimer only while a flight is outstanding,
                // so idle and fully drained passes add no timer.
                fw.tier3_recheck_step.store(0, Ordering::Relaxed);
                shim::hrtimer_arm(
                    load_ptr(&fw.tier3_recheck_timer),
                    crate::v27_2_rt::TIER3_RECHECK_STEPS_NS[0],
                );
            }
        }
        if fw.reclaim_parked_tier3() { fw.arm_progress_watchdog(); }
    };
}

unsafe extern "C" fn classic_coalesce_timer_cb(ctx: *mut c_void) -> u64 {
    if ctx.is_null() {
        return 0;
    }
    // SAFETY: `ctx` is a live `Firmware` pointer until `hrtimer_disable`/`hrtimer_destroy`.
    let fw = unsafe { &*(ctx as *const Firmware) };
    fw.flush_classic_tx_coalesced_ctx(true);
    0
}

unsafe extern "C" fn tier3_recheck_timer_cb(ctx: *mut c_void) -> u64 {
    if ctx.is_null() {
        return 0;
    }
    // SAFETY: `ctx` is a live `Firmware` pointer until `hrtimer_disable`/`hrtimer_destroy`.
    let fw = unsafe { &*(ctx as *const Firmware) };
    let state = {
        let guard = fw.tier3.lock();
        guard.as_ref().map(|rt| {
            let (cs, c_ep) = rt.completed_compute_stamps();
            let (rs, r_ep) = rt.completed_render_stamp();
            let due = rt.recheck_due();
            let needs_work = rt.recovery_phase_open();
            let telem = rt.telemetry_rings_need_drain();
            (cs, c_ep, rs, r_ep, due, needs_work, telem)
        })
    };
    let Some((cs, c_ep, rs, r_ep, due, needs_work, telem)) = state else {
        fw.tier3_recheck_step.store(0, Ordering::Relaxed);
        return 0;
    };
    let retired = fw.retire_tier3_slots_values(cs, rs);
    if needs_work || telem {
        queue_work(&fw.tier3_event_work);
    }
    let cur_step = fw.tier3_recheck_step.load(Ordering::Relaxed);
    let cur_ep = fw.tier3_epilogue_tries.load(Ordering::Relaxed);
    let (next_ns, next_step, next_ep) = crate::v27_2_rt::tier3_recheck_next_epilogue(
        due,
        retired != 0,
        c_ep || r_ep,
        cur_step,
        cur_ep,
    );
    fw.tier3_recheck_step.store(next_step, Ordering::Relaxed);
    fw.tier3_epilogue_tries.store(next_ep, Ordering::Relaxed);
    next_ns.unwrap_or(0)
}

struct V26Buffers {
    views: KVec<FwObj>,
    fw_area: FwObj,
    aux: FwObj,
    aon: FwObj,
    policy: FwObj,
    power_state: FwObj,
    power_cfg: FwObj,
    hwdata: FwObj,
}

struct OwnedInitData {
    _objs: KVec<FwObj>,
    _v26: Option<KBox<V26Buffers>>,
    bundle_idx: Option<usize>,
    sksm_rings_idx: Option<usize>,
    comp_ring0_idx: Option<usize>,
    comp_ring1_idx: Option<usize>,
    data: InitData,
}

struct QidPool {
    bitmap: [u64; 2], /* 128 QIDs: [0..32) and [64..96) render TA/FS pairs, [32..64) compute */
}

pub(crate) enum SlotFinish {
    IfIdle,
    Always,
}

pub(crate) struct SlotEntry {
    slot: Arc<StampSlot>,
    m5_compute: bool,
    user_stamp_cpu: usize,
    asid: u32,
    aux_qid: u32,
    reg_gen: u64,
    watch: Option<ProgressWatch>,
    tiling_seen: u32,
    head: HeadWatch,
    classic_wait: ClassicWait,
    failed: Option<FailedHead>,
}

impl SlotEntry {
    /// The caller holds the slots lock across the idle check and removal. A graph being
    /// quarantined has no more submitters, but its pending stamps can still retire in IRQ. Work
    /// the watchdog failed keeps its entry too: it holds up other VMs until it is off the GPU, and
    /// `gone` remembers it for a while after that.
    pub(crate) fn detach(
        entry: &mut Option<Self>, ev: u32, active: &ActiveSlotMask, aliases: &AuxSlotAliases,
        gone: &mut GoneHeads, now: u64, mode: SlotFinish,
    ) -> Option<Self> {
        let e = entry.as_ref()?;
        if matches!(mode, SlotFinish::IfIdle) && (e.slot.in_flight() != 0 || e.failed.is_some()) {
            return None;
        }
        active.clear(ev);
        let ent = entry.take()?;
        aliases.clear_for(ent.aux_qid, ev);
        gone.keep(&ent, now);
        Some(ent)
    }

    pub(crate) fn finish(&self, hw_stamp: u64) {
        self.slot.retire_hardirq(hw_stamp, shim::timer_counter());
        self.slot.abort_all(ECANCELED);
        self.slot.drain_retired_timestamps();
    }

    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    pub(crate) fn for_test(slot: Arc<StampSlot>, aux_qid: u32) -> Self {
        Self {
            slot, m5_compute: false, user_stamp_cpu: 0, asid: 0, aux_qid, reg_gen: 0,
            watch: None, tiling_seen: 0, head: HeadWatch::default(),
            classic_wait: ClassicWait::default(), failed: None,
        }
    }

    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    pub(crate) fn for_vm_test(slot: Arc<StampSlot>, asid: u32) -> Self {
        Self { asid, ..Self::for_test(slot, u32::MAX) }
    }
}

#[pin_data(PinnedDrop)]
pub(crate) struct Firmware {
    raw_dev: *mut bindings::device,
    spec: &'static ChipSpec,
    profile: &'static AbiProfile,
    uat: Arc<Uat>,
    ledger: Arc<crate::gem::Ledger>,
    #[pin]
    _cached_pool: kernel::debugfs::File<CachedPoolView>,
    debugfs_state: Arc<DebugfsState>,
    _debugfs_files: Pin<KBox<DebugfsFiles>>,
    pool: Arc<FwPool>,
    _sgx: IoRegion,
    _asc: IoRegion,
    sgx_phys: u64,
    sgx_base: *mut u8,
    sgx_size: u64,
    asc_base: *mut u8,
    asc_size: u64,
    mbox_pri: *mut AppleMbox,
    mbox_sec: *mut AppleMbox,

    rtk_pri: AtomicU64,
    rtk_sec: AtomicU64,
    rtk_users: AtomicU32,
    cookie_pri: AtomicU64,
    cookie_sec: AtomicU64,
    rtkit_iova_cursor: AtomicU64,

    event_state_ptr: AtomicU64,
    event_ring_ptr: AtomicU64,
    sec_event_state_ptr: AtomicU64,
    sec_event_ring_ptr: AtomicU64,
    trace_state_ptr: AtomicU64,
    sec_trace_state_ptr: AtomicU64,
    stats_state_ptr: AtomicU64,
    sec_stats_state_ptr: AtomicU64,
    stats_draining: AtomicBool,
    last_report_drain_ns: AtomicU64,
    state_mhz: Option<&'static [u32]>,
    opp_mhz: [AtomicU32; STATS_STATE_CAP],
    opp_mhz_len: AtomicU32,
    pstate: FwPstate,
    #[pin]
    agx_stats: SpinLockIrq<KBox<AgxStats>>,
    v26_temp_epoch_gen: AtomicU32,
    v26_temp_need_bump: AtomicBool,
    priv_cpu_ptr: AtomicU64,
    priv_gpu_va: AtomicU64,
    classic_sched_ctx_va: AtomicU64,
    sksm_zero_cpu: AtomicU64,
    sksm_csched_va: AtomicU64,
    sksm_qos: Arc<SksmQos>,
    sksm_pp_cpu: AtomicU64,
    sksm_pb_cpu: AtomicU64,
    sksm_bundle_cpu: AtomicU64,
    sksm_policy_cpu: AtomicU64,
    m5_status_cfg_cpu: AtomicU64,
    m5_hist_seq: AtomicU32,
    m5_hist_gen: AtomicU32,
    m5_hist_period: AtomicU64,
    m5_hist_count: AtomicU64,
    #[pin]
    clpc_ctx: SpinLockIrq<Option<Arc<shim::ClpcGuard>>>,
    #[pin]
    clpc_set_lock: Mutex<()>,
    #[pin]
    m5_effort: SpinLockIrq<power::M5Effort>,
    m5_effort_fast: power::M5EffortFastpath,
    clpc_raw: AtomicU64,
    clpc_poking: AtomicU32,
    /// Lock order: `event_lock -> pmp_floor_busy -> slots -> StampSlot::inner`.
    #[pin]
    pmp_floor_busy: SpinLockIrq<bool>,
    feed: FeedDetector,
    feed_qos: AtomicU64,
    feed_work: AtomicU64,
    rx_util_applied: AtomicI32,
    wait_util_min: u32,
    backlog_util_min: u32,
    backlog_pool: Arc<shim::BacklogPool>,
    sgx_2104: AtomicU32,
    sgx_210c: AtomicU32,
    g18_sma_masks: [u64; 4],
    g18_dir_lanes: u32,
    g18_cores_per_cluster: u32,
    sksm_compute_active: AtomicBool,
    m5_gating_held: AtomicBool,

    shmem_ready: AtomicI32,
    crashed: AtomicI32,
    init_acked: AtomicBool,
    power_on_done: AtomicBool,
    healthy: AtomicBool,
    shutdown_done: AtomicBool,
    halted: AtomicBool,
    fault_count: AtomicU64,
    fault_banks: usize,
    fw_event_log_budget: AtomicU32,
    fw_event_log_last_tick: AtomicU64,
    reset_gen: AtomicU64,
    classic_recovery_work: AtomicU64,
    classic_reclaim_work: AtomicU64,
    /// Lock order: `classic_cooling -> classic_power -> slots -> StampSlot::inner`
    /// and `event_lock -> classic_power -> slots -> StampSlot::inner`.
    #[pin]
    classic_power: SpinLockIrq<KBox<ClassicPower>>,
    #[pin]
    classic_cooling: Mutex<ClassicCooling>,
    classic_power_work: AtomicU64,
    classic_scrub_work: AtomicU64,
    /// The open VMs whose idle render pools the scrub work frees.
    idle_vms: SetOnce<crate::file::Candidates>,
    classic_waiter_work: AtomicU64,
    classic_power_steady: AtomicU64,
    classic_globals_cpu: AtomicU64,
    power_epoch: Instant<Monotonic>,
    classic_recovery_active: AtomicBool,
    /// Tier 3 (G13/G14 firmware 27.2) runtime, set once `boot_tier3` succeeds.
    #[pin]
    tier3: SpinLockIrq<Option<Arc<crate::v27_2_rt::Tier3Runtime>>>,
    tier3_event_work: AtomicU64,
    tier3_recheck_timer: AtomicU64,
    classic_coalesce_timer: AtomicU64,
    classic_doorbell_work: AtomicU64,
    classic_doorbell_retry_mask: AtomicU32,
    classic_doorbell_retry_active: AtomicBool,
    #[pin]
    classic_doorbell_lock: Mutex<()>,
    classic_coalesce_err: AtomicI32,
    tier3_recheck_step: AtomicU8,
    tier3_epilogue_tries: AtomicU8,
    tier3_open_queues: AtomicU32,
    /// Tier 3 VMs whose last queue closed before firmware was done with them.
    #[pin]
    tier3_parked: ParkedVms<crate::vm::Vm>,
    progress_watchdog: AtomicU64,
    wedged_work: AtomicU64,
    kick_in_flight: AtomicU32,
    classic_last_fault_info: AtomicU64,
    classic_last_fault_addr: AtomicU64,
    /// The fault registers of the last RESTART event are still to be read, by the recovery
    /// worker: under [`PoweredAccess::AutoPmHold`] they cannot be read safely in the IRQ.
    classic_fault_read_deferred: AtomicBool,
    #[pin]
    classic_auto_pm: Mutex<ClassicAutoPm>,
    classic_last_blamed_qid: AtomicI32,
    classic_last_blamed_gen: AtomicU64,
    classic_last_fault_gen: AtomicU64,
    slot_reg_gen: AtomicU64,
    sksm_rt_worker: AtomicU64,
    sksm_event_work: AtomicU64,
    sksm_parked: AtomicBool,
    event_pass_work: AtomicU64,
    sksm_shrink_work: AtomicU64,
    sksm_scrub_work: AtomicU64,
    pressure_shrink: AtomicBool,
    channel_ack_work: AtomicU64,
    m5_idle_work: AtomicU64,
    m5_last_busy: AtomicU64,
    m5_thermal_work: AtomicU64,
    m5_thermal_armed: AtomicBool,
    m5_thermal_active: AtomicBool,
    m5_thermal_last_activity_ns: AtomicU64,
    #[pin]
    m5_thermal: Mutex<KBox<M5ThermalState>>,
    render_release_pending: AtomicBool,
    sksm_pb_token: AtomicU64,
    #[pin]
    sksm_pblock_cpu: Mutex<KBox<[usize; MAX_QIDS as usize]>>,
    sksm_queue_va: KBox<[AtomicU64; MAX_QIDS as usize]>,

    #[pin]
    init_store: Mutex<Option<KBox<OwnedInitData>>>,
    #[pin]
    wedge_target: Mutex<Option<ARef<crate::driver::AuroraDrmDevice>>>,
    #[pin]
    classic_boot_graph: Mutex<Option<FwObj>>,
    #[pin]
    classic_base_bound: Mutex<ScsBinding>,
    classic_base_bound_ptr: AtomicU64,
    classic_base_has_replaced: AtomicBool,
    #[pin]
    classic_comp_pipes: Mutex<KBox<[Option<KBox<ClassicCompPipe>>; CLASSIC_COMP_MAX_PIPES]>>,
    #[pin]
    classic_producers: SpinLockIrq<KBox<[Option<Arc<ClassicPipePin>>; MAX_QIDS as usize]>>,
    #[pin]
    classic_render_pipes: Mutex<KBox<ClassicRenderPipePool>>,
    #[pin]
    quarantined_classic_comp: Mutex<KBox<[Option<ClassicCompQuarantine>; CLASSIC_COMP_MAX_PIPES]>>,
    #[pin]
    quarantined_classic_render:
        Mutex<KBox<[Option<ClassicRenderQuarantine>; CLASSIC_RENDER_MAX_PAIRS]>>,
    classic_quarantine_waiting: QuarantineWaiting,
    #[pin]
    classic_engine_track: SpinLockIrq<KBox<ClassicEngineTrack>>,
    classic_waiter_count: AtomicU32,
    #[pin]
    classic_scs_bound: Mutex<KBox<[ScsBinding; crate::vm::CLASSIC_SCS_UNITS]>>,
    progress: shim::Progress,
    #[pin]
    mesh_admission: Mutex<Admission<Job>>,
    mesh_busy: AtomicBool,
    #[pin]
    sksm_comp_graphs:
        Mutex<KBox<IdlePool<KBox<crate::queue::SksmComputeGraph>, SKSM_COMP_GRAPH_SLOTS>>>,
    /// ASID of the compute graph popped by `take_comp_scrub`, updated under `sksm_comp_graphs`.
    sksm_comp_scrub_asid: AtomicU32,
    #[pin]
    killed_sched_pages: Mutex<KilledSchedPages>,
    #[pin]
    sksm_render_graphs: Mutex<KBox<SksmRenderGraphPool>>,
    #[pin]
    quarantined_sksm_comp:
        Mutex<KBox<[Option<KBox<crate::queue::SksmComputeGraph>>; SKSM_COMP_GRAPH_SLOTS]>>,
    #[pin]
    quarantined_sksm_render:
        Mutex<KBox<[Option<KBox<crate::queue::SksmRenderGraph>>; SKSM_RENDER_GRAPH_SLOTS]>>,
    sksm_quarantine_waiting: QuarantineWaiting,
    #[pin]
    held_kills: Mutex<KVec<HeldKill>>,
    kill_beside_at: AtomicU64,
    sksm_queues: AtomicU32,
    /// Queues that wait for their first render graph (`Queue::park_retry`).
    first_graph_waits: AtomicU32,
    #[pin]
    render_sibling_owners: Mutex<KVec<crate::queue::SiblingOwner>>,
    /// Open SKSM queues (M5/M6 and G17P), whose idle dynamic pools, render graph, or compute QID
    /// another client may vacate or park under pressure (`queue::vacate_one_sksm_pool`,
    /// `queue::park_idle_queue`).
    #[pin]
    sksm_park_owners: Mutex<KVec<crate::queue::SiblingOwner>>,
    /// Held by the client that parks an idle queue's graph or QID until its own checkout took
    /// what it freed (`Queue::park_retry`), so another waiting client does not take it first.
    #[pin]
    sksm_park_turn: Mutex<()>,
    #[pin]
    sksm_target_arena: Mutex<VaArena>,
    #[pin]
    sksm_pool_arenas: Mutex<[VaArena; 2]>,
    #[pin]
    sksm_tvb_queue: SpinLockIrq<KBox<TvbGrowQueue>>,
    #[pin]
    vacated_pools: SpinLockIrq<KBox<VacatedPoolHistory>>,
    #[pin]
    classic_tx: SpinLockIrq<KBox<ClassicTxState>>,
    #[pin]
    classic_devctl_prod: Mutex<u32>,
    classic_draws: AtomicU64,
    classic_computes: AtomicU64,
    classic_initbm_live: Arc<AtomicU32>,
    #[pin]
    sksm_tx: Mutex<KBox<SksmTxState>>,
    /// Last fragment kick `(fs_qid << 40) | (kick_ts & 0xff_ffff_ffff)` published on a J813/J704
    /// board: every cross-pair TA kick waits on it with class 2 (stock `CrossPairOrder::All`).
    /// Taken before `sksm_tx`.
    #[pin]
    pub(crate) j813_last_fragment: Mutex<u64>,
    sksm_last_retire_ns: AtomicU64,
    #[pin]
    sksm_wedge: Mutex<SksmWedgeTracker>,
    #[pin]
    qids: SpinLockIrq<QidPool>,
    qid_ts: KBox<[AtomicU64; MAX_QIDS as usize]>,
    #[pin]
    killed_cookies: SpinLockIrq<KBox<KilledCookies>>,
    #[pin]
    channel_acks: SpinLockIrq<KBox<ChannelAcks>>,
    #[pin]
    channel_ack_post: Mutex<()>,
    #[pin]
    idle_fl: SpinLockIrq<KBox<IdleFlTable>>,
    #[pin]
    idle_fl_post: Mutex<()>,
    event7_logged: AtomicBool,
    #[pin]
    slots: SpinLockIrq<KBox<[Option<SlotEntry>; MAX_QIDS as usize]>>,
    /// Taken inside `slots`.
    #[pin]
    gone_heads: SpinLockIrq<GoneHeads>,
    active_slots: ActiveSlotMask,
    aux_slot_aliases: AuxSlotAliases,
    #[pin]
    event_lock: SpinLockIrq<()>,
    comp_records_cpu: AtomicU64,
    /// Taken before `slots`.
    #[pin]
    comp_scan: SpinLockIrq<CompScan>,
    open_files: AtomicU32,
    #[pin]
    stage_a: Mutex<KBox<crate::sleep::StageAController>>,
    #[pin]
    stage_a_sram: Mutex<Option<crate::sleep::SramSnapshot>>,
    stage_a_commit: AtomicU64,
    stage_a_saved_ps: AtomicU32,
    sleep_paused: AtomicBool,
    sleep_drained: AtomicBool,
    /// With `sleep_paused`: the sleep was refused and firmware stays stopped until the next one.
    sleep_refused: AtomicBool,
    s2idle_paused: AtomicBool,
    sleep_epoch: AtomicU64,
    hib_state: AtomicU8,
}

pub(crate) struct ClientOpenGuard(Arc<Firmware>);

impl Drop for ClientOpenGuard {
    fn drop(&mut self) { self.0.open_files.fetch_sub(1, Ordering::AcqRel); }
}

// SAFETY: All interior pointers are synchronized by atomics, leaf SpinLockIrq, or Mutex.
unsafe impl Send for Firmware {}

// SAFETY: Concurrent access is strictly synchronized.
unsafe impl Sync for Firmware {}

struct RtkGuard<'a> {
    fw: &'a Firmware,
    ptr: *mut bindings::apple_rtkit,
}

impl Drop for RtkGuard<'_> {
    fn drop(&mut self) { self.fw.rtk_users.fetch_sub(1, Ordering::Release); }
}

// Keep per-queue accounting initialization out of the firmware boot frame.
#[inline(never)]
fn new_sksm_qos() -> Result<Arc<SksmQos>> {
    Arc::pin_init(SksmQos::new(), GFP_KERNEL)
}

#[inline(never)]
fn new_owned_init_data(profile: &'static AbiProfile) -> Result<KBox<OwnedInitData>> {
    KBox::init(
        init!(OwnedInitData {
            _objs: KVec::new(),
            _v26: None,
            bundle_idx: None,
            sksm_rings_idx: None,
            comp_ring0_idx: None,
            comp_ring1_idx: None,
            data: InitData {
                profile,
                root: FwBuf::empty(),
                region_a: FwBuf::empty(),
                fwctl: FwBuf::empty(),
                log_buf: FwBuf::empty(),
                bundle: FwBuf::empty(),
                sksm_rings: FwBuf::empty(),
                priv_cluster: FwBuf::empty(),
                hwdata_b: FwBuf::empty(),
                policy: FwBuf::empty(),
                qos: FwBuf::empty(),
                zero_page: FwBuf::empty(),
                pb_desc: FwBuf::empty(),
                page_pool_desc: FwBuf::empty(),
                comp_ring0: FwBuf::empty(),
                comp_ring1: FwBuf::empty(),
                lower_uma: FwBuf::empty(),
                lower_param: FwBuf::empty(),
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
            },
        }),
        GFP_KERNEL,
    )
    .map_err(Into::into)
}

/// Both G17P firmware protocols use the fabric bridge on shutdown.
pub(crate) const fn shutdown_writes_g17_gating(spec: &ChipSpec) -> bool {
    !spec.is_classic_or_tier3() && spec.has_flag(CHIP_F_FABRIC_BRIDGE)
}

impl Firmware {
    #[inline(always)]
    pub(crate) fn dev(&self) -> Option<&kernel::device::Device> {
        (!self.raw_dev.is_null()).then(|| {
            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
            unsafe { kernel::device::Device::from_raw(self.raw_dev) }
        })
    }

    fn pri_ctrl_state(&self) -> *mut FwRingState {
        self.init_store.lock().as_ref().map_or(core::ptr::null_mut(), |o| o.data.pri_ctrl_state)
    }

    #[inline(always)]
    fn sgx_rmw32(&self, off: usize, clear: u32, set: u32, readback: bool) {
        if self.sgx_base.is_null() || self.sgx_size < (off + 4) as u64 { return; }
        // SAFETY: bounds checked above.
        unsafe {
            let p = self.sgx_base.add(off).cast::<u32>();
            let v = core::ptr::read_volatile(p);
            core::ptr::write_volatile(p, (v & !clear) | set);
            if readback { let _ = core::ptr::read_volatile(p); }
        }
    }

    fn publish_init_ptrs(&self, d: &InitData) {
        store_ptr(&self.event_state_ptr, d.event_state);
        store_ptr(&self.event_ring_ptr, d.event_ring);
        store_ptr(&self.sec_event_state_ptr, d.sec_event_state);
        store_ptr(&self.sec_event_ring_ptr, d.sec_event_ring);
        store_ptr(&self.priv_cpu_ptr, d.priv_cluster.cpu);
        self.priv_gpu_va.store(d.priv_cluster.gpu_va, Ordering::Release);
    }

    fn poll_boot(&self, iters: u32, us: i64, mut done: impl FnMut() -> bool) -> Result {
        for _ in 0..iters {
            if self.crashed.load(Ordering::Acquire) != 0 { return Err(EIO); }
            if done() { return Ok(()); }
            fsleep(Delta::from_micros(us));
        }
        Err(if self.crashed.load(Ordering::Acquire) != 0 { EIO } else { ETIMEDOUT })
    }

    fn acquire_rtk_pri(&self) -> Option<RtkGuard<'_>> {
        self.rtk_users.fetch_add(1, Ordering::AcqRel);
        /* Pair with `Firmware::shutdown()` clearing `rtk_pri` before reading `rtk_users`. */
        core::sync::atomic::fence(Ordering::SeqCst);
        let ptr = self.rtk_pri.load(Ordering::Acquire) as *mut bindings::apple_rtkit;
        if ptr.is_null() {
            self.rtk_users.fetch_sub(1, Ordering::Release);
            return None;
        }
        Some(RtkGuard { fw: self, ptr })
    }

    /// Quarantine precedes ContextKill. Leave live fences and the sleep drain active
    /// until the stamps retire or leave_quarantine() can safely finish the slot.
    pub(crate) fn finish_slot_if_idle(&self, ev: u32) {
        self.finish_slot_inner(ev, SlotFinish::IfIdle);
    }

    pub(crate) fn finish_slot(&self, ev: u32) {
        self.finish_slot_inner(ev, SlotFinish::Always);
    }

    fn finish_slot_inner(&self, ev: u32, mode: SlotFinish) {
        if ev >= MAX_QIDS { return; }
        let (ent, idle) = {
            let mut slots = self.slots.lock();
            let ent = SlotEntry::detach(
                &mut slots[ev as usize], ev, &self.active_slots, &self.aux_slot_aliases,
                &mut self.gone_heads.lock(), crate::fence::now_ns(), mode,
            );
            (ent, slots[ev as usize].as_ref().is_some_and(|e| e.slot.in_flight() == 0))
        };
        if let Some(ent) = ent {
            // SAFETY: as in `retire_qid_hardirq`; the caller still holds the pipe or graph.
            let hw_stamp = unsafe { Self::read_user_stamp(&ent) };
            ent.finish(hw_stamp);
        } else if !idle {
            return;
        }
        if self.spec.is_classic() {
            self.classic_wake_next_waiter();
        }
        self.maybe_clear_pmp_gpu_busy();
        self.arm_m5_gating_idle_if_needed(self.m5_gating_held.load(Ordering::Acquire));
    }

    pub(crate) fn map_lower_pages(&self, lower_gva: u64, pages: &[u64]) -> Result {
        if !pages.is_empty() {
            self.uat.map_lower_fw_pages(lower_gva, pages, PTE_GPU_SHARED_RW)?;
        }
        self.uat.sync_and_mirror();
        Ok(())
    }

    /// Map a contiguous SKSM USC pool backing in `kernel_lower_pt` split at `table_bytes`
    /// (page-aligned): `[0, table_bytes)` uncached (`PTE_GPU_SHARED_RW`, CPU-seeded tables) and
    /// `[table_bytes, len)` GPU L2 + SLC write-back cached (`PTE_GPU_CACHED_RW`, GPU-only USC
    /// scratch and RT traversal blocks), matching the client VM's split cacheability.
    pub(crate) fn map_lower_split_pool_pages(
        &self, lower_gva: u64, pages: &[u64], table_bytes: usize,
    ) -> Result {
        if table_bytes % PAGE_SIZE != 0 {
            return Err(EINVAL);
        }
        let split = table_bytes / PAGE_SIZE;
        if split > pages.len() {
            return Err(EINVAL);
        }
        if !pages.is_empty() {
            self.uat.map_lower_fw_pages_with(lower_gva, pages, |i| {
                if i < split {
                    PTE_GPU_SHARED_RW
                } else {
                    PTE_GPU_CACHED_RW
                }
            })?;
        }
        self.uat.sync_and_mirror();
        Ok(())
    }

    #[inline]
    pub(crate) fn sync_and_tlbi_fw(&self) { self.uat.sync_and_mirror(); }

    pub(crate) fn unmap_lower_range(&self, va: u64, size: u64) {
        if va != 0 && size != 0 { self.uat.unmap_lower_fw_range(va, size); }
    }

    pub(crate) fn unmap_lower_ranges(&self, ranges: &[(u64, u64)]) {
        if !ranges.is_empty() { self.uat.unmap_lower_fw_ranges(ranges); }
    }

    pub(crate) fn map_fw_pages(&self, pages: &[u64], gpu_accessible: bool) -> Result<u64> {
        let pte = if gpu_accessible { PTE_GPU_FW_SHARED_RW } else { PTE_FW_SHARED_RW };
        self.pool.map_pages(pages, pte)
    }

    /// Unmaps what [`Self::map_fw_pages`] mapped and gives its VA back once no TLB holds it.
    pub(crate) fn unmap_fw_pages(&self, gpu_va: u64, size: usize) {
        if gpu_va != 0 { self.pool.recycle(gpu_va, size); }
    }

    #[inline]
    pub(crate) fn classic_sched_ctx_va(&self) -> u64 {
        self.classic_sched_ctx_va.load(Ordering::Acquire)
    }

    #[inline]
    fn classic_activity_va(&self, off: u64) -> u64 {
        let base = self.priv_gpu_va.load(Ordering::Acquire);
        if base != 0 { base + off } else { 0 }
    }

    #[inline]
    pub(crate) fn classic_ta_activity_va(&self) -> u64 { self.classic_activity_va(0x2c004) }

    #[inline]
    pub(crate) fn classic_fs_activity_va(&self) -> u64 { self.classic_activity_va(0x2d008) }

    #[inline]
    pub(crate) fn classic_compute_activity_va(&self) -> u64 { self.classic_activity_va(0x2f000) }

    pub(crate) fn alloc_qid(&self) -> Result<u32> {
        let is_classic = self.spec.is_classic();
        if is_classic { self.reclaim_quarantined_classic(); }
        let floor: u32 = if is_classic { 0 } else { SKSM_COMP_QID_BASE };
        let limit: u32 = if is_classic {
            CLASSIC_COMP_MAX_PIPES as u32
        } else { SKSM_COMP_QID_BASE + SKSM_COMP_GRAPH_SLOTS as u32 };
        let mut waited = 0u32;
        loop {
            let avoid = if is_classic {
                let pipes = self.classic_comp_pipes.lock();
                let mut mask = 0u128;
                for (i, p) in pipes.iter().enumerate() {
                    if i < 128 && p.as_ref().is_some_and(|p| p.pin.pin_count() > 0) {
                        mask |= 1u128 << i;
                    }
                }
                mask
            } else {
                avoid_mask(self.killed_sched_pages.lock().killed_mask(), self.spec.is_m5_family())
            };
            {
                let mut g = self.qids.lock();
                if let Some(q) = pick_qid(&g.bitmap, floor..limit, avoid) {
                    g.bitmap[(q / 64) as usize] |= 1u64 << (q % 64);
                    return Ok(q);
                }
            }
            if !is_classic || waited >= 250 || !self.is_healthy() { return Err(ENOSPC); }
            waited += 1;
            fsleep(Delta::from_millis(2));
        }
    }

    pub(crate) fn alloc_render_qid_pair(&self) -> Result<(u32, u32)> {
        let avoid = avoid_mask(
            self.killed_sched_pages.lock().killed_mask(), self.spec.is_m5_family(),
        );
        let mut g = self.qids.lock();
        let free = |g: &QidPool, ta: u32, fs: u32| {
            let mask = (1u64 << (ta % 64)) | (1u64 << (fs % 64));
            g.bitmap[(ta / 64) as usize] & mask == 0
        };
        let pairs = || (0..SKSM_RENDER_GRAPH_SLOTS as u32).map(sksm_render_pair_qids);
        let pick = pairs().find(|&(ta, fs)| free(&g, ta, fs) && avoid & (1u128 << fs) == 0)
            .or_else(|| pairs().find(|&(ta, fs)| free(&g, ta, fs)));
        let (ta, fs) = pick.ok_or(ENOSPC)?;
        g.bitmap[(ta / 64) as usize] |= (1u64 << (ta % 64)) | (1u64 << (fs % 64));
        Ok((ta, fs))
    }

    #[inline]
    pub(crate) fn qid_last_ts(&self, qid: u32) -> u64 {
        if qid < MAX_QIDS { self.qid_ts[qid as usize].load(Ordering::Acquire) } else { 0 }
    }

    #[inline]
    pub(crate) fn qid_next_ts(&self, qid: u32) -> (u64, u64) {
        if qid < MAX_QIDS {
            let prev = self.qid_ts[qid as usize].fetch_add(1, Ordering::AcqRel);
            (prev, prev + 1)
        } else { (0, 1) }
    }

    pub(crate) fn free_qid(&self, qid: u32) {
        if qid < MAX_QIDS {
            let mut g = self.qids.lock();
            g.bitmap[(qid / 64) as usize] &= !(1u64 << (qid % 64));
        }
    }

    #[inline(never)]
    pub(crate) fn register_slot(
        &self, ev: u32, slot: Arc<StampSlot>, user_stamp_cpu: usize, asid: u32, aux_qid: u32,
        watch: Option<ProgressWatch>,
    ) {
        if ev < MAX_QIDS && user_stamp_cpu != 0 {
            let alias_aux = watch.as_ref().is_some_and(|w| w.tiling_stamp_cpu != 0);
            let tiling_seen = watch.as_ref().filter(|w| w.tiling_stamp_cpu != 0)
                // SAFETY: a watched tiling stamp cell lives as long as the registration.
                .map_or(0, |w| unsafe { Self::read_stamp_word(w.tiling_stamp_cpu as *mut u8) });
            let _old = {
                let mut slots = self.slots.lock();
                if let Some(old) = slots[ev as usize].as_ref() {
                    self.aux_slot_aliases.clear_for(old.aux_qid, ev);
                }
                let active = slot.in_flight() > 0;
                let reg_gen = self.slot_reg_gen.fetch_add(1, Ordering::Relaxed);
                let old = slots[ev as usize].replace(SlotEntry {
                    slot, m5_compute: self.spec.is_m5_family() && aux_qid == u32::MAX,
                    user_stamp_cpu, asid, aux_qid, reg_gen, watch, tiling_seen,
                    head: HeadWatch::default(), classic_wait: ClassicWait::default(),
                    failed: None,
                });
                if let Some(old) = old.as_ref() {
                    self.gone_heads.lock().keep(old, crate::fence::now_ns());
                }
                if alias_aux {
                    self.aux_slot_aliases.set(aux_qid, ev);
                }
                if active {
                    self.active_slots.set(ev);
                } else {
                    self.active_slots.clear(ev);
                }
                old
            };
        }
    }

    pub(crate) fn stopped_error(&self) -> Error {
        if self.shutdown_done.load(Ordering::Acquire) { ENODEV } else { EIO }
    }

    #[inline]
    pub(crate) fn spec(&self) -> &'static ChipSpec { self.spec }

    pub(crate) fn is_healthy(&self) -> bool {
        self.healthy.load(Ordering::Acquire) && self.crashed.load(Ordering::Acquire) == 0
    }

    #[inline]
    pub(crate) fn stopped(&self) -> bool {
        self.crashed.load(Ordering::Acquire) != 0 || self.halted.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn compute_ti_spill_launch(&self) -> bool { self.profile.compute_ti_spill_launch }

    pub(crate) fn fw_version(&self) -> (u32, u32, u32) {
        (self.profile.major, self.profile.minor, self.profile.patch)
    }

    #[inline]
    pub(crate) fn reset_generation(&self) -> u64 { self.reset_gen.load(Ordering::Acquire) }

    pub(crate) fn sleep_epoch(&self) -> u64 { self.sleep_epoch.load(Ordering::Acquire) }

    pub(crate) fn try_open_client(self: &Arc<Self>) -> Result<ClientOpenGuard> {
        let g = self.stage_a.lock();
        if !g.allows_open() { return Err(EBUSY); }
        self.open_files.fetch_add(1, Ordering::AcqRel);
        drop(g);
        Ok(ClientOpenGuard(self.clone()))
    }

    pub(crate) fn shutdown(&self) {
        if self.shutdown_done.swap(true, Ordering::AcqRel) { return; }
        if !self.raw_dev.is_null() { shim::stage_a_sysfs_unregister(self.raw_dev); }
        /* Firmware that a refused sleep left stopped answers no shutdown handshake. */
        let parked = self.sleep_refused.load(Ordering::Acquire);
        let was_healthy = self.healthy.swap(false, Ordering::AcqRel) && !parked;
        self.unpause_sleep();
        let pending_commit: *mut c_void = swap_ptr(&self.stage_a_commit);
        if !pending_commit.is_null() {
            let mut saved = 0u32;
            let _ = shim::sleep_commit_finish(pending_commit, &mut saved);
        }
        let works: [*mut shim::WorkCtx; 4] = [
            swap_ptr(&self.classic_recovery_work), swap_ptr(&self.classic_reclaim_work),
            swap_ptr(&self.sksm_event_work), swap_ptr(&self.event_pass_work),
        ];
        self.feed.begin_shutdown();
        let feed_work: *mut shim::WorkCtx = swap_ptr(&self.feed_work);
        let tier3_work: *mut shim::WorkCtx = swap_ptr(&self.tier3_event_work);
        let feed_qos: *mut shim::FeedQosCtx = swap_ptr(&self.feed_qos);
        shim::feed_qos_begin_stop(feed_qos);
        for w in works { shim::work_disable(w); }
        shim::work_disable(feed_work);
        shim::work_disable(tier3_work);
        shim::feed_qos_destroy(feed_qos);
        shim::hrtimer_disable(load_ptr(&self.tier3_recheck_timer));
        shim::hrtimer_disable(load_ptr(&self.classic_coalesce_timer));
        self.discard_classic_tx_coalesced();
        let classic_doorbell_work: *mut shim::WorkCtx = swap_ptr(&self.classic_doorbell_work);
        shim::work_disable(classic_doorbell_work);
        for dw in [
            &self.sksm_shrink_work, &self.sksm_scrub_work,
            &self.channel_ack_work, &self.progress_watchdog,
        ] { shim::delayed_work_cancel(load_ptr(dw)); }
        let ww: *mut shim::WorkCtx = swap_ptr(&self.wedged_work);
        shim::work_disable(ww);
        drop(self.wedge_target.lock().take());
        shim::delayed_work_cancel(self.m5_idle_work());
        self.stop_m5_thermal();
        shim::delayed_work_cancel(self.classic_power_work());
        self.sksm_clpc_busy_clear();
        shim::delayed_work_cancel(self.classic_scrub_work());
        shim::delayed_work_cancel(self.classic_waiter_work());
        self.abort_all_slots(ENODEV);
        self.force_clear_pmp_gpu_busy();
        self.set_clpc_ctx(None);
        let is_classic = self.spec.is_classic();
        /* Tier 3 owns its RTKit shutdown handshake and queue teardown. */
        if self.spec.is_tier3() {
            for &ev in crate::v27_2_rt::COMP_EVENT_SLOTS.iter() {
                self.finish_slot(ev);
            }
            self.finish_slot(crate::v27_2_rt::FS_EVENT_SLOT);
        }
        let tier3_rt = self.tier3.lock().take();
        if let Some(rt) = tier3_rt.as_ref() {
            if was_healthy {
                rt.shutdown(&self.crashed);
            } else {
                rt.abort_for_shutdown();
            }
        }
        let pri: *mut bindings::apple_rtkit = swap_ptr(&self.rtk_pri);
        let sec: *mut bindings::apple_rtkit = swap_ptr(&self.rtk_sec);
        /* Pair with `acquire_rtk_pri()` and wait for active RTKit / kick callers to finish. */
        core::sync::atomic::fence(Ordering::SeqCst);
        for _ in 0..25_000u32 {
            if self.rtk_users.load(Ordering::Acquire) == 0
                && self.kick_in_flight.load(Ordering::Acquire) == 0 { break; }
            fsleep(Delta::from_micros(200));
        }
        shim::delayed_work_cancel(self.m5_idle_work());
        {
            let _tx = self.sksm_tx.lock();
            self.release_m5_gating_hold();
        }
        /* Phase A: Quiesce GFX first then GFX1 on Classic; reversed on SKSM. */
        let idle_allowed = self.spec.idle_power_off();
        if idle_allowed && was_healthy { self.withdraw_auto_pm(); }
        if !pri.is_null() && is_classic && was_healthy && !idle_allowed {
            let devctl = self.init_store.lock().as_ref()
                .map(|o| (o.data.pri_ctrl_state, o.data.pri_devctl_ring));
            if let Some((ctrl, ring)) = devctl {
                let _ = self.submit_classic_devctl_rec(
                    pri, ctrl, ring, abi::DEVCTL_IDLE_POWER_OFF, 1,
                );
            }
        }
        if was_healthy && !self.spec.is_tier3() {
            if is_classic {
                for rtk in [pri, sec] {
                    if !rtk.is_null() {
                        // SAFETY: `rtk` was created by `apple_rtkit_init`.
                        unsafe {
                            if bindings::apple_rtkit_idle(rtk) != 0 {
                                let _ = bindings::apple_rtkit_poweroff(rtk);
                            }
                        }
                    }
                }
            } else {
                for rtk in [sec, pri] {
                    if !rtk.is_null() {
                        // SAFETY: `rtk` was created by `apple_rtkit_init`.
                        unsafe {
                            if bindings::apple_rtkit_shutdown(rtk) != 0 {
                                let _ = bindings::apple_rtkit_idle(rtk);
                            }
                        }
                    }
                }
            }
        }
        /* Phase B: Mask mailbox RX and stop ASC CPUs (Secondary then Primary on SKSM). */
        if !sec.is_null() {
            // SAFETY: `sec` is valid until `apple_rtkit_free`.
            unsafe { bindings::apple_rtkit_set_recv_enabled(sec, false) };
        }
        let _ = shim::mbox_stop_cpu(self.mbox_sec);
        if !pri.is_null() {
            // SAFETY: `pri` is valid until `apple_rtkit_free`.
            unsafe { bindings::apple_rtkit_set_recv_enabled(pri, false) };
        }
        if !shim::mbox_stop_cpu(self.mbox_pri) { self.halt_asc_cpu(); }
        if !pri.is_null() && shutdown_writes_g17_gating(self.spec) {
            self.sgx_rmw32(regs::SGX_G17_GATING_CTRL, 0, 0x4, true);
        }
        self.halted.store(true, Ordering::Release);
        /* Disable G17 GPU-to-fabric bridge AFTER both ASC CPUs stop and BEFORE
         * apple_rtkit_free releases mailbox power references (required for M5 reprobe). */
        if !is_classic && self.spec.has_flag(CHIP_F_FABRIC_BRIDGE)
            && !self.sgx_base.is_null() && self.sgx_size >= (regs::SGX_G17_BRIDGE_CTRL_1 + 4) as u64
        {
            for off in [regs::SGX_G17_BRIDGE_CTRL_0, regs::SGX_G17_BRIDGE_CTRL_1] {
                self.sgx_rmw32(off, 1, 0, false);
            }
            shim::dsb_sy();
        }
        for (rtk, cookie_slot) in [(sec, &self.cookie_sec), (pri, &self.cookie_pri)] {
            if !rtk.is_null() {
                // SAFETY: `rtk` is idle and its ASC CPU is stopped.
                unsafe { bindings::apple_rtkit_free(rtk) };
            }
            let c: *mut RtkitCookie = swap_ptr(cookie_slot);
            if !c.is_null() {
                // SAFETY: reclaim `KBox<RtkitCookie>` after `apple_rtkit_free`.
                let _ = unsafe { KBox::from_raw(c) };
            }
        }
        /* Free Tier 3 DMA allocations and UAT aliases only after ASC halt and RTKit free. */
        drop(tier3_rt);
        self.clear_idle_fl_slots();
        self.sksm_pblock_cpu.lock().fill(0);
        self.sksm_comp_graphs.lock().clear();
        {
            let mut rg = self.sksm_render_graphs.lock();
            rg.graphs.clear();
            rg.in_use = 0;
        }
        loop {
            let next = self.quarantined_sksm_comp.lock().iter_mut().find_map(Option::take);
            if next.is_none() { break; }
        }
        loop {
            let next = self.quarantined_sksm_render.lock().iter_mut().find_map(Option::take);
            if next.is_none() { break; }
        }
        self.sksm_quarantine_waiting.clear();
        self.pool.clear_quarantine_held();
        drop(core::mem::take(&mut *self.held_kills.lock()));
        loop {
            let next = self.quarantined_classic_comp.lock().iter_mut().find_map(Option::take);
            if next.is_none() { break; }
        }
        loop {
            let next = self.quarantined_classic_render.lock().iter_mut().find_map(Option::take);
            if next.is_none() { break; }
        }
        self.classic_quarantine_waiting.clear();
        /* Not behind `is_empty`: only the list lock orders this with a queue that closes now. */
        self.tier3_parked.reclaim(|vm| self.tier3_park_verdict(vm));
        for slot in self.classic_comp_pipes.lock().iter_mut() { let _ = slot.take(); }
        for slot in self.classic_producers.lock().iter_mut() { let _ = slot.take(); }
        {
            let mut rp = self.classic_render_pipes.lock();
            for slot in rp.pipes.iter_mut() { let _ = slot.take(); }
            rp.in_use = 0;
        }
        for ptr in [
            &self.trace_state_ptr, &self.sec_trace_state_ptr,
            &self.sec_event_state_ptr, &self.sec_event_ring_ptr,
        ] { ptr.store(0, Ordering::Release); }
        self.pool.release_cached();
        {
            let mut guard = self.classic_engine_track.lock();
            let tr = &mut **guard;
            for list in [
                &mut tr.active_comps, &mut tr.active_rt,
                &mut tr.active_renders, &mut tr.active_mesh,
            ] { list.clear(); }
            tr.comp_timing.clear();
            for list in [
                &mut tr.pub_comps, &mut tr.pub_rt, &mut tr.pub_long_comps,
                &mut tr.pub_renders, &mut tr.pub_mesh,
            ] {
                list.clear();
            }
            tr.long_compute_gap_ns = 0;
        }
        self.classic_wake_all_waiters();
        {
            let mut guard = self.classic_base_bound.lock();
            let _ = core::mem::replace(&mut *guard, ScsBinding::NONE);
            self.classic_base_bound_ptr.store(0, Ordering::Release);
            self.classic_base_has_replaced.store(false, Ordering::Release);
        }
        let _ = core::mem::replace(
            &mut **self.classic_scs_bound.lock(),
            [const { ScsBinding::NONE }; crate::vm::CLASSIC_SCS_UNITS],
        );
        for w in works { shim::work_destroy(w); }
        shim::rt_worker_destroy(swap_ptr(&self.sksm_rt_worker));
        shim::work_destroy(feed_work);
        shim::work_destroy(classic_doorbell_work);
        shim::work_destroy(tier3_work);
        shim::work_destroy(ww);
        self.debugfs_state.detach();
        self.sksm_bundle_cpu.store(0, Ordering::Release);
    }
}

unsafe extern "C" fn clpc_in_flight_cb(arg: *mut c_void) -> bool {
    // SAFETY: registered by `Firmware::set_clpc_ctx` on the pinned `Firmware`
    // and cleared under `ctx.lock` before `Firmware` can be dropped.
    let fw = unsafe { &*arg.cast::<Firmware>() };
    fw.any_work_in_flight()
}

#[pinned_drop]
impl PinnedDrop for Firmware {
    fn drop(self: Pin<&mut Self>) {
        self.shutdown();
        self.set_clpc_ctx(None);
        shim::hrtimer_destroy(swap_ptr(&self.tier3_recheck_timer));
        shim::hrtimer_destroy(swap_ptr(&self.classic_coalesce_timer));
        for dw in [
            &self.sksm_shrink_work, &self.sksm_scrub_work, &self.channel_ack_work,
            &self.progress_watchdog,
            &self.m5_idle_work, &self.m5_thermal_work,
            &self.classic_power_work, &self.classic_scrub_work, &self.classic_waiter_work,
        ] { shim::delayed_work_destroy(swap_ptr(dw)); }
        self.force_clear_pmp_gpu_busy();
    }
}
