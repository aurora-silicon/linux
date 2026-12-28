// SPDX-License-Identifier: GPL-2.0-only

//! Live Tier 3 (G13/G14) firmware 27.2 runtime for `drm/aurora`:
//!   - 39-bit UAT kernel allocations (CPU write-combined + ASC-uncached)
//!   - 10-step RTKit boot, keep-powered policy, handler install, BootJob,
//!     and optional idle power-off + PMGR auto-PM
//!   - 48-slot double-buffered compute submission (`#6154` cacheline isolation)
//!   - TA/3D render submission with 127-slot parameter-buffer & dynamic TVB growth
//!   - Event retirement, telemetry drain, recovery handshake, and sleep/wake

#![allow(dead_code)]

use core::sync::atomic::{AtomicBool, AtomicI32, AtomicU32, AtomicU64, Ordering};
use kernel::bindings;
use kernel::dma_fence::{Fence, RawDmaFence};
use kernel::error::to_result;
use kernel::prelude::*;
use kernel::sync::{new_mutex, new_spinlock_irq, Arc, Mutex, SpinLockIrq};
use kernel::time::{delay::fsleep, Delta, Instant, Monotonic};
use kernel::uapi;

use crate::abi::{put_u16, put_u32, put_u64};
use crate::chip::{ChipSpec, Topology, PAGE_SIZE};
use crate::fence::{self, FwSource, FwTimes, StampSlot, TsDropNode};
use crate::fw::{FwObj, FwPool};
use crate::regs;
use crate::ring::DecodedCmd;
use crate::shim::{self, IoRegion, PinnedPages};
use crate::uat::{
    Uat, PTE_FW_CACHED_RW, PTE_FW_SHARED_RW, PTE_GPU_CACHED_RW, PTE_GPU_FW_CACHED_RW,
    PTE_GPU_FW_SHARED_RW,
    PTE_GPU_SHARED_RW,
};
use crate::vm::Vm;
use crate::v27_2_abi::{self, ComputeCommand, Layout, QueueError};
use crate::v27_2_buffer::{
    self, PbSlotAllocator, SceneScratchLayout, SlotToken, PB_AUX_FB_BYTES, PB_BLOCK_CTL_BYTES,
    PB_BLOCK_LIST_BYTES, PB_BLOCK_SIZE, PB_COUNTER_BYTES, PB_KERNEL_BUF_BYTES, PB_MAX_BLOCKS,
    PB_MAX_BLOCKS_NOMEMLESS, PB_PAGE_LIST_BYTES, PB_STATS_BYTES,
};
use crate::v27_2_dt::V27_2DtConfig;
use crate::v27_2_hw::{self, HwConfigV27_2, TTB1_BASE_39BIT};
use crate::v27_2_pool::{
    self, PoolState, POOL_COMMANDS_BYTES, POOL_CURSORS_BYTES, POOL_STAMPS_BYTES,
    POOL_STREAMS_BYTES, POOL_TRACKING_BYTES,
};
use crate::v27_2_render::{
    self, Attachments, Common, GpuFamily, QueueInfo as RenderQueueInfo, RenderParams,
    RenderPrep, UscStage, ZlsBuffer,
};
use crate::v27_2_root::{
    self, V27_2BoardInput, V27_2DirectoryAddrs, V27_2RootAddrs, V27_2SocParams,
    V27_2_CHANNEL_COUNT, V27_2_CHAN_COMPUTE_PRIO2, V27_2_CHAN_DEVCTL, V27_2_CHAN_EVENT,
    V27_2_CHAN_LOG, V27_2_CHAN_STATS, V27_2_CHAN_TRACE, V27_2_COMPUTE_KICK_PRIO2,
    V27_2_DEVCTL_BYTES, V27_2_DEVCTL_KICK, V27_2_DIRECTORY_BYTES, V27_2_LOG_PAYLOAD_BYTES,
    V27_2_LOG_THREADS, V27_2_MSG_TX_DOORBELL, V27_2_POWER_BYTES, V27_2_RING_RECORDS,
    V27_2_SUBMISSION_BYTES, V27_2_TRACE_RECORDS,
};
use crate::v27_2_sched::{self, DecodedEvent};
use crate::v27_2_tiling::{self, TilingInput};

/// Context-0 lower VA for the buffer-manager control page.
pub(crate) const TIER3_BUFMGR_CTL_LOW_VA: u64 = 0x20_0000_0000;
/// Context-0 high VA for the buffer-manager control page.
pub(crate) const TIER3_BUFMGR_CTL_HIGH_VA: u64 = 0xffff_ffae_ffff_0000;
/// Context-0 lower VA for the boot compute job's preemption + CDM buffer.
pub(crate) const TIER3_BOOT_CLIENT_LOW_VA: u64 = 0x20_0010_0000;
/// Per-VM lower TTB0 VA base for Tier 3 parameter-buffer (TVB) 128 KiB blocks.
/// Sits in L1[7] above `spec.vm_end` (`0x6f_ffff_8000`) and fits 32-bit `va >> 15`
/// (`0x00e0_0000..`) required by `v27_2_buffer::encode_block_descriptor`.
pub(crate) const TIER3_TVB_LOWER_BASE: u64 = 0x70_0000_0000;
/// Per-VM lower TTB0 VA for the Tier 3 compute preemption buffer (CDM expects 39-bit
/// lower client-context VAs, matching `submit_boot_job`'s `TIER3_BOOT_CLIENT_LOW_VA`).
pub(crate) const TIER3_COMP_PREEMPT_LOWER_BASE: u64 = 0x71_0000_0000;
/// Per-VM lower TTB0 VAs for Tier 3 render GPU client buffers (`scene_scratch` 2 MiB,
/// `tpc_buf` 1 MiB, `tilemap_buf` 4 MiB, `aux_fb` 32 KiB) for slot 0; slot `i` sits at
/// `+ i * TIER3_RENDER_SLOT_STRIDE`. Must live in lower TTB0 so hardware flag bits OR'd
/// into `tvb_heapmeta` (bit 63) and `preempt_buf3` (bit 50) do not collide with upper
/// TTB1 sign-extension bits.
pub(crate) const TIER3_RENDER_SCENE_SCRATCH_VA: u64 = 0x71_0100_0000;
pub(crate) const TIER3_RENDER_TPC_VA: u64 = 0x71_0120_0000;
pub(crate) const TIER3_RENDER_TILEMAP_VA: u64 = 0x71_0130_0000;
pub(crate) const TIER3_RENDER_AUX_FB_VA: u64 = 0x71_0170_0000;
pub(crate) const TIER3_RENDER_CLUSTER_TILEMAPS_VA: u64 = 0x71_0180_0000;
pub(crate) const TIER3_RENDER_CLUSTER_META_VA: u64 = 0x71_01c0_0000;
/// Lower TTB0 stride separating each pipelined render pass slot's client buffers (16 MiB).
pub(crate) const TIER3_RENDER_SLOT_STRIDE: u64 = 0x0100_0000;
/// On-demand per-VM lower TTB0 VAs for oversized render `tpc_buf` and `tilemap_buf`
/// (e.g. 16384x16384 framebuffers exceeding the per-slot 1 MiB / 4 MiB fixed buffers).
pub(crate) const TIER3_RENDER_LARGE_TPC_VA: u64 = 0x71_1000_0000;
pub(crate) const TIER3_RENDER_LARGE_TILEMAP_VA: u64 = 0x71_2000_0000;
pub(crate) const RENDER_LARGE_TPC_MAX_BYTES: usize = 0x1000_0000;
pub(crate) const RENDER_LARGE_TILEMAP_MAX_BYTES: usize = 0x1000_0000;
const RENDER_SCENE_HEAPMETA_OFF: usize = 0x1_4000;
const RENDER_SCENE_PREEMPT_OFF: usize = 0x5_0000;
pub(crate) const RENDER_SCENE_SCRATCH_BYTES: usize = 0x20_0000;
pub(crate) const RENDER_TPC_BYTES: usize = 0x10_0000;
pub(crate) const RENDER_TILEMAP_BYTES: usize = 0x40_0000;
pub(crate) const RENDER_AUX_FB_BYTES: usize = PB_AUX_FB_BYTES;
pub(crate) const RENDER_CLUSTER_TILEMAPS_BYTES: usize = 0x40_0000;
pub(crate) const RENDER_CLUSTER_META_BYTES: usize = 0x4_0000;
/// Page-aligned byte offsets for one pipelined render slot inside a VM's private
/// Tier 3 render scratch allocation (`PinnedPages`).
pub(crate) const RENDER_SCRATCH_TPC_OFF: usize = RENDER_SCENE_SCRATCH_BYTES;
pub(crate) const RENDER_SCRATCH_TILEMAP_OFF: usize = RENDER_SCRATCH_TPC_OFF + RENDER_TPC_BYTES;
pub(crate) const RENDER_SCRATCH_AUX_FB_OFF: usize =
    RENDER_SCRATCH_TILEMAP_OFF + RENDER_TILEMAP_BYTES;
pub(crate) const RENDER_SCRATCH_SINGLE_SLOT_BYTES: usize =
    RENDER_SCRATCH_AUX_FB_OFF + RENDER_AUX_FB_BYTES;
pub(crate) const RENDER_SCRATCH_CL_TILEMAPS_OFF: usize = RENDER_SCRATCH_SINGLE_SLOT_BYTES;
pub(crate) const RENDER_SCRATCH_CL_META_OFF: usize =
    RENDER_SCRATCH_CL_TILEMAPS_OFF + RENDER_CLUSTER_TILEMAPS_BYTES;
pub(crate) const RENDER_SCRATCH_MULTI_SLOT_BYTES: usize =
    RENDER_SCRATCH_CL_META_OFF + RENDER_CLUSTER_META_BYTES;

pub(crate) const fn tier3_render_scratch_slot_bytes(multi_cluster: bool) -> usize {
    if multi_cluster {
        RENDER_SCRATCH_MULTI_SLOT_BYTES
    } else {
        RENDER_SCRATCH_SINGLE_SLOT_BYTES
    }
}

pub(crate) const fn tier3_render_scratch_slots_bytes(multi_cluster: bool, slots: usize) -> usize {
    tier3_render_scratch_slot_bytes(multi_cluster) * slots
}

pub(crate) const fn tier3_render_scratch_total_bytes(multi_cluster: bool) -> usize {
    tier3_render_scratch_slots_bytes(multi_cluster, RENDER_PASS_SLOTS)
}

/// Populate `(gpu_va, size)` ranges to unmap a VM's private Tier 3 render scratch
/// covering `0..mapped_slots.min(RENDER_PASS_SLOTS)`.
pub(crate) fn tier3_render_scratch_unmap_ranges(
    multi_cluster: bool,
    mapped_slots: usize,
    out: &mut [(u64, u64); RENDER_PASS_SLOTS * 6],
) -> usize {
    let slots = mapped_slots.min(RENDER_PASS_SLOTS);
    let mut n = 0;
    for slot in 0..slots {
        let off = (slot as u64) * TIER3_RENDER_SLOT_STRIDE;
        out[n] = (
            TIER3_RENDER_SCENE_SCRATCH_VA + off,
            RENDER_SCENE_SCRATCH_BYTES as u64,
        );
        n += 1;
        out[n] = (TIER3_RENDER_TPC_VA + off, RENDER_TPC_BYTES as u64);
        n += 1;
        out[n] = (TIER3_RENDER_TILEMAP_VA + off, RENDER_TILEMAP_BYTES as u64);
        n += 1;
        out[n] = (TIER3_RENDER_AUX_FB_VA + off, RENDER_AUX_FB_BYTES as u64);
        n += 1;
        if multi_cluster {
            out[n] = (
                TIER3_RENDER_CLUSTER_TILEMAPS_VA + off,
                RENDER_CLUSTER_TILEMAPS_BYTES as u64,
            );
            n += 1;
            out[n] = (
                TIER3_RENDER_CLUSTER_META_VA + off,
                RENDER_CLUSTER_META_BYTES as u64,
            );
            n += 1;
        }
    }
    n
}
/// SGX MMU fault registers (matching `drivers/gpu/drm/asahi/regs.rs`).
const SGX_FAULT_INFO_G13_G14G: usize = 0x17030;
const SGX_FAULT_INFO_G14X: usize = 0xd8c0;
const SGX_FAULT_ADDR_G14X: usize = 0xd8c8;
/// Fixed queue capacity written at `positions + 0x50`.
pub(crate) const QUEUE_CAPACITY: u32 = 0x500;
/// Bounded synchronous wait (in microseconds) for firmware's post-processing epilogue
/// to advance `positions[0x00]` (`retired_cursor`) once `fw_stamp` has already advanced.
const TIER3_EPILOGUE_WAIT_US: i64 = 2000;
/// Short hardirq hrtimer delay (nanoseconds) while firmware finishes its post-processing
/// epilogue (`positions[0x00]` advancing after `fw_stamp`).
pub(crate) const TIER3_EPILOGUE_RECHECK_NS: u64 = 10_000;
/// Maximum consecutive 10 us epilogue rechecks (~240 us total) before falling back to
/// exponential backoff. With several jobs queued the cursor can trail the stamp by more
/// than 120 us, and the limit must cover that. It still prevents a stopped DM with its
/// stamp ahead of its cursor from keeping the hardirq timer firing at ~100 kHz.
pub(crate) const TIER3_EPILOGUE_MAX_TRIES: u8 = 24;
/// Fallback hardirq hrtimer delay (nanoseconds) armed after every Tier 3 doorbell ring.
/// On G13G 27.2 firmware at queue depth >= 2, firmware coalesces notifications and can
/// stop emitting Notification IRQs on the active slot. If a concurrent IRQ or timer
/// drain retires the prior flight and stops `tier3_recheck_timer` just as new work is
/// submitted, this fallback ensures the new flights are rechecked within 500 us instead
/// of stranding until the 5 s stall watchdog fires.
pub(crate) const TIER3_SUBMIT_RECHECK_NS: u64 = 500_000;
/// Exponential backoff (nanoseconds) before rechecking a Tier 3 queue that a service
/// pass left with pipelined flights outstanding after a coalesced notification IRQ.
/// Starts at 20 us to eliminate 150 us pipeline stalls on short/medium compute and render
/// chains, then backs off exponentially to 10 ms for long-running shaders.
pub(crate) const TIER3_RECHECK_STEPS_NS: [u64; 10] = [
    20_000,
    40_000,
    80_000,
    160_000,
    320_000,
    640_000,
    1_280_000,
    2_500_000,
    5_000_000,
    10_000_000,
];
/// Unread telemetry record watermark before waking `tier3_event_work` to drain
/// stats/log/trace rings (well below `V27_2_RING_RECORDS = 256` and
/// `V27_2_TRACE_RECORDS = 512`).
pub(crate) const TIER3_TELEM_DRAIN_THRESHOLD: u32 = 16;

/// Returns whether a telemetry ring with `(prod, cons)` and capacity `records`
/// has accumulated at least `threshold` unread records.
pub(crate) const fn telemetry_ring_needs_drain(
    prod: u32,
    cons: u32,
    records: u32,
    threshold: u32,
) -> bool {
    if records == 0 || prod >= records || cons >= records {
        return false;
    }
    ((prod + records - cons) % records) >= threshold
}

/// Computes `(next_delay_ns, next_step)` for the adaptive Tier 3 hrtimer recheck.
/// Returns `(None, 0)` once no flights remain or the queue is outside its progress window;
/// resets to step 0 whenever any stamp retires or epilogue progress is seen.
pub(crate) const fn tier3_recheck_next(
    recheck_due: bool,
    made_progress: bool,
    step: u8,
) -> (Option<u64>, u8) {
    if !recheck_due {
        return (None, 0);
    }
    let next_step = if made_progress {
        0
    } else if (step as usize) + 1 < TIER3_RECHECK_STEPS_NS.len() {
        step + 1
    } else {
        (TIER3_RECHECK_STEPS_NS.len() - 1) as u8
    };
    (Some(TIER3_RECHECK_STEPS_NS[next_step as usize]), next_step)
}

/// Computes `(next_delay_ns, next_step, next_epilogue_tries)` for the adaptive Tier 3
/// hrtimer recheck. Uses `TIER3_EPILOGUE_RECHECK_NS` while `epilogue_pending` is true
/// and `epilogue_tries < TIER3_EPILOGUE_MAX_TRIES`, then transitions to exponential
/// backoff (without resetting on unrelated retirements) so a stopped DM cannot keep
/// firing the 10 us timer indefinitely.
pub(crate) const fn tier3_recheck_next_epilogue(
    recheck_due: bool,
    made_progress: bool,
    epilogue_pending: bool,
    step: u8,
    epilogue_tries: u8,
) -> (Option<u64>, u8, u8) {
    if !recheck_due {
        return (None, 0, 0);
    }
    if epilogue_pending {
        if epilogue_tries < TIER3_EPILOGUE_MAX_TRIES {
            return (Some(TIER3_EPILOGUE_RECHECK_NS), 0, epilogue_tries + 1);
        }
        let (next_ns, next_step) = tier3_recheck_next(true, false, step);
        return (next_ns, next_step, epilogue_tries);
    }
    let (next_ns, next_step) = tier3_recheck_next(true, made_progress, step);
    (next_ns, next_step, 0)
}
/// Recovery handshake timeout (milliseconds), matching `drm/asahi/g14_v27_2.rs` (`HANDSHAKE_MS`).
const TIER3_RECOVERY_HANDSHAKE_MS: i64 = 1000;
/// How long (milliseconds) a stopped command may take to leave its DM queue once other work has
/// made way for it.
const TIER3_RECOVERY_DRAIN_MS: i64 = 500;
/// How long (milliseconds) recovery waits for a queue to move that nothing was blamed on: the
/// longest compute timeout a client can ask for.
const TIER3_RECOVERY_IDLE_MS: i64 = crate::queue::COMPUTE_WAIT_MAX_MS as i64;
/// How long the last queue of a VM waits for firmware to finish with the VM.
pub(crate) const TIER3_VM_DRAIN: Delta = Delta::from_millis(2000);
/// Maximum recovery rounds answered in a row without a DM queue moving.
const TIER3_MAX_RECOVERY_ROUNDS: u32 = 4;
/// Power-of-two in-flight tracking ring sizes (> POOL_SLOTS and > RENDER_PASS_SLOTS).
const COMP_FLIGHT_RING: usize = 64;
const RENDER_FLIGHT_RING: usize = 16;

/// Monotonic, wrap-safe tracker for a firmware DM queue's `positions[0x00]` retired cursor.
#[derive(Copy, Clone, Debug)]
pub(crate) struct Tier3QueueCursor {
    last_raw: u32,
    retired_total: u64,
}

impl Tier3QueueCursor {
    pub(crate) const fn new() -> Self {
        Self {
            last_raw: 0,
            retired_total: 0,
        }
    }

    pub(crate) fn advance_raw(&mut self, raw: u32, capacity: u32) -> u64 {
        if raw < capacity {
            let delta = (raw + capacity - self.last_raw) % capacity;
            self.retired_total += u64::from(delta);
            self.last_raw = raw;
        }
        self.retired_total
    }
}

#[derive(Copy, Clone, Debug)]
struct Tier3CompFlight {
    stamp: u64,
    ord: u64,
    failed: bool,
}

#[derive(Copy, Clone, Debug)]
struct Tier3RenderFlight {
    stamp: u64,
    /// The stamp of its TA command, from the TA queue's own counter.
    ta_stamp: u64,
    ta_qi: u8,
    fs_qi: u8,
    failed: bool,
    q_stamp: u64,
    ta_ord: u64,
    fs_ord: u64,
}

/// Cursor-gated Tier 3 completion state shared between hardirq (`handle_msg_irq`) and
/// submission/event paths under a leaf `SpinLockIrq`.
///
/// Firmware updates `fw_stamp` and advances `positions[0x00]` (`retired_cursor`) before
/// fragment SSBO and color tile stores finish draining to memory, whereas `user_stamp` is
/// written only once teardown is complete. Because firmware coalesces `user_stamp` flushes
/// on a single DM queue at `depth >= 2`, Tier 3 pairs each in-flight render pass with a
/// 3D DM queue at `depth <= 1`, allowing render retirement to gate on `user_stamp` in
/// addition to `fw_stamp` and `positions[0x00]` while preserving full depth-8 pipelining.
pub(crate) struct Tier3CursorGate {
    comp_cursor: [Tier3QueueCursor; COMP_QUEUES],
    ta_cursors: [Tier3QueueCursor; TA_QUEUES],
    fs_cursors: [Tier3QueueCursor; FS_QUEUES],
    comp_flights: [[Tier3CompFlight; COMP_FLIGHT_RING]; COMP_QUEUES],
    comp_head: [usize; COMP_QUEUES],
    comp_len: [usize; COMP_QUEUES],
    comp_retired_stamp: [u64; COMP_QUEUES],
    render_flights: [Tier3RenderFlight; RENDER_FLIGHT_RING],
    render_head: usize,
    render_len: usize,
    render_retired_stamp: u64,
}

/// Whether a service pass that found no further stamp must look at compute or render again.
///
/// Pipelined compute and render commands each share one notification slot, so a wakeup can
/// cover a batch of which only a prefix has retired, and the next stamp or cursor update
/// then arrives without another notification. Recheck only while a flight is outstanding and
/// its queue made progress within the hang window, so an idle or fully drained queue arms
/// nothing and a stalled one is left to the watchdog and recovery.
pub(crate) const fn tier3_recheck_due(
    healthy: bool,
    outstanding: bool,
    progress_since: Option<u64>,
    now_ns: u64,
    timeout_ns: u64,
) -> bool {
    match progress_since {
        Some(since) => healthy && outstanding && now_ns.saturating_sub(since) < timeout_ns,
        None => false,
    }
}

/// Admission decision for Tier 3 submissions and doorbells under `(healthy, recovering)`.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum Tier3SubmitGate {
    Allow,
    Retry,
    Unhealthy,
}

pub(crate) const fn tier3_submit_gate(healthy: bool, recovering: bool) -> Tier3SubmitGate {
    if !healthy {
        Tier3SubmitGate::Unhealthy
    } else if recovering {
        Tier3SubmitGate::Retry
    } else {
        Tier3SubmitGate::Allow
    }
}

/// Outcome of the post-recovery DM queue drain wait.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum Tier3RecoveryDrainOutcome {
    Drained,
    Reopened,
    /// The firmware crashed or the driver is stopping: nothing will drain.
    Stopped,
    TimedOutUnhealthy,
}

/// Every DM queue: compute, then 3D, then TA.
pub(crate) const TIER3_DM_QUEUES: usize = COMP_QUEUES + FS_QUEUES + TA_QUEUES;
pub(crate) const TIER3_DM_FS: usize = COMP_QUEUES;
pub(crate) const TIER3_DM_TA: usize = COMP_QUEUES + FS_QUEUES;

const _: () = {
    assert!(TIER3_DM_QUEUES <= u32::BITS as usize);
    assert!(COMP_QUEUES <= u16::BITS as usize);
};

/// The DM queue whose commands complete on `event_slot`.
pub(crate) fn tier3_dm_queue_for_slot(event_slot: u32) -> Option<usize> {
    tier3_comp_queue_for_slot(event_slot)
        .or_else(|| tier3_fs_queue_for_slot(event_slot).map(|qi| TIER3_DM_FS + qi))
        .or_else(|| tier3_ta_queue_for_slot(event_slot).map(|qi| TIER3_DM_TA + qi))
}

/// What one look at the DM queues found during the drain wait.
#[derive(Copy, Clone, Debug)]
pub(crate) struct Tier3DrainSample {
    pub(crate) cursors: [u32; TIER3_DM_QUEUES],
    pub(crate) drained: bool,
    pub(crate) reopened: bool,
    pub(crate) live: bool,
}

/// Decides how long one recovery goes on. Times are milliseconds since it began.
///
/// A queue is stuck when the firmware stopped its command and that command does not leave. It may
/// first have to wait for running compute to make way, which the firmware enforces after
/// `kill_ms`. Any other command may be long legal work: nothing contends with it while submissions
/// are held, so the firmware has no reason to kill it, and no cursor moves until it ends.
///
/// If such a command never ends, the firmware's progress checks should report it and a further
/// round then blames its queue. Should they not, recovery gives up once no queue has moved for
/// `TIER3_RECOVERY_IDLE_MS`. That clock runs across rounds. There is no limit on the whole
/// recovery: each restart of the clock uses up a command in flight, and none are added.
#[derive(Clone, Debug)]
pub(crate) struct Tier3DrainWatch {
    blamed_ms: i64,
    cursors: [u32; TIER3_DM_QUEUES],
    moved_at_ms: i64,
    /// Bitmask of DM queues with a stopped command, their cursor at stop, and since when.
    blamed_mask: u32,
    blamed_cursor: [u32; TIER3_DM_QUEUES],
    blamed_since_ms: [i64; TIER3_DM_QUEUES],
    rounds: u32,
    round_cursors: [u32; TIER3_DM_QUEUES],
}

impl Tier3DrainWatch {
    pub(crate) fn new(kill_ms: u32, cursors: [u32; TIER3_DM_QUEUES]) -> Self {
        Self {
            blamed_ms: i64::from(kill_ms) + TIER3_RECOVERY_DRAIN_MS,
            cursors,
            moved_at_ms: 0,
            blamed_mask: 0,
            blamed_cursor: [0; TIER3_DM_QUEUES],
            blamed_since_ms: [0; TIER3_DM_QUEUES],
            rounds: 0,
            round_cursors: cursors,
        }
    }

    /// The firmware stopped the command at `cursor` of queue `dm`.
    pub(crate) fn blame(&mut self, now_ms: i64, dm: usize, cursor: u32) {
        self.blamed_mask |= 1u32 << dm;
        self.blamed_cursor[dm] = cursor;
        self.blamed_since_ms[dm] = now_ms;
    }

    /// Whether to answer another round. Refuses firmware that reopens without any progress.
    pub(crate) fn begin_round(&mut self, cursors: [u32; TIER3_DM_QUEUES]) -> bool {
        if cursors != self.round_cursors {
            self.round_cursors = cursors;
            self.rounds = 0;
        }
        self.rounds += 1;
        self.rounds <= TIER3_MAX_RECOVERY_ROUNDS
    }

    /// The firmware runs the queues again: stopped commands can leave from now on.
    pub(crate) fn begin_drain(&mut self, now_ms: i64) {
        let mut m = self.blamed_mask;
        while m != 0 {
            let dm = m.trailing_zeros() as usize;
            m &= m - 1;
            self.blamed_since_ms[dm] = now_ms;
        }
    }

    /// `None` means keep waiting.
    pub(crate) fn step(
        &mut self,
        now_ms: i64,
        s: &Tier3DrainSample,
    ) -> Option<Tier3RecoveryDrainOutcome> {
        if s.cursors != self.cursors {
            self.cursors = s.cursors;
            self.moved_at_ms = now_ms;
        }
        let mut stuck = false;
        let mut m = self.blamed_mask;
        while m != 0 {
            let dm = m.trailing_zeros() as usize;
            m &= m - 1;
            if s.cursors[dm] != self.blamed_cursor[dm] {
                self.blamed_mask &= !(1u32 << dm);
            } else {
                stuck |= now_ms - self.blamed_since_ms[dm] >= self.blamed_ms;
            }
        }
        if s.reopened {
            Some(Tier3RecoveryDrainOutcome::Reopened)
        } else if s.drained {
            Some(Tier3RecoveryDrainOutcome::Drained)
        } else if !s.live {
            Some(Tier3RecoveryDrainOutcome::Stopped)
        } else if stuck || now_ms - self.moved_at_ms >= TIER3_RECOVERY_IDLE_MS {
            Some(Tier3RecoveryDrainOutcome::TimedOutUnhealthy)
        } else {
            None
        }
    }

    fn blamed_mask(&self) -> u32 {
        self.blamed_mask
    }
}

/// What one pass over the event ring found.
struct Tier3EventPass {
    /// A `Fault` or `Timeout` record: the firmware is about to open recovery.
    need_recovery: bool,
    /// A request could not be answered because the DevCtl ring is full.
    blocked: bool,
    /// Bitmask and cursors of queues that a `ChannelError` stopped, from before the answer.
    blamed_mask: u32,
    blamed_cursor: [u32; TIER3_DM_QUEUES],
}

impl Tier3CursorGate {
    #[inline(never)]
    pub(crate) fn new_boxed(comp_base: u64, render_base: u64) -> Result<KBox<Self>> {
        let mut uninit = KBox::<Self>::new_uninit(GFP_KERNEL)?;
        // SAFETY: all fields of `Tier3CursorGate` are primitive integers / arrays where
        // all-zero is a valid bit pattern; we initialize non-zero bases immediately below.
        let mut gate = unsafe {
            let p = uninit.as_mut_ptr();
            core::ptr::write_bytes(p, 0, 1);
            uninit.assume_init()
        };
        gate.comp_retired_stamp[0] = comp_base;
        gate.render_retired_stamp = render_base;
        Ok(gate)
    }

    pub(crate) fn push_compute(&mut self, qi: usize, stamp: u64, comp_ordinal: u64) {
        if self.comp_len[qi] < COMP_FLIGHT_RING {
            let idx = (self.comp_head[qi] + self.comp_len[qi]) & (COMP_FLIGHT_RING - 1);
            self.comp_flights[qi][idx] = Tier3CompFlight {
                stamp,
                ord: comp_ordinal,
                failed: false,
            };
            self.comp_len[qi] += 1;
        }
    }

    pub(crate) fn mark_compute_flight_failed(
        &mut self,
        qi: usize,
        stamp_val: u64,
    ) -> Option<u64> {
        if qi >= COMP_QUEUES {
            return None;
        }
        let mut i = 0;
        while i < self.comp_len[qi] {
            let idx = (self.comp_head[qi] + i) & (COMP_FLIGHT_RING - 1);
            let f = &mut self.comp_flights[qi][idx];
            if ((f.stamp as u32) & 0x00ff_ffff) == ((stamp_val as u32) & 0x00ff_ffff) {
                f.failed = true;
                return Some(f.stamp);
            }
            i += 1;
        }
        None
    }

    pub(crate) fn pop_back_compute(&mut self, qi: usize) {
        if self.comp_len[qi] != 0 {
            self.comp_len[qi] -= 1;
        }
    }

    pub(crate) fn push_render(&mut self, fs_stamp: u64, ta_ordinal: u64, fs_ordinal: u64) {
        self.push_render_multi(fs_stamp, fs_stamp, 0, 0, fs_stamp, ta_ordinal, fs_ordinal);
    }

    pub(crate) fn push_render_q(
        &mut self,
        fs_stamp: u64,
        ta_stamp: u64,
        fs_qi: usize,
        q_stamp: u64,
        ta_ordinal: u64,
        fs_ordinal: u64,
    ) {
        self.push_render_multi(fs_stamp, ta_stamp, 0, fs_qi, q_stamp, ta_ordinal, fs_ordinal);
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn push_render_multi(
        &mut self,
        fs_stamp: u64,
        ta_stamp: u64,
        ta_qi: usize,
        fs_qi: usize,
        q_stamp: u64,
        ta_ordinal: u64,
        fs_ordinal: u64,
    ) {
        if self.render_len < RENDER_FLIGHT_RING {
            let idx = (self.render_head + self.render_len) & (RENDER_FLIGHT_RING - 1);
            self.render_flights[idx] = Tier3RenderFlight {
                stamp: fs_stamp,
                ta_stamp,
                ta_qi: ta_qi as u8,
                fs_qi: fs_qi as u8,
                failed: false,
                q_stamp,
                ta_ord: ta_ordinal,
                fs_ord: fs_ordinal,
            };
            self.render_len += 1;
        }
    }

    pub(crate) fn mark_render_flight_failed(&mut self, fs_qi: usize, q_stamp_val: u64) -> Option<u64> {
        let mut i = 0;
        while i < self.render_len {
            let idx = (self.render_head + i) & (RENDER_FLIGHT_RING - 1);
            let f = &mut self.render_flights[idx];
            if f.fs_qi as usize == fs_qi
                && ((f.q_stamp as u32) & 0x00ff_ffff) == ((q_stamp_val as u32) & 0x00ff_ffff)
            {
                f.failed = true;
                return Some(f.stamp);
            }
            i += 1;
        }
        None
    }

    /// Returns the render slot's stamp of the flight whose TA command on `ta_qi` carries `ta_stamp`.
    ///
    /// The two stamps differ once a submission has failed partway: it gives its render stamp
    /// back, but not its TA stamp, because its TA command may already be in the queue. The
    /// flight still waits for its 3D stamps, so this does not mark it `failed`.
    pub(crate) fn render_stamp_of_ta_q(&self, ta_qi: usize, ta_stamp: u64) -> Option<u64> {
        (0..self.render_len)
            .map(|i| &self.render_flights[(self.render_head + i) & (RENDER_FLIGHT_RING - 1)])
            .find(|f| f.ta_qi as usize == ta_qi && (f.ta_stamp ^ ta_stamp) & 0x00ff_ffff == 0)
            .map(|f| f.stamp)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn render_stamp_of_ta(&self, ta_stamp: u64) -> Option<u64> {
        self.render_stamp_of_ta_q(0, ta_stamp)
    }

    pub(crate) fn pop_back_render(&mut self) {
        if self.render_len != 0 {
            self.render_len -= 1;
        }
    }

    // Flights carry the full sequence, but only its low 24 bits are on
    // the wire. The bounded flight rings keep comparisons within half a
    // cycle. Compare in wire units and retire the original sequence.
    fn covers(fw_stamp: u64, stamp: u64) -> bool {
        crate::fence::stamp_covers((fw_stamp as u32) << 8, stamp)
    }

    /// True while any compute flight has not retired.
    pub(crate) fn compute_outstanding(&self) -> bool {
        self.comp_len.iter().any(|&n| n != 0)
    }

    /// True while a render flight has not retired.
    pub(crate) const fn render_outstanding(&self) -> bool {
        self.render_len != 0
    }

    /// Returns `(completed_stamp, epilogue_pending)` for compute DM queue `qi`.
    /// Flights marked failed by `ChannelError` recovery may retire on cursor advance even if
    /// firmware skips `fw_stamp`.
    pub(crate) fn completed_compute_q(
        &mut self,
        qi: usize,
        raw_pos: u32,
        fw_stamp: u64,
    ) -> (u64, bool) {
        let retired_ord = self.comp_cursor[qi].advance_raw(raw_pos, QUEUE_CAPACITY);
        while self.comp_len[qi] != 0 {
            let f = self.comp_flights[qi][self.comp_head[qi]];
            let covered = Self::covers(fw_stamp, f.stamp);
            if (!f.failed && !covered) || f.ord > retired_ord {
                return (self.comp_retired_stamp[qi], covered || f.failed);
            }
            self.comp_retired_stamp[qi] = self.comp_retired_stamp[qi].max(f.stamp);
            self.comp_head[qi] = (self.comp_head[qi] + 1) & (COMP_FLIGHT_RING - 1);
            self.comp_len[qi] -= 1;
        }
        (self.comp_retired_stamp[qi], false)
    }

    /// Returns `(completed_stamp, epilogue_pending)` for the TA + single-queue 3D DM path
    /// (KUnit helper where `user_stamp == fw_stamp` on queue 0).
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn completed_render(
        &mut self,
        raw_ta: u32,
        raw_fs: u32,
        fw_stamp: u64,
    ) -> (u64, bool) {
        self.completed_render_q(
            raw_ta,
            |qi| if qi == 0 { (raw_fs, fw_stamp, fw_stamp) } else { (0, 0, 0) },
            |_, _| {},
        )
    }

    /// Returns `(completed_stamp, epilogue_pending)` across `FS_QUEUES` 3D DM queues for
    /// TA queue 0 (KUnit helper).
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn completed_render_q(
        &mut self,
        raw_ta: u32,
        read_fs: impl FnMut(usize) -> (u32, u64, u64),
        on_retire: impl FnMut(usize, u64),
    ) -> (u64, bool) {
        let mut raw_tas = [0u32; TA_QUEUES];
        raw_tas[0] = raw_ta;
        self.completed_render_multi(raw_tas, read_fs, on_retire)
    }

    /// Returns `(completed_stamp, epilogue_pending)` across `TA_QUEUES` TA and `FS_QUEUES`
    /// 3D DM queues, reading each 3D queue lazily (at most once per call) and gating each
    /// flight on its TA queue's `retired_cursor`, its 3D queue's `retired_cursor`, `fw_stamp`,
    /// and `user_stamp`. Flights marked failed by `ChannelError` recovery may retire on cursor
    /// advance even if firmware skips `user_stamp`.
    pub(crate) fn completed_render_multi(
        &mut self,
        raw_ta: [u32; TA_QUEUES],
        mut read_fs: impl FnMut(usize) -> (u32, u64, u64),
        mut on_retire: impl FnMut(usize, u64),
    ) -> (u64, bool) {
        let mut ta_ords = [0u64; TA_QUEUES];
        for ti in 0..TA_QUEUES {
            ta_ords[ti] = self.ta_cursors[ti].advance_raw(raw_ta[ti], QUEUE_CAPACITY);
        }
        let mut sampled = [false; FS_QUEUES];
        let mut fs_ords = [0u64; FS_QUEUES];
        let mut fs_fw = [0u64; FS_QUEUES];
        let mut fs_usr = [0u64; FS_QUEUES];
        while self.render_len != 0 {
            let f = self.render_flights[self.render_head];
            let ti = (f.ta_qi as usize).min(TA_QUEUES - 1);
            let qi = (f.fs_qi as usize).min(FS_QUEUES - 1);
            if !sampled[qi] {
                let (raw_fs, fw, usr) = read_fs(qi);
                fs_ords[qi] = self.fs_cursors[qi].advance_raw(raw_fs, QUEUE_CAPACITY);
                fs_fw[qi] = fw;
                fs_usr[qi] = usr;
                sampled[qi] = true;
            }
            let covered_fw = Self::covers(fs_fw[qi], f.q_stamp);
            let covered_usr = Self::covers(fs_usr[qi], f.q_stamp);
            if (!f.failed && (!covered_usr || !covered_fw))
                || f.ta_ord > ta_ords[ti]
                || f.fs_ord > fs_ords[qi]
            {
                return (self.render_retired_stamp, covered_fw || f.failed);
            }
            self.render_retired_stamp = self.render_retired_stamp.max(f.stamp);
            on_retire(qi, f.q_stamp);
            self.render_head = (self.render_head + 1) & (RENDER_FLIGHT_RING - 1);
            self.render_len -= 1;
        }
        (self.render_retired_stamp, false)
    }

    /// Synchronize cursors and discard aborted in-flight entries after firmware recovery.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn reset_after_abort(
        &mut self,
        raw_comp: [u32; COMP_QUEUES],
        raw_ta: u32,
        raw_fs: [u32; FS_QUEUES],
        comp_retired: [u64; COMP_QUEUES],
        render_retired: u64,
    ) {
        let mut raw_tas = [0u32; TA_QUEUES];
        raw_tas[0] = raw_ta;
        self.reset_after_abort_multi(raw_comp, raw_tas, raw_fs, comp_retired, render_retired);
    }

    pub(crate) fn reset_after_abort_multi(
        &mut self,
        raw_comp: [u32; COMP_QUEUES],
        raw_ta: [u32; TA_QUEUES],
        raw_fs: [u32; FS_QUEUES],
        comp_retired: [u64; COMP_QUEUES],
        render_retired: u64,
    ) {
        for qi in 0..COMP_QUEUES {
            self.comp_cursor[qi].advance_raw(raw_comp[qi], QUEUE_CAPACITY);
            self.comp_head[qi] = 0;
            self.comp_len[qi] = 0;
            if comp_retired[qi] > self.comp_retired_stamp[qi] {
                self.comp_retired_stamp[qi] = comp_retired[qi];
            }
        }
        for ti in 0..TA_QUEUES {
            self.ta_cursors[ti].advance_raw(raw_ta[ti], QUEUE_CAPACITY);
        }
        for qi in 0..FS_QUEUES {
            self.fs_cursors[qi].advance_raw(raw_fs[qi], QUEUE_CAPACITY);
        }
        self.render_head = 0;
        self.render_len = 0;
        if render_retired > self.render_retired_stamp {
            self.render_retired_stamp = render_retired;
        }
    }

    /// Snapshot of cursor-gate counters for stall diagnostics.
    pub(crate) fn snapshot(&self) -> Tier3CursorSnapshot {
        let (head_ta_qi, head_fs_qi) = if self.render_len != 0 {
            let f = self.render_flights[self.render_head];
            (
                (f.ta_qi as usize).min(TA_QUEUES - 1),
                (f.fs_qi as usize).min(FS_QUEUES - 1),
            )
        } else {
            (0, 0)
        };
        Tier3CursorSnapshot {
            comp_last_raw: self.comp_cursor[0].last_raw,
            comp_retired_total: self.comp_cursor[0].retired_total,
            comp_len: self.comp_len.iter().sum(),
            comp_retired_stamp: self.comp_retired_stamp[0],
            ta_head_qi: head_ta_qi,
            ta_last_raw: self.ta_cursors[head_ta_qi].last_raw,
            ta_retired_total: self.ta_cursors[head_ta_qi].retired_total,
            fs_head_qi: head_fs_qi,
            fs_last_raw: self.fs_cursors[head_fs_qi].last_raw,
            fs_retired_total: self.fs_cursors[head_fs_qi].retired_total,
            render_len: self.render_len,
            render_retired_stamp: self.render_retired_stamp,
        }
    }
}

/// Snapshot of [`Tier3CursorGate`] state for hang-detection diagnostics.
#[derive(Copy, Clone, Debug)]
pub(crate) struct Tier3CursorSnapshot {
    pub(crate) comp_last_raw: u32,
    pub(crate) comp_retired_total: u64,
    pub(crate) comp_len: usize,
    pub(crate) comp_retired_stamp: u64,
    pub(crate) ta_head_qi: usize,
    pub(crate) ta_last_raw: u32,
    pub(crate) ta_retired_total: u64,
    pub(crate) fs_head_qi: usize,
    pub(crate) fs_last_raw: u32,
    pub(crate) fs_retired_total: u64,
    pub(crate) render_len: usize,
    pub(crate) render_retired_stamp: u64,
}

/// Resets a single-command Tier 3 `tracking` record and its `cursor` before submission,
/// preserving the `cursor` GPU VA pointer at `tracking[0..8]`.
///
/// Tier 3 firmware 27.2 expects `tracking[8..TRACKING_STRIDE]` and `cursor[..CURSOR_STRIDE]`
/// to start zeroed at submission: firmware writes `tracking[0x0c]` during post-processing and
/// host retirement advances `cursor` to match so firmware unlinks `tracking[0x94]` on a
/// subsequent pass. Pre-initializing `cursor` to 1 or writing Classic notifier fields lets
/// firmware unlink immediately and allows a slot's command buffer to be zeroed while firmware
/// still holds deferred stamp-store references to its `JobMeta`.
pub(crate) fn reset_tier3_tracking(tracking: &mut [u8], cursor: &mut [u8]) {
    if tracking.len() < v27_2_abi::TRACKING_STRIDE || cursor.len() < 8 {
        return;
    }
    tracking[8..v27_2_abi::TRACKING_STRIDE].fill(0);
    let cur_len = cursor.len().min(v27_2_abi::CURSOR_STRIDE);
    cursor[..cur_len].fill(0);
}
/// FW 27.2 priority groups used by Tier 3 (`1=HIGH`, `2=MEDIUM`, `3=LOW`).
pub(crate) const TIER3_PRIO_HIGH: usize = 1;
pub(crate) const TIER3_PRIO_MEDIUM: usize = 2;
pub(crate) const TIER3_PRIO_LOW: usize = 3;
pub(crate) const TIER3_PRIO_GROUPS: [usize; 3] = [
    TIER3_PRIO_MEDIUM,
    TIER3_PRIO_HIGH,
    TIER3_PRIO_LOW,
];

/// Compute EWMA duration (us) at or above which a normal (`MEDIUM`) compute
/// queue is demoted to FW priority group 3 so normal (`MEDIUM`, group 2)
/// render and short compute can preempt it.
pub(crate) const TIER3_LONG_COMPUTE_EWMA_US: u32 = 10_000;

/// Aging thresholds preventing unbounded starvation of group-3 compute under
/// sustained group-2 render load while staying well below the ~3 s FW watchdog.
pub(crate) const TIER3_GROUP3_AGE_RENDERS: u32 = 64;
pub(crate) const TIER3_GROUP3_AGE_NS: u64 = 1_000_000_000;

/// Event slots assigned to the Tier 3 compute / TA / 3D DM queues across
/// priority groups 2 (`MEDIUM`, default), 1 (`HIGH`), and 3 (`LOW` / demoted
/// long compute).
pub(crate) const COMP_MED_QUEUES: usize = 4;
pub(crate) const COMP_HIGH_QUEUES: usize = 2;
pub(crate) const COMP_LOW_QUEUES: usize = 2;
pub(crate) const COMP_QUEUES: usize = COMP_MED_QUEUES + COMP_HIGH_QUEUES + COMP_LOW_QUEUES;
pub(crate) const COMP_EVENT_SLOTS: [u32; COMP_QUEUES] = [0, 3, 4, 5, 13, 14, 15, 16];
pub(crate) const COMP_GROUP_OF: [usize; COMP_QUEUES] = [2, 2, 2, 2, 1, 1, 3, 3];
pub(crate) const COMPUTE_EVENT_SLOT: u32 = COMP_EVENT_SLOTS[0];

pub(crate) const TA_QUEUES: usize = 3;
pub(crate) const TA_EVENT_SLOTS: [u32; TA_QUEUES] = [1, 17, 18];
pub(crate) const TA_GROUP_OF: [usize; TA_QUEUES] = [2, 1, 3];
pub(crate) const TA_EVENT_SLOT: u32 = TA_EVENT_SLOTS[0];

pub(crate) const FS_MED_QUEUES: usize = RENDER_PASS_SLOTS;
pub(crate) const FS_HIGH_QUEUES: usize = RENDER_PASS_SLOTS_BASE;
pub(crate) const FS_LOW_QUEUES: usize = RENDER_PASS_SLOTS_BASE;
pub(crate) const FS_QUEUES: usize = FS_MED_QUEUES + FS_HIGH_QUEUES + FS_LOW_QUEUES;
pub(crate) const FS_EVENT_SLOTS: [u32; FS_QUEUES] = [
    2, 6, 7, 8, 9, 10, 11, 12, 19, 20, 21, 22, 23, 24, 25, 26,
];
pub(crate) const FS_GROUP_OF: [usize; FS_QUEUES] = [
    2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 3, 3, 3, 3,
];
pub(crate) const FS_EVENT_SLOT: u32 = FS_EVENT_SLOTS[0];

/// Maps UAPI queue priority (`1=HIGH`, `2=MEDIUM`, `3=LOW`) to a FW 27.2
/// render priority group (`1..=3`), defaulting invalid values to `2`.
pub(crate) const fn tier3_render_group(uapi_prio: u8) -> usize {
    match uapi_prio {
        1 => TIER3_PRIO_HIGH,
        3 => TIER3_PRIO_LOW,
        _ => TIER3_PRIO_MEDIUM,
    }
}

/// Maps `(uapi_prio, ewma_us)` to an effective FW 27.2 compute priority group (`1..=3`).
///
/// Short (`< 10 ms`) and initial unknown (`0`) `MEDIUM` compute stays on group 2,
/// equal to `MEDIUM` render (preserving `concurrent.cr`). Sustained long `MEDIUM`
/// compute (`>= 10 ms`) demotes to group 3 so group-2 render preempts it cleanly.
pub(crate) const fn tier3_effective_compute_group(uapi_prio: u8, ewma_us: u32) -> usize {
    match uapi_prio {
        1 => TIER3_PRIO_HIGH,
        3 => TIER3_PRIO_LOW,
        _ if ewma_us >= TIER3_LONG_COMPUTE_EWMA_US => TIER3_PRIO_LOW,
        _ => TIER3_PRIO_MEDIUM,
    }
}

/// Returns true when group-2 renders must yield once to prevent starving an active
/// group-3 compute flight past the aging bound.
pub(crate) const fn tier3_group3_starving(
    g3_in_flight: bool,
    g2_renders_since_g3_progress: u32,
    g3_head_age_ns: u64,
) -> bool {
    g3_in_flight
        && g2_renders_since_g3_progress >= TIER3_GROUP3_AGE_RENDERS
        && g3_head_age_ns >= TIER3_GROUP3_AGE_NS
}

/// Returns `(start, end)` index range inside `compute_queues` for `group`.
pub(crate) const fn tier3_comp_group_range(group: usize) -> (usize, usize) {
    match group {
        TIER3_PRIO_HIGH => (COMP_MED_QUEUES, COMP_MED_QUEUES + COMP_HIGH_QUEUES),
        TIER3_PRIO_LOW => (COMP_MED_QUEUES + COMP_HIGH_QUEUES, COMP_QUEUES),
        _ => (0, COMP_MED_QUEUES),
    }
}

/// Returns the `ta_queues` index for `group`.
pub(crate) const fn tier3_ta_idx_for_group(group: usize) -> usize {
    match group {
        TIER3_PRIO_HIGH => 1,
        TIER3_PRIO_LOW => 2,
        _ => 0,
    }
}

/// Returns `(start, end)` index range inside `fs_queues` for `group`.
pub(crate) const fn tier3_fs_group_range(group: usize) -> (usize, usize) {
    match group {
        TIER3_PRIO_HIGH => (FS_MED_QUEUES, FS_MED_QUEUES + FS_HIGH_QUEUES),
        TIER3_PRIO_LOW => (FS_MED_QUEUES + FS_HIGH_QUEUES, FS_QUEUES),
        _ => (0, FS_MED_QUEUES),
    }
}

/// FW 27.2 TX submission channel index for `(group, dm)` (`dm`: 0=TA, 1=FS, 2=Compute).
pub(crate) const fn v27_2_tx_ring(group: usize, dm: usize) -> usize {
    3 * group + dm
}

/// FW 27.2 TX doorbell message for `(group, dm)` (`dm`: 0=TA, 1=FS, 2=Compute).
pub(crate) const fn v27_2_tx_doorbell(group: usize, dm: usize) -> u64 {
    V27_2_MSG_TX_DOORBELL | (4 * group + dm) as u64
}

/// Coalesced doorbell bit (`u16`) for `(group, dm)`, indexed by `4 * group + dm`.
pub(crate) const fn tier3_db_bit(group: usize, dm: usize) -> u16 {
    1u16 << (4 * group + dm)
}

/// Cross-group admission decision for `single_compute_queue()` SoCs (M1 Pro).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum Tier3SingleCompCheck {
    Allow,
    WaitQueue(usize),
    RetryUndrained,
}

/// Ensures at most one compute DM queue across all priority groups is busy or
/// undrained at a time on `single_compute_queue()` SoCs.
pub(crate) fn tier3_single_comp_check(
    target_qi: usize,
    in_flight: &[usize; COMP_QUEUES],
    drained: &[bool; COMP_QUEUES],
) -> Tier3SingleCompCheck {
    let mut undrained = false;
    for qi in 0..COMP_QUEUES {
        if qi == target_qi {
            continue;
        }
        if in_flight[qi] != 0 {
            return Tier3SingleCompCheck::WaitQueue(qi);
        }
        if !drained[qi] {
            undrained = true;
        }
    }
    if undrained {
        Tier3SingleCompCheck::RetryUndrained
    } else {
        Tier3SingleCompCheck::Allow
    }
}

/// Offset inside each 0x1000-byte Tier 3 command slot reserved for external
/// hardware opcode-4 barrier records (strictly above `command_buffer_bytes()`
/// = 0xc00 and `RENDER_G14X.fragment.bytes` = 0xca0, and strictly below
/// `INITBUF_AT` = 0xf00 and `OWN_BARRIER_AT` = 0xf40).
pub(crate) const TIER3_EXT_BARRIER_BASE: usize = 0xd80;
/// Maximum deduplicated external barrier records per Tier 3 command.
/// Matches the 5 public Tier 3 event slots (`COMP_EVENT_SLOTS[0..4]` + `FS_EVENT_SLOT`).
pub(crate) const TIER3_MAX_EXT_BARRIERS: usize = 5;
/// High bit mixed into Tier 3 `FwSource::gen` so fences from another backend
/// can never match Tier 3's `recovery_gen`.
pub(crate) const TIER3_SOURCE_GEN_TAG: u64 = 1u64 << 63;

const _: () = {
    assert!(TIER3_EXT_BARRIER_BASE >= 0xc00);
    assert!(TIER3_EXT_BARRIER_BASE >= 0xca0);
    assert!(
        TIER3_EXT_BARRIER_BASE + TIER3_MAX_EXT_BARRIERS * v27_2_render::OWN_BARRIER_SIZE
            <= v27_2_render::INITBUF_AT
    );
    assert!(v27_2_render::INITBUF_AT + 0x40 <= v27_2_render::OWN_BARRIER_AT);
    assert!(
        v27_2_render::OWN_BARRIER_AT + v27_2_render::OWN_BARRIER_SIZE
            <= v27_2_render::FS_BARRIER_AT
    );
    assert!(
        v27_2_render::FS_BARRIER_AT + v27_2_render::OWN_BARRIER_SIZE
            <= v27_2_abi::COMMAND_STRIDE
    );
};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Tier3HwWait {
    pub(crate) event_slot: u32,
    pub(crate) stamp: u64,
}

#[inline]
pub(crate) const fn tier3_comp_queue_for_slot(event_slot: u32) -> Option<usize> {
    let mut i = 0;
    while i < COMP_QUEUES {
        if COMP_EVENT_SLOTS[i] == event_slot {
            return Some(i);
        }
        i += 1;
    }
    None
}

#[inline]
pub(crate) const fn tier3_ta_queue_for_slot(event_slot: u32) -> Option<usize> {
    let mut i = 0;
    while i < TA_QUEUES {
        if TA_EVENT_SLOTS[i] == event_slot {
            return Some(i);
        }
        i += 1;
    }
    None
}

#[inline]
pub(crate) const fn tier3_fs_queue_for_slot(event_slot: u32) -> Option<usize> {
    let mut i = 0;
    while i < FS_QUEUES {
        if FS_EVENT_SLOTS[i] == event_slot {
            return Some(i);
        }
        i += 1;
    }
    None
}

#[inline]
pub(crate) const fn is_tier3_fs_slot(event_slot: u32) -> bool {
    tier3_fs_queue_for_slot(event_slot).is_some()
}

#[inline]
pub(crate) const fn is_tier3_event_slot(event_slot: u32) -> bool {
    tier3_comp_queue_for_slot(event_slot).is_some() || is_tier3_fs_slot(event_slot)
}

#[inline]
pub(crate) const fn is_valid_tier3_source(
    src: FwSource,
    vm_id: u32,
    gen: u64,
    no_query_access: bool,
    allow_render_wait: bool,
) -> bool {
    src.vm == vm_id
        && src.gen == gen
        && is_tier3_event_slot(src.qid)
        && (src.render == is_tier3_fs_slot(src.qid))
        && (allow_render_wait || !src.render)
        && (!src.has_host_ts || no_query_access)
        && src.ts != 0
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Tier3HwWaits {
    entries: [Tier3HwWait; TIER3_MAX_EXT_BARRIERS],
    len: usize,
    gen: u64,
}

impl Tier3HwWaits {
    pub(crate) const fn new(gen: u64) -> Self {
        Self {
            entries: [Tier3HwWait { event_slot: 0, stamp: 0 }; TIER3_MAX_EXT_BARRIERS],
            len: 0,
            gen,
        }
    }

    #[inline]
    pub(crate) const fn is_empty(&self) -> bool {
        self.len == 0
    }

    #[inline]
    pub(crate) const fn len(&self) -> usize {
        self.len
    }

    #[inline]
    pub(crate) const fn gen(&self) -> u64 {
        self.gen
    }

    #[inline]
    pub(crate) fn as_slice(&self) -> &[Tier3HwWait] {
        &self.entries[..self.len]
    }

    pub(crate) fn merge_source(
        &mut self,
        src: FwSource,
        vm_id: u32,
        no_query_access: bool,
        allow_render_wait: bool,
    ) -> bool {
        if !is_valid_tier3_source(src, vm_id, self.gen, no_query_access, allow_render_wait) {
            return false;
        }
        self.merge_entry(Tier3HwWait { event_slot: src.qid, stamp: src.ts }).is_some()
    }

    fn merge_entry(&mut self, wait: Tier3HwWait) -> Option<(usize, bool)> {
        for (i, e) in self.entries[..self.len].iter_mut().enumerate() {
            if e.event_slot == wait.event_slot {
                if wait.stamp > e.stamp {
                    e.stamp = wait.stamp;
                    return Some((i, true));
                }
                return Some((i, false));
            }
        }
        if self.len >= TIER3_MAX_EXT_BARRIERS {
            return None;
        }
        let idx = self.len;
        self.entries[idx] = wait;
        self.len += 1;
        Some((idx, true))
    }

    pub(crate) fn adopt_fence_with_fences(
        &mut self,
        f: &Fence,
        vm_id: u32,
        no_query_access: bool,
        allow_render_wait: bool,
        mut out_fences: Option<&mut [Option<Fence>; TIER3_MAX_EXT_BARRIERS]>,
    ) -> bool {
        let mut leaves: [Option<Fence>; 8] = [const { None }; 8];
        let Some(n) = shim::fence_leaves(f, &mut leaves) else {
            return false;
        };
        for leaf in leaves[..n].iter().flatten() {
            // SAFETY: `leaf` holds a live fence reference returned by `fence_leaves`.
            let Some(src) = (unsafe { fence::fw_source(leaf.raw()) }) else {
                return false;
            };
            if !is_valid_tier3_source(src, vm_id, self.gen, no_query_access, allow_render_wait) {
                return false;
            }
            let Some((idx, updated)) =
                self.merge_entry(Tier3HwWait { event_slot: src.qid, stamp: src.ts })
            else {
                return false;
            };
            if updated {
                if let Some(fences) = out_fences.as_deref_mut() {
                    fences[idx] = Some(leaf.clone());
                }
            }
        }
        true
    }

    pub(crate) fn adopt_fence(
        &mut self,
        f: &Fence,
        vm_id: u32,
        no_query_access: bool,
        allow_render_wait: bool,
    ) -> bool {
        self.adopt_fence_with_fences(f, vm_id, no_query_access, allow_render_wait, None)
    }
}

/// Returns `true` when `stamp` on `slot` was aborted without retiring
/// (`retired_mirror < stamp <= settled_unfinished`).
#[inline]
pub(crate) fn tier3_stamp_aborted(slot: &StampSlot, stamp: u64) -> bool {
    stamp != 0 && slot.retired_lockless() < stamp && slot.settled_unfinished(stamp)
}

/// Filters `waits` against `self_event_slot` (same hardware queue is already
/// FIFO) and stamps already retired in `comp_slots`/`render_slot`, deduplicating
/// by slot and keeping the max stamp. Note: `fs_queue` self-slot ordering uses
/// `#7150`'s `FS_BARRIER_AT` (`fs_waits` only carries compute fences) and
/// `ta_queue` does not wait on `FS_EVENT_SLOT` via opcode-4.
pub(crate) fn filter_tier3_hw_waits(
    waits: &[Tier3HwWait],
    self_event_slot: u32,
    mut is_retired: impl FnMut(u32, u64) -> bool,
) -> ([Tier3HwWait; TIER3_MAX_EXT_BARRIERS], usize) {
    let mut out = [Tier3HwWait { event_slot: 0, stamp: 0 }; TIER3_MAX_EXT_BARRIERS];
    let mut n = 0usize;
    for &w in waits {
        if w.event_slot == self_event_slot || w.stamp == 0 || !is_tier3_event_slot(w.event_slot) {
            continue;
        }
        if is_retired(w.event_slot, w.stamp) {
            continue;
        }
        if let Some(existing) = out[..n].iter_mut().find(|e| e.event_slot == w.event_slot) {
            if w.stamp > existing.stamp {
                existing.stamp = w.stamp;
            }
        } else if n < TIER3_MAX_EXT_BARRIERS {
            out[n] = w;
            n += 1;
        }
    }
    (out, n)
}

/// Advances a DM queue ring cursor by `count` command pointers and returns
/// `(next_head, last_ordinal)` where `last_ordinal` identifies the final command.
pub(crate) fn tier3_push_advance(
    capacity: u32,
    head: u32,
    retired: u32,
    published: u64,
    count: u32,
) -> Result<(u32, u64)> {
    if count == 0 {
        return Ok((head, published));
    }
    let next = v27_2_abi::queue_head(capacity, head, retired, count).map_err(|e| match e {
        QueueError::Full => EBUSY,
        QueueError::Geometry => EIO,
    })?;
    Ok((next, published.wrapping_add(u64::from(count))))
}

/// Selects a Tier 3 hardware compute DM queue (`0..in_flight.len()`) for `queue_id`.
/// Preserves sticky affinity while a userspace queue has an in-flight compute fence,
/// otherwise hashes `queue_id` across the group's queues and picks the first idle or
/// least-loaded slot without funneling unrelated queues onto queue 0.
pub(crate) fn tier3_pick_comp_queue(
    queue_id: u32,
    sticky_qi: Option<usize>,
    in_flight: &[usize],
    single: bool,
) -> usize {
    let n = in_flight.len();
    if single || n <= 1 {
        return 0;
    }
    if let Some(q) = sticky_qi {
        return q.min(n - 1);
    }
    let base = (queue_id as usize) % n;
    let mut best = base;
    let mut best_in_flight = in_flight[base];
    if best_in_flight == 0 {
        return best;
    }
    for off in 1..n {
        let cand = (base + off) % n;
        let inf = in_flight[cand];
        if inf < best_in_flight {
            best = cand;
            best_in_flight = inf;
            if inf == 0 {
                break;
            }
        }
    }
    best
}
/// Render group / submission channels (group 2, matching normal priority).
pub(crate) const RENDER_GROUP: usize = TIER3_PRIO_MEDIUM;
pub(crate) const TA_SUBMISSION_RING: usize = v27_2_tx_ring(RENDER_GROUP, 0);
pub(crate) const FS_SUBMISSION_RING: usize = v27_2_tx_ring(RENDER_GROUP, 1);
pub(crate) const TA_DOORBELL: u64 = v27_2_tx_doorbell(RENDER_GROUP, 0);
pub(crate) const FS_DOORBELL: u64 = v27_2_tx_doorbell(RENDER_GROUP, 1);
/// Initial and maximum TVB blocks held by one Tier 3 parameter buffer.
/// 64 blocks (8 MiB) prevents TA/FS pipelining stalls across 4 concurrent 1080p
/// geometry scenes before overflow stats trigger proactive growth; maximum matches
/// `PB_MAX_BLOCKS` (6578 blocks / ~822 MiB, one less than `PB_BLOCK_LIST_BYTES` has room for).
const INITIAL_TVB_BLOCKS: u32 = 64;
const MAX_TVB_BLOCKS: u32 = PB_MAX_BLOCKS as u32;

/// Outcome of a non-blocking Tier 3 submission attempt.
pub(crate) enum Tier3Submit {
    /// Command was published to firmware; `Fence` signals on completion via `StampSlot`.
    Submitted(Fence),
    /// Pool/render slot or VM-handover backpressure; caller should wait on `Fence` in `Backlog`.
    Wait(Fence),
    /// Unacked tracking slots need firmware scan before reuse; caller should retry from `Backlog`.
    Retry,
    /// Base render scratch slots are all in flight; caller should expand VM scratch outside
    /// the submit lock and retry immediately.
    ExpandRenderScratch,
}

fn rd32_vol(base: *mut u8, off: usize) -> u32 {
    // SAFETY: caller ensures `off + 4` lies within the live WC FwObj allocation.
    u32::from_le(unsafe { core::ptr::read_volatile(base.add(off).cast::<u32>()) })
}

fn wr32_vol(base: *mut u8, off: usize, val: u32) {
    // SAFETY: caller ensures `off + 4` lies within the live WC FwObj allocation.
    unsafe { core::ptr::write_volatile(base.add(off).cast::<u32>(), val.to_le()) };
}

fn wr64_vol(base: *mut u8, off: usize, val: u64) {
    // SAFETY: caller ensures `off + 8` lies within the live WC FwObj allocation.
    unsafe { core::ptr::write_volatile(base.add(off).cast::<u64>(), val.to_le()) };
}

fn slice_mut(obj: &FwObj) -> &mut [u8] {
    // SAFETY: `FwObj` owns a live `size`-byte coherent/WC mapping while held under caller sync.
    unsafe { core::slice::from_raw_parts_mut(obj.cpu, obj.size) }
}

fn slice_ref(obj: &FwObj) -> &[u8] {
    // SAFETY: `FwObj` owns a live `size`-byte coherent/WC mapping.
    unsafe { core::slice::from_raw_parts(obj.cpu, obj.size) }
}

/// Memory attribute policy for Tier 3 firmware-owned objects.
///
/// Firmware-private write-once-at-boot objects (`hardware`, `records`, `controller`,
/// `ids`, `directory`, and DM queue `queue`/`scheduler` headers) must be mapped
/// ASC-cached (`PTE_FW_CACHED_RW`): firmware executes ARM64 atomic operations on
/// private structures (e.g. power controller state) that fault with `DFSC 0x35`
/// on Normal Non-Cacheable memory. Host/firmware shared rings, cursors, stamps,
/// and control blocks remain ASC-uncached (`PTE_FW_SHARED_RW`).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum Tier3FwPteKind {
    Private,
    Shared,
}

pub(crate) const fn tier3_fw_pte(kind: Tier3FwPteKind) -> u64 {
    match kind {
        Tier3FwPteKind::Private => PTE_FW_CACHED_RW,
        Tier3FwPteKind::Shared => PTE_FW_SHARED_RW,
    }
}

/// Kernel-owned 27.2 DM queue: firmware-private headers (`queue`, `scheduler`) are
/// ASC-cached (`PTE_FW_CACHED_RW`), while host/firmware shared rings, positions,
/// and stamps stay CPU write-combined + ASC-uncached (`PTE_FW_SHARED_RW`).
struct Tier3DmQueue {
    queue: FwObj,
    positions: FwObj,
    pointers: FwObj,
    scheduler: FwObj,
    queue_stamps: FwObj,
    user_stamp: FwObj,
    fw_stamp: FwObj,
    dm: u32,
    ring_idx: usize,
    event_slot: u32,
    head: u32,
    published: u64,
    stamp_seq: u64,
    announced: bool,
}

impl Tier3DmQueue {
    #[inline(never)]
    fn new(
        pool: &Arc<FwPool>,
        layout: &Layout,
        dm: u32,
        ring_idx: usize,
        priority_row: usize,
        event_slot: u32,
    ) -> Result<KBox<Self>> {
        let priv_pte = tier3_fw_pte(Tier3FwPteKind::Private);
        let shared_pte = tier3_fw_pte(Tier3FwPteKind::Shared);
        let q = KBox::init(
            try_init!(Self {
                queue: pool.alloc_raw_wc(0x4000, priv_pte, true)?,
                positions: pool.alloc_raw_wc(0x4000, shared_pte, true)?,
                pointers: pool.alloc_raw_wc(0x4000, shared_pte, true)?,
                scheduler: pool.alloc_raw_wc(0x4000, priv_pte, true)?,
                queue_stamps: pool.alloc_raw_wc(0x4000, shared_pte, true)?,
                user_stamp: pool.alloc_raw_wc(0x4000, shared_pte, true)?,
                fw_stamp: pool.alloc_raw_wc(0x4000, shared_pte, true)?,
                dm,
                ring_idx,
                event_slot,
                head: 0,
                published: 0,
                stamp_seq: 0,
                announced: false,
            }),
            GFP_KERNEL,
        )?;

        let queue_stamps_va = q.queue_stamps.gpu_va;
        let positions_va = q.positions.gpu_va;
        let pointers_va = q.pointers.gpu_va;
        let queue_va = q.queue.gpu_va;
        let scheduler_va = q.scheduler.gpu_va;

        put_u64(slice_mut(&q.queue_stamps), 8, queue_stamps_va);
        v27_2_root::init_v27_2_scheduler_context(slice_mut(&q.scheduler), layout)?;
        v27_2_root::put_v27_2_queue_header(
            slice_mut(&q.queue),
            layout,
            [
                positions_va,
                pointers_va,
                queue_stamps_va,
                queue_va + 0x90,
                scheduler_va,
            ],
            priority_row,
        )?;
        put_u32(slice_mut(&q.positions), 0x50, QUEUE_CAPACITY);
        shim::dsb_sy();

        Ok(q)
    }

    fn next_stamp_pair(&mut self) -> (u64, u32) {
        self.stamp_seq = self.stamp_seq.wrapping_add(1);
        (self.stamp_seq, (self.stamp_seq as u32) << 8)
    }

    fn next_stamp(&mut self) -> u32 {
        self.next_stamp_pair().1
    }

    fn retired_cursor(&self) -> u32 {
        shim::dsb_ld();
        rd32_vol(self.positions.cpu, 0)
    }

    fn read_user_stamp(&self) -> u32 {
        shim::dsb_ld();
        rd32_vol(self.user_stamp.cpu, 0)
    }

    fn push_command(&mut self, cmd_va: u64) -> Result<(u32, u64)> {
        self.push_commands(&[cmd_va])
    }

    fn can_push(&self, count: u32) -> bool {
        if count == 0 {
            return true;
        }
        v27_2_abi::queue_head(QUEUE_CAPACITY, self.head, self.retired_cursor(), count).is_ok()
    }

    fn push_commands(&mut self, cmd_vas: &[u64]) -> Result<(u32, u64)> {
        let count = u32::try_from(cmd_vas.len()).map_err(|_| EINVAL)?;
        if count == 0 {
            return Ok((self.head, self.published));
        }
        let retired = self.retired_cursor();
        let (next, last_ord) =
            tier3_push_advance(QUEUE_CAPACITY, self.head, retired, self.published, count)?;
        let mut idx = self.head;
        for &cmd_va in cmd_vas {
            wr64_vol(self.pointers.cpu, (idx as usize) * 8, cmd_va);
            idx = (idx + 1) % QUEUE_CAPACITY;
        }
        shim::dsb_sy();
        self.head = next;
        self.published = last_ord;
        wr32_vol(self.positions.cpu, 0x40, next);
        shim::dsb_sy();
        Ok((next, last_ord))
    }
}

/// 48-slot double-buffered Tier 3 compute command pool (`#6154` invariants).
struct Tier3CompPool {
    commands: FwObj,
    streams: FwObj,
    tracking: FwObj,
    cursors: FwObj,
    stamps: FwObj,
    state: PoolState,
    preempt1: u64,
    preempt_bytes: usize,
}

impl Tier3CompPool {
    #[inline(never)]
    fn new(pool: &Arc<FwPool>, layout: &Layout, preempt1: u64) -> Result<KBox<Self>> {
        let cmd_pte = if layout.commands_read_by_gpu() {
            PTE_GPU_FW_SHARED_RW
        } else {
            PTE_FW_SHARED_RW
        };
        let preempt_bytes =
            (((preempt1 as usize) + 0x4000 + PAGE_SIZE - 1) & !(PAGE_SIZE - 1)).max(PAGE_SIZE);
        let cp = KBox::init(
            try_init!(Self {
                commands: pool.alloc_raw_wc(POOL_COMMANDS_BYTES, cmd_pte, true)?,
                streams: pool.alloc_raw_wc(POOL_STREAMS_BYTES, PTE_FW_SHARED_RW, true)?,
                tracking: pool.alloc_raw_wc(POOL_TRACKING_BYTES, PTE_FW_SHARED_RW, true)?,
                cursors: pool.alloc_raw_wc(POOL_CURSORS_BYTES, PTE_FW_SHARED_RW, true)?,
                stamps: pool.alloc_raw_wc(POOL_STAMPS_BYTES, PTE_FW_SHARED_RW, true)?,
                state: PoolState::new(),
                preempt1,
                preempt_bytes,
            }),
            GFP_KERNEL,
        )?;

        let cursors_va = cp.cursors.gpu_va;
        let trk = slice_mut(&cp.tracking);
        for slot in 0..v27_2_abi::POOL_SLOTS {
            for buf in 0..v27_2_pool::POOL_BUFFERS {
                if let Some(off) = v27_2_pool::slot_offsets(slot, buf) {
                    put_u64(trk, off.tracking, cursors_va + off.cursor as u64);
                }
            }
        }
        shim::dsb_sy();

        Ok(cp)
    }
}

/// Initial lazily-backed render client-scratch slots per VM (keeps baseline pinned memory at
/// 4 slots until a 5th concurrent scene actually needs expansion).
pub(crate) const RENDER_PASS_SLOTS_BASE: usize = 4;
/// Maximum number of rotating heavy render client-scratch slots reserved in VA space
/// (8 allows deeper TA/FS pipelining when expanded lazily from `RENDER_PASS_SLOTS_BASE`).
pub(crate) const RENDER_PASS_SLOTS: usize = 8;
/// Number of double-buffered firmware command/tracking slots for Tier 3 render.
///
/// Decoupled from [`RENDER_PASS_SLOTS`] because firmware unlinks a retired slot's
/// `tracking[0x94]` only on a subsequent command pass (never on an empty doorbell):
/// with `RENDER_CMD_SLOTS > RENDER_PASS_SLOTS`, retiring all active render passes
/// together can never exhaust unlinked command slots.
pub(crate) const RENDER_CMD_SLOTS: usize = 16;
pub(crate) const RENDER_CMD_BUFFERS: usize = 2;
pub(crate) const RENDER_SCENE_STRIDE: usize = 0x80;
pub(crate) const RENDER_CTL_STRIDE: usize = 0x80;

pub(crate) const RENDER_CMD_POOL_COMMANDS_BYTES: usize =
    RENDER_CMD_SLOTS * RENDER_CMD_BUFFERS * 2 * v27_2_abi::COMMAND_STRIDE;
pub(crate) const RENDER_CMD_POOL_STREAMS_BYTES: usize =
    RENDER_CMD_SLOTS * RENDER_CMD_BUFFERS * 2 * v27_2_abi::STREAM_STRIDE;
pub(crate) const RENDER_CMD_POOL_TRACKING_BYTES: usize =
    RENDER_CMD_SLOTS * RENDER_CMD_BUFFERS * 2 * v27_2_abi::TRACKING_STRIDE;
pub(crate) const RENDER_CMD_POOL_CURSORS_BYTES: usize =
    RENDER_CMD_SLOTS * RENDER_CMD_BUFFERS * 2 * v27_2_abi::CURSOR_STRIDE;
pub(crate) const RENDER_CMD_POOL_STAMPS_BYTES: usize =
    RENDER_CMD_SLOTS * RENDER_CMD_BUFFERS * 2 * v27_2_abi::STAMPS_STRIDE;
pub(crate) const RENDER_CMD_POOL_SCENES_BYTES: usize =
    RENDER_CMD_SLOTS * RENDER_CMD_BUFFERS * RENDER_SCENE_STRIDE;
pub(crate) const RENDER_CMD_POOL_CTLS_BYTES: usize =
    RENDER_CMD_SLOTS * RENDER_CMD_BUFFERS * RENDER_CTL_STRIDE;

/// Byte offsets inside [`Tier3RenderCmdPool`] for one `(slot, buf)` double-buffered
/// TA + 3D command pair and its companion 27.2 scene / control word.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct RenderCmdOffsets {
    pub(crate) ta_cmd: usize,
    pub(crate) fs_cmd: usize,
    pub(crate) ta_stream: usize,
    pub(crate) fs_stream: usize,
    pub(crate) ta_tracking: usize,
    pub(crate) fs_tracking: usize,
    pub(crate) ta_cursor: usize,
    pub(crate) fs_cursor: usize,
    pub(crate) ta_stamps: usize,
    pub(crate) fs_stamps: usize,
    pub(crate) scene: usize,
    pub(crate) control_word: usize,
}

/// Computes packed [`Tier3RenderCmdPool`] offsets for `(slot, buf)`.
pub(crate) const fn render_cmd_offsets(slot: usize, buf: usize) -> Option<RenderCmdOffsets> {
    if slot >= RENDER_CMD_SLOTS || buf >= RENDER_CMD_BUFFERS {
        return None;
    }
    let pair = slot * RENDER_CMD_BUFFERS + buf;
    let ta = pair * 2;
    let fs = ta + 1;
    Some(RenderCmdOffsets {
        ta_cmd: ta * v27_2_abi::COMMAND_STRIDE,
        fs_cmd: fs * v27_2_abi::COMMAND_STRIDE,
        ta_stream: ta * v27_2_abi::STREAM_STRIDE,
        fs_stream: fs * v27_2_abi::STREAM_STRIDE,
        ta_tracking: ta * v27_2_abi::TRACKING_STRIDE,
        fs_tracking: fs * v27_2_abi::TRACKING_STRIDE,
        ta_cursor: ta * v27_2_abi::CURSOR_STRIDE,
        fs_cursor: fs * v27_2_abi::CURSOR_STRIDE,
        ta_stamps: ta * v27_2_abi::STAMPS_STRIDE,
        fs_stamps: fs * v27_2_abi::STAMPS_STRIDE,
        scene: pair * RENDER_SCENE_STRIDE,
        control_word: pair * RENDER_CTL_STRIDE,
    })
}

/// Compact 16-slot double-buffered Tier 3 render command/tracking/scene pool.
struct Tier3RenderCmdPool {
    commands: FwObj,
    streams: FwObj,
    tracking: FwObj,
    cursors: FwObj,
    stamps: FwObj,
    scenes: FwObj,
    control_words: FwObj,
}

impl Tier3RenderCmdPool {
    #[inline(never)]
    fn new(pool: &Arc<FwPool>, cmd_pte: u64) -> Result<KBox<Self>> {
        let rp = KBox::init(
            try_init!(Self {
                commands: pool.alloc_raw_wc(RENDER_CMD_POOL_COMMANDS_BYTES, cmd_pte, true)?,
                streams: pool.alloc_raw_wc(RENDER_CMD_POOL_STREAMS_BYTES, PTE_FW_SHARED_RW, true)?,
                tracking: pool.alloc_raw_wc(
                    RENDER_CMD_POOL_TRACKING_BYTES,
                    PTE_FW_SHARED_RW,
                    true,
                )?,
                cursors: pool.alloc_raw_wc(RENDER_CMD_POOL_CURSORS_BYTES, PTE_FW_SHARED_RW, true)?,
                stamps: pool.alloc_raw_wc(RENDER_CMD_POOL_STAMPS_BYTES, PTE_FW_SHARED_RW, true)?,
                scenes: pool.alloc_raw_wc(
                    RENDER_CMD_POOL_SCENES_BYTES,
                    PTE_GPU_FW_SHARED_RW,
                    true,
                )?,
                control_words: pool.alloc_raw_wc(
                    RENDER_CMD_POOL_CTLS_BYTES,
                    PTE_GPU_FW_SHARED_RW,
                    true,
                )?,
            }),
            GFP_KERNEL,
        )?;
        let cursors_va = rp.cursors.gpu_va;
        let trk = slice_mut(&rp.tracking);
        for slot in 0..RENDER_CMD_SLOTS {
            for buf in 0..RENDER_CMD_BUFFERS {
                if let Some(off) = render_cmd_offsets(slot, buf) {
                    put_u64(trk, off.ta_tracking, cursors_va + off.ta_cursor as u64);
                    put_u64(trk, off.fs_tracking, cursors_va + off.fs_cursor as u64);
                }
            }
        }
        shim::dsb_sy();
        Ok(rp)
    }
}

/// Heap-boxed parameter-buffer backing allocations (including persistent `pb_info`,
/// matching `drm/asahi/g14_v27_2_render.rs` `Binding::info`).
struct Tier3PbBufs {
    pb_info: FwObj,
    page_list: FwObj,
    block_list: FwObj,
    block_ctl: FwObj,
    counter: FwObj,
    stats: FwObj,
    kernel_buf: FwObj,
}

impl Tier3PbBufs {
    #[inline(never)]
    fn new(pool: &Arc<FwPool>) -> Result<KBox<Self>> {
        let pb = KBox::new(
            Self {
                pb_info: pool.alloc_raw_wc(PAGE_SIZE, PTE_GPU_FW_SHARED_RW, true)?,
                page_list: pool.alloc_raw_wc_with(
                    PB_PAGE_LIST_BYTES,
                    crate::fw::CachedFamily::Descriptor,
                    true,
                    |_| PTE_GPU_FW_CACHED_RW,
                )?,
                block_list: pool.alloc_raw_wc(PB_BLOCK_LIST_BYTES, PTE_GPU_FW_SHARED_RW, true)?,
                block_ctl: pool.alloc_raw_wc(PB_BLOCK_CTL_BYTES, PTE_GPU_FW_SHARED_RW, true)?,
                counter: pool.alloc_raw_wc(PB_COUNTER_BYTES, PTE_GPU_FW_SHARED_RW, true)?,
                stats: pool.alloc_raw_wc(PB_STATS_BYTES, PTE_GPU_FW_SHARED_RW, true)?,
                kernel_buf: pool.alloc_raw_wc(PB_KERNEL_BUF_BYTES, PTE_FW_SHARED_RW, true)?,
            },
            GFP_KERNEL,
        )?;
        let _ = v27_2_buffer::init_pb_stats(slice_mut(&pb.stats));
        Ok(pb)
    }
}

/// Appends external opcode-4 barriers for any active 3D DM queue not already covered by
/// `FS_BARRIER_AT` on `last_fs_qi`. When `last_fs_covers_prior` is true (pure dependent
/// render chains or a single in-flight render), no extra barriers are added. Returns
/// `Err(())` only if appending would exceed `TIER3_MAX_EXT_BARRIERS`.
pub(crate) fn tier3_collect_uncovered_fs_waits(
    last_fs_qi: usize,
    last_fs_covers_prior: bool,
    active_slots: &[(usize, u64)],
    ext_waits: &mut [Tier3HwWait; TIER3_MAX_EXT_BARRIERS],
    n_ext: &mut usize,
) -> core::result::Result<(), ()> {
    if last_fs_covers_prior {
        return Ok(());
    }
    for &(qi, q_stamp) in active_slots {
        if qi == last_fs_qi || qi >= FS_QUEUES || q_stamp == 0 {
            continue;
        }
        let ev = FS_EVENT_SLOTS[qi];
        let mut merged = false;
        for w in ext_waits[..*n_ext].iter_mut() {
            if w.event_slot == ev {
                if q_stamp > w.stamp {
                    w.stamp = q_stamp;
                }
                merged = true;
                break;
            }
        }
        if !merged {
            if *n_ext >= TIER3_MAX_EXT_BARRIERS {
                return Err(());
            }
            ext_waits[*n_ext] = Tier3HwWait {
                event_slot: ev,
                stamp: q_stamp,
            };
            *n_ext += 1;
        }
    }
    Ok(())
}

/// Checks whether a per-queue 3D stamp `stamp` was aborted without retiring.
#[inline]
pub(crate) const fn tier3_fs_q_stamp_aborted(stamp: u64, retired: u64, aborted: u64) -> bool {
    stamp > retired && stamp <= aborted
}

enum RenderSlotState {
    Free,
    InFlight {
        fs_stamp: u64,
        q_stamp: u64,
        fs_qi: usize,
        _vm: Arc<Vm>,
    },
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
enum RenderCmdSlotState {
    Free,
    InFlight { fs_stamp: u64 },
    Unacked,
}

/// Returns true when switching Tier 3 render to `vm_uid` must wait for the previous VM
/// to drain both in-flight slots and firmware DM post-render retirement (`retired_cursor == head`).
pub(crate) const fn tier3_vm_switch_blocked(
    last_vm_uid: u64,
    vm_uid: u64,
    active: usize,
    dm_drained: bool,
) -> bool {
    last_vm_uid != vm_uid && (active > 0 || !dm_drained)
}

/// Returns true while `vm_uid` still owns an in-flight Tier 3 slot or was the last VM on a DM
/// queue whose firmware `retired_cursor` has not yet reached `head`.
pub(crate) const fn tier3_vm_busy(
    has_slot_vm: bool,
    last_vm_uid: u64,
    vm_uid: u64,
    dm_drained: bool,
) -> bool {
    has_slot_vm || (last_vm_uid == vm_uid && !dm_drained)
}

/// Returns the spare double-buffer index (`0` or `1`) opposite the currently published side.
pub(crate) const fn render_spare_side(pub_side: usize) -> usize {
    1 - (pub_side & 1)
}

/// Returns true only when firmware has unlinked (`tracking[0x94] == 0`) both TA and FS on the
/// slot's last published side (guaranteeing an extra unlink pass has elapsed since the spare
/// side was retired) as well as defensively on the spare side itself.
pub(crate) const fn tier3_render_slot_unlinked(
    pub_ta_reg: u32,
    pub_fs_reg: u32,
    spare_ta_reg: u32,
    spare_fs_reg: u32,
) -> bool {
    pub_ta_reg == 0 && pub_fs_reg == 0 && spare_ta_reg == 0 && spare_fs_reg == 0
}

/// Returns true when a Tier 3 render must emit a prior-FS firmware barrier on `fs_queue`
/// before its own `OWN_BARRIER(TA)` and fragment command.
///
/// Firmware 27.2 can overlap back-to-back fragment commands on `fs_queue` unless ordered by
/// an explicit barrier record: when `frag_prior_render != 0` (e.g. `DRM_ASAHI_RENDER_FRAGMENT_BARRIERS`
/// where TA pipelines ahead of the prior render's FS), the fragment half must wait on the prior
/// in-flight fragment stamp before starting.
pub(crate) const fn tier3_render_needs_fs_barrier(
    frag_prior_render: u64,
    active_scenes: usize,
    last_fs_stamp: Option<u32>,
) -> bool {
    frag_prior_render != 0 && active_scenes > 0 && last_fs_stamp.is_some()
}

/// Grace window (ns) a waiting Tier 3 render VM holds the render pipe after the previous VM
/// finishes draining (`active_scenes == 0 && dm_drained`). Matches `CLASSIC_WAITER_GRACE_NS`:
/// long enough for a woken deferred worker to enter `submit_render`, short enough that an
/// abandoned waiter cannot wedge another VM once the pipe drains.
pub(crate) const TIER3_HANDOVER_GRACE_NS: u64 = 20_000_000;
const TIER3_HANDOVER_CAP: usize = 8;

/// FIFO cross-VM handover queue for Tier 3 renders.
///
/// While `last_vm_uid` holds in-flight scenes or unread firmware DM cursors, a
/// foreign VM is refused by `tier3_vm_switch_blocked` and registers here so the
/// active VM drains its current in-flight batch instead of starving waiting VMs.
/// The head waiter's grace timer (`TIER3_HANDOVER_GRACE_NS`) only ticks while
/// the render pipe is idle (`active_scenes == 0 && dm_drained`), so a long
/// in-flight frame never expires a waiter before it can enter.
#[derive(Copy, Clone, Debug)]
pub(crate) struct Tier3RenderHandover {
    waiters: [u64; TIER3_HANDOVER_CAP],
    len: usize,
    head_idle_since_ns: Option<u64>,
}

impl Tier3RenderHandover {
    pub(crate) const fn new() -> Self {
        Self {
            waiters: [0; TIER3_HANDOVER_CAP],
            len: 0,
            head_idle_since_ns: None,
        }
    }

    pub(crate) const fn is_empty(&self) -> bool {
        self.len == 0
    }

    pub(crate) fn note_waiting(&mut self, vm_uid: u64) {
        if vm_uid == 0 || self.waiters[..self.len].contains(&vm_uid) {
            return;
        }
        if self.len < TIER3_HANDOVER_CAP {
            self.waiters[self.len] = vm_uid;
            self.len += 1;
        }
    }

    fn pop_front(&mut self) {
        if self.len == 0 {
            return;
        }
        self.waiters.copy_within(1..self.len, 0);
        self.len -= 1;
        self.waiters[self.len] = 0;
        self.head_idle_since_ns = None;
    }

    pub(crate) fn remove(&mut self, vm_uid: u64) {
        let Some(pos) = self.waiters[..self.len].iter().position(|&u| u == vm_uid) else {
            return;
        };
        self.waiters.copy_within(pos + 1..self.len, pos);
        self.len -= 1;
        self.waiters[self.len] = 0;
        if pos == 0 {
            self.head_idle_since_ns = None;
        }
    }

    pub(crate) fn clear(&mut self) {
        self.waiters = [0; TIER3_HANDOVER_CAP];
        self.len = 0;
        self.head_idle_since_ns = None;
    }

    /// Returns true when `vm_uid` must yield to a queued render handover waiter.
    /// `idle` is true only when both `active_scenes == 0` and all TA/FS DM cursors
    /// have drained (`retired_cursor == head`).
    pub(crate) fn should_yield(&mut self, vm_uid: u64, idle: bool, now_ns: u64) -> bool {
        if self.len == 0 {
            self.head_idle_since_ns = None;
            return false;
        }
        if !idle {
            self.head_idle_since_ns = None;
            return self.waiters[0] != vm_uid;
        }
        if self.waiters[0] == vm_uid {
            self.head_idle_since_ns = Some(now_ns);
            return false;
        }
        match self.head_idle_since_ns {
            None => {
                self.head_idle_since_ns = Some(now_ns);
                true
            }
            Some(since) if now_ns.saturating_sub(since) < TIER3_HANDOVER_GRACE_NS => true,
            Some(_) => {
                self.pop_front();
                if self.len == 0 {
                    false
                } else if self.waiters[0] == vm_uid {
                    self.head_idle_since_ns = Some(now_ns);
                    false
                } else {
                    self.head_idle_since_ns = Some(now_ns);
                    true
                }
            }
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn head(&self) -> Option<u64> {
        if self.len == 0 {
            None
        } else {
            Some(self.waiters[0])
        }
    }
}

/// Device-scoped Tier 3 parameter buffer and 16-slot render command pool (per-VM render
/// scratch lives in `Vm::ensure_tier3_render_scratch` so VM switches never scrub).
struct Tier3RenderState {
    pb_slots: KBox<PbSlotAllocator>,
    pb_token: Option<SlotToken>,
    pb: KBox<Tier3PbBufs>,
    tvb_blocks: KVec<PinnedPages>,
    cmd_pool: KBox<Tier3RenderCmdPool>,
    cmd_pub_side: [usize; RENDER_CMD_SLOTS],
    cmd_state: [RenderCmdSlotState; RENDER_CMD_SLOTS],
    next_cmd_slot: usize,
    slot_state: [RenderSlotState; RENDER_PASS_SLOTS],
    active_scenes: usize,
    next_buf: usize,
    pb_initialized: bool,
    allocated_blocks: u32,
    published_blocks: u32,
    counter_seq: u32,
    last_fs: Option<(usize, u32, bool)>,
    last_vm_uid: u64,
    handover: Tier3RenderHandover,
    mapped_vms: KVec<(u64, u32)>,
    active_render_vm: Option<Arc<Vm>>,
    records_late_since: Option<Instant<Monotonic>>,
}

impl Tier3RenderState {
    fn tvb_block_va(blk_idx: u32) -> u64 {
        TIER3_TVB_LOWER_BASE + (blk_idx as u64) * (PB_BLOCK_SIZE as u64)
    }

    const fn slot_va(base: u64, slot: usize) -> u64 {
        base + (slot as u64) * TIER3_RENDER_SLOT_STRIDE
    }

    #[inline(never)]
    fn new(
        raw_dev: *mut bindings::device,
        pool: &Arc<FwPool>,
        layout: &Layout,
    ) -> Result<KBox<Self>> {
        let cmd_pte = if layout.commands_read_by_gpu() {
            PTE_GPU_FW_SHARED_RW
        } else {
            PTE_FW_SHARED_RW
        };
        let pb = Tier3PbBufs::new(pool)?;
        let cmd_pool = Tier3RenderCmdPool::new(pool, cmd_pte)?;

        let mut tvb_blocks = KVec::with_capacity(INITIAL_TVB_BLOCKS as usize, GFP_KERNEL)?;
        for blk_idx in 0..INITIAL_TVB_BLOCKS {
            let blk = PinnedPages::new(raw_dev, PB_BLOCK_SIZE)?;
            v27_2_buffer::encode_block_descriptor(
                slice_mut(&pb.block_list),
                blk_idx as usize,
                Self::tvb_block_va(blk_idx),
            )
            .map_err(|_| EINVAL)?;
            tvb_blocks.push(blk, GFP_KERNEL)?;
        }
        v27_2_buffer::encode_block_control(slice_mut(&pb.block_ctl), INITIAL_TVB_BLOCKS)
            .map_err(|_| EINVAL)?;
        shim::dsb_sy();

        let mut pb_slots_uninit = KBox::<PbSlotAllocator>::new_uninit(GFP_KERNEL)?;
        // SAFETY: `PbSlotAllocator` consists solely of `bool`/`u64` fields where all-zero
        // is valid (`in_use=false, epoch=0, last_used=0, clock=0`) and `init_after_zero()`
        // sets `next_epoch = 1` before `assume_init`.
        let pb_slots = unsafe {
            let p = pb_slots_uninit.as_mut_ptr();
            core::ptr::write_bytes(p, 0, 1);
            (*p).init_after_zero();
            pb_slots_uninit.assume_init()
        };

        Ok(KBox::new(
            Self {
                pb_slots,
                pb_token: None,
                pb,
                tvb_blocks,
                cmd_pool,
                cmd_pub_side: [0; RENDER_CMD_SLOTS],
                cmd_state: [RenderCmdSlotState::Free; RENDER_CMD_SLOTS],
                next_cmd_slot: 0,
                slot_state: [const { RenderSlotState::Free }; RENDER_PASS_SLOTS],
                active_scenes: 0,
                next_buf: 0,
                pb_initialized: false,
                allocated_blocks: INITIAL_TVB_BLOCKS,
                published_blocks: INITIAL_TVB_BLOCKS,
                counter_seq: 0,
                last_fs: None,
                last_vm_uid: 0,
                handover: Tier3RenderHandover::new(),
                mapped_vms: KVec::new(),
                active_render_vm: None,
                records_late_since: None,
            },
            GFP_KERNEL,
        )?)
    }

    fn ensure_tvb_mapped(&mut self, vm: &Arc<Vm>) -> Result {
        let uid = vm.uid();
        let start_idx = self
            .mapped_vms
            .iter()
            .find(|(u, _)| *u == uid)
            .map_or(0, |(_, cnt)| *cnt);
        let new_blks = self.allocated_blocks.saturating_sub(start_idx) as usize;
        if start_idx != 0 && new_blks == 0 {
            return Ok(());
        }
        let mut batch: KVec<(u64, &[u64], u64)> = KVec::with_capacity(new_blks, GFP_KERNEL)?;
        for blk_idx in start_idx..self.allocated_blocks {
            let blk = self.tvb_blocks.get(blk_idx as usize).ok_or(EINVAL)?;
            batch.push(
                (Self::tvb_block_va(blk_idx), blk.pages(), PTE_GPU_CACHED_RW),
                GFP_KERNEL,
            )?;
        }
        vm.map_internal_batch(&batch)?;
        if let Some((_, cnt)) = self.mapped_vms.iter_mut().find(|(u, _)| *u == uid) {
            *cnt = self.allocated_blocks;
        } else {
            if self.mapped_vms.len() >= 128 {
                let _ = self.mapped_vms.remove(0);
            }
            self.mapped_vms.push((uid, self.allocated_blocks), GFP_KERNEL)?;
        }
        Ok(())
    }

    fn grow_blocks(
        &mut self,
        raw_dev: *mut bindings::device,
        add: u32,
        update_published: bool,
    ) -> bool {
        let target = self.allocated_blocks.saturating_add(add);
        if target > MAX_TVB_BLOCKS {
            return false;
        }
        let prev = self.allocated_blocks;
        for blk_idx in prev..target {
            let Ok(blk) = PinnedPages::new(raw_dev, PB_BLOCK_SIZE) else {
                self.tvb_blocks.truncate(prev as usize);
                return false;
            };
            let lower_va = Self::tvb_block_va(blk_idx);
            if v27_2_buffer::encode_block_descriptor(
                slice_mut(&self.pb.block_list),
                blk_idx as usize,
                lower_va,
            )
            .is_err()
            {
                self.tvb_blocks.truncate(prev as usize);
                return false;
            }
            if self.tvb_blocks.push(blk, GFP_KERNEL).is_err() {
                self.tvb_blocks.truncate(prev as usize);
                return false;
            }
        }
        if let Some(ref vm) = self.active_render_vm {
            let mapped = (|| -> bool {
                let count = (target - prev) as usize;
                let Ok(mut batch) = KVec::<(u64, &[u64], u64)>::with_capacity(count, GFP_KERNEL)
                else {
                    return false;
                };
                for blk_idx in prev..target {
                    let Some(blk) = self.tvb_blocks.get(blk_idx as usize) else {
                        return false;
                    };
                    if batch
                        .push(
                            (Self::tvb_block_va(blk_idx), blk.pages(), PTE_GPU_CACHED_RW),
                            GFP_KERNEL,
                        )
                        .is_err()
                    {
                        return false;
                    }
                }
                if vm.map_internal_batch(&batch).is_err() {
                    let span = ((target - prev) as u64) * (PB_BLOCK_SIZE as u64);
                    vm.unmap_internal_ranges(&[(Self::tvb_block_va(prev), span)]);
                    return false;
                }
                true
            })();
            if !mapped {
                self.tvb_blocks.truncate(prev as usize);
                return false;
            }
        }
        self.allocated_blocks = target;
        if update_published {
            self.published_blocks = target;
        }
        if let Some(ref vm) = self.active_render_vm {
            let uid = vm.uid();
            if let Some((_, cnt)) = self.mapped_vms.iter_mut().find(|(u, _)| *u == uid) {
                *cnt = target;
            }
        }
        let _ = v27_2_buffer::encode_block_control(
            slice_mut(&self.pb.block_ctl),
            self.allocated_blocks,
        );
        shim::dsb_sy();
        true
    }
}

struct Tier3SubmitInner {
    compute_queues: [KBox<Tier3DmQueue>; COMP_QUEUES],
    ta_queues: [KBox<Tier3DmQueue>; TA_QUEUES],
    fs_queues: [KBox<Tier3DmQueue>; FS_QUEUES],
    comp_pool: KBox<Tier3CompPool>,
    render: KBox<Tier3RenderState>,
    comp_slot_stamp: [u64; v27_2_abi::POOL_SLOTS],
    comp_slot_qi: [u8; v27_2_abi::POOL_SLOTS],
    comp_slot_vm: [Option<Arc<Vm>>; v27_2_abi::POOL_SLOTS],
    comp_in_flight: usize,
    comp_tx_pending_mask: u16,
    render_db_pending: u16,
    last_comp_vm_uid: [u64; COMP_QUEUES],
    g2_renders_since_g3_progress: u32,
    g3_retired_snapshot: [u64; COMP_LOW_QUEUES],
    g3_head_since_ns: Option<u64>,
    sequence: u64,
    auto_pm: v27_2_abi::AutoPmState,
    comp_records_late_since: Option<Instant<Monotonic>>,
}

/// RAII guard for direct UAT alias mappings created in `init_boot_tables`.
/// Declared before `keepalive` / `_keepalive` so alias PTEs are unmapped before
/// the backing `FwObj` pages are returned to the page allocator.
struct Tier3UatAliases {
    uat: Arc<Uat>,
    bufmgr_low: bool,
    bufmgr_high: bool,
    boot_client_low_size: u64,
}

impl Drop for Tier3UatAliases {
    fn drop(&mut self) {
        if self.bufmgr_high {
            self.uat.unmap_kernel_fw_range(
                TIER3_BUFMGR_CTL_HIGH_VA - TTB1_BASE_39BIT,
                PAGE_SIZE as u64,
            );
        }
        let mut lower = [(0u64, 0u64); 2];
        let mut n = 0usize;
        if self.boot_client_low_size != 0 {
            lower[n] = (TIER3_BOOT_CLIENT_LOW_VA, self.boot_client_low_size);
            n += 1;
        }
        if self.bufmgr_low {
            lower[n] = (TIER3_BUFMGR_CTL_LOW_VA, PAGE_SIZE as u64);
            n += 1;
        }
        if n != 0 {
            self.uat.unmap_lower_fw_ranges(&lower[..n]);
        }
    }
}

struct Tier3BootTables {
    channels: KVec<FwObj>,
    uat_aliases: Tier3UatAliases,
    keepalive: KVec<FwObj>,
    status: FwObj,
    globals: FwObj,
    control: FwObj,
    root: FwObj,
    compute_state_va: u64,
    tiler_state_va: u64,
    frag_state_va: u64,
    has_pwr_controller: bool,
}

impl Tier3SubmitInner {
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn new_boxed(
        raw_dev: *mut bindings::device,
        compute_queues: [KBox<Tier3DmQueue>; COMP_QUEUES],
        ta_queues: [KBox<Tier3DmQueue>; TA_QUEUES],
        fs_queues: [KBox<Tier3DmQueue>; FS_QUEUES],
        pool: &Arc<FwPool>,
        layout: &'static Layout,
        preempt1: u64,
        auto_pm: v27_2_abi::AutoPmState,
    ) -> Result<(KBox<Self>, usize)> {
        let comp_pool = Tier3CompPool::new(pool, layout, preempt1)?;
        let comp_preempt_bytes = comp_pool.preempt_bytes;
        let render = Tier3RenderState::new(raw_dev, pool, layout)?;
        let slot = KBox::<Self>::new_uninit(GFP_KERNEL)?;
        Ok((
            slot.write(Self {
                compute_queues,
                ta_queues,
                fs_queues,
                comp_pool,
                render,
                comp_slot_stamp: [0; v27_2_abi::POOL_SLOTS],
                comp_slot_qi: [0; v27_2_abi::POOL_SLOTS],
                comp_slot_vm: [const { None }; v27_2_abi::POOL_SLOTS],
                comp_in_flight: 0,
                comp_tx_pending_mask: 0,
                render_db_pending: 0,
                last_comp_vm_uid: [0; COMP_QUEUES],
                g2_renders_since_g3_progress: 0,
                g3_retired_snapshot: [0; COMP_LOW_QUEUES],
                g3_head_since_ns: None,
                sequence: 1,
                auto_pm,
                comp_records_late_since: None,
            }),
            comp_preempt_bytes,
        ))
    }
}

struct Tier3FsHandles {
    comp_user_stamp_cpu: [usize; COMP_QUEUES],
    comp_real_user_stamp_cpu: [usize; COMP_QUEUES],
    comp_pos_cpu: [usize; COMP_QUEUES],
    ta_fw_stamp_cpu: [usize; TA_QUEUES],
    ta_real_user_stamp_cpu: [usize; TA_QUEUES],
    ta_pos_cpu: [usize; TA_QUEUES],
    fw_stamp_cpu: [usize; FS_QUEUES],
    real_user_stamp_cpu: [usize; FS_QUEUES],
    pos_cpu: [usize; FS_QUEUES],
    retired_q_stamp: [AtomicU64; FS_QUEUES],
    aborted_q_stamp: [AtomicU64; FS_QUEUES],
}

impl Tier3FsHandles {
    #[inline(never)]
    fn new_boxed(
        compute_queues: &[KBox<Tier3DmQueue>; COMP_QUEUES],
        ta_queues: &[KBox<Tier3DmQueue>; TA_QUEUES],
        fs_queues: &[KBox<Tier3DmQueue>; FS_QUEUES],
    ) -> Result<KBox<Self>> {
        let mut uninit = KBox::<Self>::new_uninit(GFP_KERNEL)?;
        // SAFETY: all fields of `Tier3FsHandles` are `usize` or `AtomicU64` arrays where
        // all-zero is a valid initialized bit pattern.
        let mut h = unsafe {
            core::ptr::write_bytes(uninit.as_mut_ptr(), 0, 1);
            uninit.assume_init()
        };
        for qi in 0..COMP_QUEUES {
            h.comp_user_stamp_cpu[qi] = compute_queues[qi].fw_stamp.cpu as usize;
            h.comp_real_user_stamp_cpu[qi] = compute_queues[qi].user_stamp.cpu as usize;
            h.comp_pos_cpu[qi] = compute_queues[qi].positions.cpu as usize;
        }
        for ti in 0..TA_QUEUES {
            h.ta_fw_stamp_cpu[ti] = ta_queues[ti].fw_stamp.cpu as usize;
            h.ta_real_user_stamp_cpu[ti] = ta_queues[ti].user_stamp.cpu as usize;
            h.ta_pos_cpu[ti] = ta_queues[ti].positions.cpu as usize;
        }
        for qi in 0..FS_QUEUES {
            h.fw_stamp_cpu[qi] = fs_queues[qi].fw_stamp.cpu as usize;
            h.real_user_stamp_cpu[qi] = fs_queues[qi].user_stamp.cpu as usize;
            h.pos_cpu[qi] = fs_queues[qi].positions.cpu as usize;
        }
        Ok(h)
    }
}

/// Complete live Tier 3 (G13/G14) firmware 27.2 runtime owned by `Firmware`.
#[pin_data]
pub(crate) struct Tier3Runtime {
    raw_dev: *mut bindings::device,
    spec: &'static ChipSpec,
    soc: &'static V27_2SocParams,
    hw_cfg: &'static HwConfigV27_2,
    layout: &'static Layout,
    topo: Topology,
    pool: Arc<FwPool>,
    uat: Arc<Uat>,
    sgx_base: *mut u8,
    sgx_size: u64,
    rtk: *mut bindings::apple_rtkit,
    channels: KVec<FwObj>,
    _uat_aliases: Tier3UatAliases,
    _keepalive: KVec<FwObj>,
    status: FwObj,
    globals: FwObj,
    control: FwObj,
    root: FwObj,
    compute_state_va: u64,
    tiler_state_va: u64,
    frag_state_va: u64,
    fs: KBox<Tier3FsHandles>,
    comp_slots: [Arc<StampSlot>; COMP_QUEUES],
    render_slot: Arc<StampSlot>,
    comp_preempt_bytes: usize,
    #[pin]
    cursor_gate: SpinLockIrq<KBox<Tier3CursorGate>>,
    #[pin]
    event_ring_lock: SpinLockIrq<()>,
    last_stall_comp: AtomicU64,
    last_stall_render: AtomicU64,
    last_channel_err_cons: AtomicU32,
    last_channel_err_ns: AtomicU64,
    has_pwr_controller: bool,
    idle_off_allowed: AtomicBool,
    pub(crate) healthy: AtomicBool,
    recovering: AtomicBool,
    recovery_gen: AtomicU32,
    render_recovery_epoch: AtomicU64,
    #[pin]
    submit: Mutex<KBox<Tier3SubmitInner>>,
    #[pin]
    event_lock: Mutex<()>,
    #[pin]
    devctl_lock: Mutex<()>,
}

// SAFETY: Mutable runtime state is protected by `submit` / `devctl_lock` mutexes and atomics.
unsafe impl Send for Tier3Runtime {}
// SAFETY: Shared access uses mutexes and atomics; DMA allocations live for device lifetime.
unsafe impl Sync for Tier3Runtime {}

fn map_uapi_render_flags(uapi_flags: u32) -> u32 {
    let mut out = 0u32;
    if (uapi_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_VERTEX_SCRATCH) != 0 {
        out |= v27_2_tiling::RENDER_FLAG_VERTEX_SCRATCH;
    }
    if (uapi_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES) != 0 {
        out |= v27_2_tiling::RENDER_FLAG_PROCESS_EMPTY_TILES;
    }
    if (uapi_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_NO_VERTEX_CLUSTERING) != 0 {
        out |= v27_2_tiling::RENDER_FLAG_NO_VERTEX_CLUSTERING;
    }
    if (uapi_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_DBIAS_IS_INT) != 0 {
        out |= v27_2_tiling::RENDER_FLAG_DBIAS_IS_INT;
    }
    out
}

fn gpu_family_for_chip(soc: &V27_2SocParams) -> GpuFamily {
    if soc.is_g13 {
        GpuFamily::G13
    } else if soc.layout.wide_core_mask {
        GpuFamily::G14X
    } else {
        GpuFamily::G14
    }
}

impl Tier3Runtime {
    fn initialized(&self) -> bool {
        shim::dsb_ld();
        rd32_vol(self.status.cpu, 0x14) == 1
    }

    fn commands_installed(&self) -> bool {
        shim::dsb_ld();
        rd32_vol(self.control.cpu, self.layout.install_request) == 0
    }

    fn idle_acknowledgement(&self) -> u32 {
        shim::dsb_ld();
        rd32_vol(self.control.cpu, self.layout.idle_acknowledgement)
    }

    fn devctl_indices(&self) -> [u32; 3] {
        let st = &self.channels[2 * V27_2_CHAN_DEVCTL];
        shim::dsb_ld();
        [
            rd32_vol(st.cpu, 0x00),
            rd32_vol(st.cpu, 0x10),
            rd32_vol(st.cpu, 0x20),
        ]
    }

    fn wait_cond<F: Fn() -> bool>(&self, timeout_ms: u64, crashed: &AtomicI32, cond: F) -> Result {
        let start = Instant::<Monotonic>::now();
        while !cond() {
            self.drain_telemetry_rings();
            if crashed.load(Ordering::Acquire) != 0 {
                return Err(EIO);
            }
            if start.elapsed() >= Delta::from_millis(timeout_ms as i64) {
                return Err(ETIMEDOUT);
            }
            fsleep(Delta::from_millis(1));
        }
        Ok(())
    }

    pub(crate) fn comp_slot(&self, qi: usize) -> Arc<StampSlot> {
        self.comp_slots[qi].clone()
    }

    pub(crate) fn render_slot(&self) -> Arc<StampSlot> {
        self.render_slot.clone()
    }

    pub(crate) fn compute_user_stamp_cpu(&self, qi: usize) -> usize {
        self.fs.comp_user_stamp_cpu[qi]
    }

    pub(crate) fn fs_fw_stamp_cpu(&self) -> usize {
        self.fs.fw_stamp_cpu[0]
    }

    /// Decodes a Tier 3 firmware stamp word (`stamp_seq << 8`) into its `StampSlot` sequence.
    pub(crate) const fn decode_tier3_stamp(raw: u32) -> u64 {
        (raw >> 8) as u64
    }

    /// Returns `(completed_stamps, any_epilogue_pending)` for all compute DM queues, gated on
    /// both `positions[0x00]` (`retired_cursor`) and `fw_stamp`. Hardirq-safe.
    ///
    /// Reads `positions[0x00]` and `fw_stamp` inside `cursor_gate.lock()` so concurrent
    /// hardirq and submit/workqueue callers can never feed an older `raw_pos` after a newer
    /// one already advanced `last_raw` (which would wrap `advance_raw()` by `+QUEUE_CAPACITY-1`).
    pub(crate) fn completed_compute_stamps(&self) -> ([u64; COMP_QUEUES], bool) {
        let mut gate = self.cursor_gate.lock();
        let mut stamps = gate.comp_retired_stamp;
        let mut any_ep = false;
        let mut fenced = false;
        for qi in 0..COMP_QUEUES {
            if gate.comp_len[qi] == 0 {
                continue;
            }
            if !fenced {
                shim::dsb_ld();
                fenced = true;
            }
            let raw_pos = rd32_vol(self.fs.comp_pos_cpu[qi] as *mut u8, 0);
            let fw =
                Self::decode_tier3_stamp(rd32_vol(self.fs.comp_user_stamp_cpu[qi] as *mut u8, 0));
            let (st, ep) = gate.completed_compute_q(qi, raw_pos, fw);
            stamps[qi] = st;
            any_ep |= ep;
        }
        (stamps, any_ep)
    }

    fn sync_boot_compute_cursor(&self) {
        let mut gate = self.cursor_gate.lock();
        shim::dsb_ld();
        let raw_pos = rd32_vol(self.fs.comp_pos_cpu[0] as *mut u8, 0);
        let fw = Self::decode_tier3_stamp(rd32_vol(self.fs.comp_user_stamp_cpu[0] as *mut u8, 0));
        let _ = gate.completed_compute_q(0, raw_pos, fw);
    }

    /// True when the last service pass left compute or render outstanding and that queue
    /// is still inside its progress window: the caller arms one delayed service pass.
    pub(crate) fn recheck_due(&self) -> bool {
        let (comp_out, render_out) = {
            let gate = self.cursor_gate.lock();
            (
                gate.compute_outstanding() || self.comp_slots.iter().any(|s| s.in_flight() != 0),
                gate.render_outstanding() || self.render_slot.in_flight() != 0,
            )
        };
        if !comp_out && !render_out {
            return false;
        }
        let healthy = self.healthy.load(Ordering::Acquire);
        let now = crate::fence::now_ns();
        let timeout_ns =
            u64::from(crate::module_parameters::hang_timeout_ms.value().max(1)) * 1_000_000;
        let comp_due = comp_out
            && self.comp_slots.iter().any(|slot| {
                tier3_recheck_due(
                    healthy,
                    slot.in_flight() != 0,
                    slot.progress_since(),
                    now,
                    timeout_ns,
                )
            });
        comp_due
            || tier3_recheck_due(
                healthy,
                render_out,
                self.render_slot.progress_since(),
                now,
                timeout_ns,
            )
    }

    /// Returns `(completed_stamp, epilogue_pending)` for render, gated on TA and per-slot 3D
    /// `positions[0x00]` (`retired_cursor`), `fw_stamp`, and `user_stamp`. Hardirq-safe.
    pub(crate) fn completed_render_stamp(&self) -> (u64, bool) {
        let mut gate = self.cursor_gate.lock();
        if gate.render_len == 0 {
            return (gate.render_retired_stamp, false);
        }
        shim::dsb_ld();
        let mut raw_ta = [0u32; TA_QUEUES];
        for ti in 0..TA_QUEUES {
            raw_ta[ti] = rd32_vol(self.fs.ta_pos_cpu[ti] as *mut u8, 0);
        }
        gate.completed_render_multi(
            raw_ta,
            |qi| {
                let raw_fs = rd32_vol(self.fs.pos_cpu[qi] as *mut u8, 0);
                let fw = Self::decode_tier3_stamp(rd32_vol(self.fs.fw_stamp_cpu[qi] as *mut u8, 0));
                let usr = Self::decode_tier3_stamp(rd32_vol(
                    self.fs.real_user_stamp_cpu[qi] as *mut u8,
                    0,
                ));
                (raw_fs, fw, usr)
            },
            |qi, q_stamp| {
                self.fs.retired_q_stamp[qi].store(q_stamp, Ordering::Release);
            },
        )
    }

    /// Drains pending `Notification` records from `V27_2_CHAN_EVENT` directly in hardirq
    /// using Dekker ordering (`wr(cons); dsb_sy(); rd(prod)`), stopping before any `Grow`,
    /// `Fault`, `Timeout`, or `ChannelError` record so `service_events()` handles it in
    /// sleepable workqueue context. Returns `(saw_notification, needs_work)`.
    pub(crate) fn drain_event_notifications_hardirq(&self) -> (bool, bool) {
        let _ring_guard = self.event_ring_lock.lock();
        let st = &self.channels[2 * V27_2_CHAN_EVENT];
        let ring = &self.channels[2 * V27_2_CHAN_EVENT + 1];
        shim::dsb_ld();
        let mut cons = rd32_vol(st.cpu, 0x00);
        let mut processed = 0u32;
        let mut saw_notif = false;
        let mut needs_work = false;
        loop {
            shim::dsb_ld();
            let prod = rd32_vol(st.cpu, 0x20);
            if cons == prod {
                break;
            }
            let batch_start = cons;
            while cons != prod && processed < V27_2_RING_RECORDS {
                let at = ((cons % V27_2_RING_RECORDS) as usize) * v27_2_root::V27_2_RX_BYTES;
                let rec = &slice_ref(ring)[at..at + v27_2_root::V27_2_RX_BYTES];
                match v27_2_sched::decode_event_record(rec) {
                    Some(DecodedEvent::Notification(_)) => {
                        saw_notif = true;
                    }
                    None => {}
                    Some(
                        DecodedEvent::Grow(_)
                        | DecodedEvent::Fault
                        | DecodedEvent::Timeout { .. }
                        | DecodedEvent::ChannelError { .. },
                    ) => {
                        needs_work = true;
                        break;
                    }
                }
                cons = (cons + 1) % V27_2_RING_RECORDS;
                processed += 1;
            }
            if cons != batch_start {
                wr32_vol(st.cpu, 0x00, cons);
                shim::dsb_sy();
            }
            if needs_work || processed >= V27_2_RING_RECORDS {
                if processed >= V27_2_RING_RECORDS {
                    shim::dsb_ld();
                    if rd32_vol(st.cpu, 0x20) != cons {
                        needs_work = true;
                    }
                }
                break;
            }
        }
        shim::dsb_ld();
        if rd32_vol(self.control.cpu, self.layout.recovery_phase) == 1 {
            needs_work = true;
        }
        (saw_notif, needs_work)
    }

    pub(crate) fn recovery_phase_open(&self) -> bool {
        shim::dsb_ld();
        rd32_vol(self.control.cpu, self.layout.recovery_phase) == 1
    }

    /// Logs a one-shot diagnostic snapshot when the hang-detection watchdog sees no
    /// Tier 3 stamp progress past `hang_timeout_ms`. Strictly diagnostic: never retires fences.
    pub(crate) fn log_stall_diagnostics(&self, dev: &kernel::device::Device, timeout_ms: u32) {
        let comp_ret: u64 = self.comp_slots.iter().map(|s| s.retired_lockless()).sum();
        let render_ret = self.render_slot.retired_lockless();
        let prev_c = self.last_stall_comp.swap(comp_ret, Ordering::AcqRel);
        let prev_r = self.last_stall_render.swap(render_ret, Ordering::AcqRel);
        if prev_c == comp_ret && prev_r == render_ret {
            return;
        }
        let snap = self.cursor_gate.lock().snapshot();
        shim::dsb_ld();
        let c_fw = rd32_vol(self.fs.comp_user_stamp_cpu[0] as *mut u8, 0);
        let c_usr = rd32_vol(self.fs.comp_real_user_stamp_cpu[0] as *mut u8, 0);
        let ta_qi = snap.ta_head_qi;
        let ta_fw = rd32_vol(self.fs.ta_fw_stamp_cpu[ta_qi] as *mut u8, 0);
        let ta_usr = rd32_vol(self.fs.ta_real_user_stamp_cpu[ta_qi] as *mut u8, 0);
        let fs_qi = snap.fs_head_qi;
        let fs_fw = rd32_vol(self.fs.fw_stamp_cpu[fs_qi] as *mut u8, 0);
        let fs_usr = rd32_vol(self.fs.real_user_stamp_cpu[fs_qi] as *mut u8, 0);
        let c_pos = (
            rd32_vol(self.fs.comp_pos_cpu[0] as *mut u8, 0x00),
            rd32_vol(self.fs.comp_pos_cpu[0] as *mut u8, 0x30),
            rd32_vol(self.fs.comp_pos_cpu[0] as *mut u8, 0x40),
        );
        let ta_pos = (
            rd32_vol(self.fs.ta_pos_cpu[ta_qi] as *mut u8, 0x00),
            rd32_vol(self.fs.ta_pos_cpu[ta_qi] as *mut u8, 0x30),
            rd32_vol(self.fs.ta_pos_cpu[ta_qi] as *mut u8, 0x40),
        );
        let fs_pos = (
            rd32_vol(self.fs.pos_cpu[fs_qi] as *mut u8, 0x00),
            rd32_vol(self.fs.pos_cpu[fs_qi] as *mut u8, 0x30),
            rd32_vol(self.fs.pos_cpu[fs_qi] as *mut u8, 0x40),
        );
        let ev_st = &self.channels[2 * V27_2_CHAN_EVENT];
        let st_st = &self.channels[2 * V27_2_CHAN_STATS];
        let tr_st = &self.channels[2 * V27_2_CHAN_TRACE];
        let ev_cp = (rd32_vol(ev_st.cpu, 0x00), rd32_vol(ev_st.cpu, 0x20));
        let st_cp = (rd32_vol(st_st.cpu, 0x00), rd32_vol(st_st.cpu, 0x20));
        let tr_cp = (rd32_vol(tr_st.cpu, 0x00), rd32_vol(tr_st.cpu, 0x20));
        let phase = rd32_vol(self.control.cpu, self.layout.recovery_phase);
        let comp_in_flight: usize = self.comp_slots.iter().map(|s| s.in_flight()).sum();
        dev_warn!(
            dev,
            "Tier 3 stall >{}ms: in_flight=c:{},r:{} comp(fw={:#x},usr={:#x},pos={:?},gate={}/{}/len={}/ret={}) ta(fw={:#x},usr={:#x},pos={:?},gate={}/{}) fs(fw={:#x},usr={:#x},pos={:?},gate={}/{}/len={}/ret={}) rings(ev={:?},st={:?},tr={:?}) phase={} fender={:#x?}\n",
            timeout_ms,
            comp_in_flight,
            self.render_slot.in_flight(),
            c_fw,
            c_usr,
            c_pos,
            snap.comp_last_raw,
            snap.comp_retired_total,
            snap.comp_len,
            snap.comp_retired_stamp,
            ta_fw,
            ta_usr,
            ta_pos,
            snap.ta_last_raw,
            snap.ta_retired_total,
            fs_fw,
            fs_usr,
            fs_pos,
            snap.fs_last_raw,
            snap.fs_retired_total,
            snap.render_len,
            snap.render_retired_stamp,
            ev_cp,
            st_cp,
            tr_cp,
            phase,
            self.fender_word(),
        );
    }

    /// Retire any completed compute or render stamps whose DM `retired_cursor` and `fw_stamp`
    /// have both advanced. Must run before `reap_retired_locked` so `StampSlot` reads hardware
    /// timestamp buffers before any command/pass slot is reused.
    pub(crate) fn retire_slots_if_ready(&self) -> bool {
        let gpu_ts = shim::timer_counter();
        let mut any = false;
        if self.comp_slots.iter().any(|s| s.in_flight() != 0) {
            let (hw, _) = self.completed_compute_stamps();
            for qi in 0..COMP_QUEUES {
                if self.comp_slots[qi].in_flight() != 0
                    && self.comp_slots[qi].retire_hardirq(hw[qi], gpu_ts) != 0
                {
                    any = true;
                }
            }
        }
        if self.render_slot.in_flight() != 0 {
            let (hw, _) = self.completed_render_stamp();
            if self.render_slot.retire_hardirq(hw, gpu_ts) != 0 {
                any = true;
            }
        }
        any
    }

    /// Advances a retired `(tracking, cursor)` pair once firmware records `+0x0c != 0`.
    ///
    /// Never treats `seq == 0` as acknowledged: firmware writes `+0x0c` in post-processing after
    /// advancing the stamp, so returning true while `+0x0c == 0` would leave the cursor behind
    /// and keep the slot linked in firmware's tracking list. Firmware clears `tracking[0x94]`
    /// asynchronously on a subsequent pass once `cursor == seq`, so callers check `+0x94 == 0`
    /// on the published buffer before flipping and reusing the spare buffer.
    pub(crate) fn try_reap_tracking_pair(tracking_cpu: *mut u8, cursor_cpu: *mut u8) -> bool {
        shim::dsb_ld();
        let seq = rd32_vol(tracking_cpu, 0x0c);
        if seq == 0 {
            return false;
        }
        let cur = rd32_vol(cursor_cpu, 0x00);
        if cur != seq {
            wr32_vol(cursor_cpu, 0x00, seq);
            shim::dsb_sy();
        }
        true
    }

    /// Waits (uninterruptibly, bounded) until every compute and render flight belonging to
    /// `vm_uid` has completed firmware retirement (`retired_cursor == head` when `vm_uid` was
    /// the last VM on that queue) and been reaped, so `Vm::note_queue_detached` never clears
    /// `TTBAT[asid]` while firmware or `gPM` is still finishing post-render teardown.
    /// A zero `limit` only looks once: the VM may have a new queue that waits for its turn.
    pub(crate) fn drain_vm(
        &self,
        vm_uid: u64,
        limit: Delta,
        mut retire: impl FnMut([u64; COMP_QUEUES], u64) -> u32,
    ) -> bool {
        let start = Instant::<Monotonic>::now();
        loop {
            let (cs, _) = self.completed_compute_stamps();
            let (rs, _) = self.completed_render_stamp();
            let _ = retire(cs, rs);
            let done = {
                let mut s = self.submit.lock();
                if limit > Delta::ZERO {
                    s.render.handover.remove(vm_uid);
                }
                self.reap_retired_locked(&mut s);
                let comp_slot_busy = s
                    .comp_slot_vm
                    .iter()
                    .any(|v| v.as_ref().is_some_and(|vm| vm.uid() == vm_uid));
                let comp_busy = comp_slot_busy
                    || (0..COMP_QUEUES).any(|qi| {
                        s.last_comp_vm_uid[qi] == vm_uid
                            && s.compute_queues[qi].retired_cursor() != s.compute_queues[qi].head
                    });
                let rend_slot_busy = s.render.slot_state.iter().any(|st| {
                    matches!(st, RenderSlotState::InFlight { _vm, .. } if _vm.uid() == vm_uid)
                });
                let rend_drained = s.ta_queues.iter().all(|q| q.retired_cursor() == q.head)
                    && s.fs_queues.iter().all(|q| q.retired_cursor() == q.head);
                let rend_busy =
                    tier3_vm_busy(rend_slot_busy, s.render.last_vm_uid, vm_uid, rend_drained);
                !comp_busy && !rend_busy
            };
            if done {
                self.drain_retired_ts();
                return true;
            }
            if !self.healthy.load(Ordering::Acquire) || start.elapsed() >= limit {
                return false;
            }
            fsleep(Delta::from_micros(200));
        }
    }

    /// Reaps every retired compute/render flight whose stamp has been retired by `StampSlot`,
    /// and reclaims unacked tracking slots once firmware unlinks them (`tracking[0x94] == 0`).
    fn reap_retired_locked(&self, s: &mut Tier3SubmitInner) {
        let mut comp_retired = [0u64; COMP_QUEUES];
        for qi in 0..COMP_QUEUES {
            comp_retired[qi] = self.comp_slots[qi].retired_lockless();
        }
        let mut busy = s.comp_pool.state.busy_mask();
        while busy != 0 {
            let slot = busy.trailing_zeros() as usize;
            busy &= busy - 1;
            let stamp = s.comp_slot_stamp[slot];
            let qi = s.comp_slot_qi[slot] as usize;
            if stamp == 0 || comp_retired[qi] < stamp {
                continue;
            }
            s.comp_slot_vm[slot] = None;
            s.comp_in_flight = s.comp_in_flight.saturating_sub(1);
            let acked = s.comp_pool.state.published_offsets(slot).is_some_and(|off| {
                // SAFETY: `off.tracking` and `off.cursor` lie within `tracking` / `cursors`.
                let trk_cpu = unsafe { s.comp_pool.tracking.cpu.add(off.tracking) };
                // SAFETY: as above.
                let cur_cpu = unsafe { s.comp_pool.cursors.cpu.add(off.cursor) };
                Self::try_reap_tracking_pair(trk_cpu, cur_cpu)
            });
            if acked {
                s.comp_slot_stamp[slot] = 0;
            }
            s.comp_pool.state.retire(slot, !acked);
        }

        let mut pending = s.comp_pool.state.unacked_mask();
        while pending != 0 {
            let slot = pending.trailing_zeros() as usize;
            pending &= pending - 1;
            let pending_stamp = s.comp_slot_stamp[slot];
            let qi = s.comp_slot_qi[slot] as usize;
            if pending_stamp != 0 && comp_retired[qi] < pending_stamp {
                continue;
            }
            let Some(off) = s.comp_pool.state.published_offsets(slot) else {
                continue;
            };
            // SAFETY: `off.tracking` and `off.cursor` lie within `tracking` / `cursors` allocations.
            let trk_cpu = unsafe { s.comp_pool.tracking.cpu.add(off.tracking) };
            // SAFETY: as above.
            let cur_cpu = unsafe { s.comp_pool.cursors.cpu.add(off.cursor) };
            if Self::try_reap_tracking_pair(trk_cpu, cur_cpu) {
                s.comp_slot_stamp[slot] = 0;
                s.comp_pool.state.ack(slot);
            }
        }

        let render_retired = self.render_slot.retired_lockless();
        for bidx in 0..RENDER_PASS_SLOTS {
            let retired = matches!(
                &s.render.slot_state[bidx],
                RenderSlotState::InFlight { fs_stamp, .. } if render_retired >= *fs_stamp
            );
            if !retired {
                continue;
            }
            s.render.slot_state[bidx] = RenderSlotState::Free;
            s.render.active_scenes = s.render.active_scenes.saturating_sub(1);
            if s.render.active_scenes == 0 {
                s.render.last_fs = None;
                s.render.active_render_vm = None;
                if let Some(tok) = s.render.pb_token {
                    s.render.pb_slots.release(tok);
                }
            }
        }

        for cidx in 0..RENDER_CMD_SLOTS {
            let reap = match s.render.cmd_state[cidx] {
                RenderCmdSlotState::InFlight { fs_stamp } => render_retired >= fs_stamp,
                RenderCmdSlotState::Unacked => true,
                RenderCmdSlotState::Free => false,
            };
            if !reap {
                continue;
            }
            let side = s.render.cmd_pub_side[cidx];
            let Some(off) = render_cmd_offsets(cidx, side) else {
                continue;
            };
            // SAFETY: `off` lies within `cmd_pool.tracking` / `cmd_pool.cursors`.
            let ta_acked = unsafe {
                Self::try_reap_tracking_pair(
                    s.render.cmd_pool.tracking.cpu.add(off.ta_tracking),
                    s.render.cmd_pool.cursors.cpu.add(off.ta_cursor),
                )
            };
            // SAFETY: as above.
            let fs_acked = unsafe {
                Self::try_reap_tracking_pair(
                    s.render.cmd_pool.tracking.cpu.add(off.fs_tracking),
                    s.render.cmd_pool.cursors.cpu.add(off.fs_cursor),
                )
            };
            s.render.cmd_state[cidx] = if ta_acked && fs_acked {
                RenderCmdSlotState::Free
            } else {
                RenderCmdSlotState::Unacked
            };
        }
    }

    /// Non-blocking check for whether `vm_uid` has zero in-flight Tier 3 compute
    /// or render work (including unread firmware DM retired cursors). Safe to call
    /// from OS shrinker and reclaim paths: returns `false` if `submit` is contended
    /// or the runtime is unhealthy.
    pub(crate) fn vm_idle_trylock(&self, vm_uid: u64) -> bool {
        if !self.healthy.load(Ordering::Acquire) {
            return false;
        }
        let Some(s) = self.submit.try_lock() else {
            return false;
        };
        let mut comp_retired = [0u64; COMP_QUEUES];
        for qi in 0..COMP_QUEUES {
            comp_retired[qi] = self.comp_slots[qi].retired_lockless();
        }
        let comp_slot_busy = s.comp_slot_vm.iter().enumerate().any(|(slot, v)| {
            let stamp = s.comp_slot_stamp[slot];
            let qi = s.comp_slot_qi[slot] as usize;
            v.as_ref().is_some_and(|vm| vm.uid() == vm_uid)
                && (stamp == 0 || comp_retired[qi] < stamp)
        });
        if comp_slot_busy
            || (0..COMP_QUEUES).any(|qi| {
                s.last_comp_vm_uid[qi] == vm_uid
                    && s.compute_queues[qi].retired_cursor() != s.compute_queues[qi].head
            })
        {
            return false;
        }
        let render_retired = self.render_slot.retired_lockless();
        let any_rend_in_flight = s.render.slot_state.iter().any(|st| {
            matches!(st, RenderSlotState::InFlight { fs_stamp, .. } if render_retired < *fs_stamp)
        });
        let rend_slot_busy = s.render.slot_state.iter().any(|st| {
            matches!(
                st,
                RenderSlotState::InFlight { _vm, fs_stamp, .. }
                    if _vm.uid() == vm_uid && render_retired < *fs_stamp
            )
        }) || (any_rend_in_flight
            && s.render
                .active_render_vm
                .as_ref()
                .is_some_and(|vm| vm.uid() == vm_uid));
        let rend_drained = s.ta_queues.iter().all(|q| q.retired_cursor() == q.head)
            && s.fs_queues.iter().all(|q| q.retired_cursor() == q.head);
        !tier3_vm_busy(rend_slot_busy, s.render.last_vm_uid, vm_uid, rend_drained)
    }

    pub(crate) fn drain_retired_ts(&self) {
        for slot in self.comp_slots.iter() {
            slot.drain_retired_timestamps();
        }
        self.render_slot.drain_retired_timestamps();
    }

    /// [`StampSlot::take_retired_timestamps`] for every ring.
    pub(crate) fn take_retired_ts(&self, into: &mut fence::TsDropList) {
        for slot in self.comp_slots.iter() {
            slot.take_retired_timestamps(into);
        }
        self.render_slot.take_retired_timestamps(into);
    }

    pub(crate) fn is_recovering(&self) -> bool {
        self.recovering.load(Ordering::Acquire)
    }

    fn flush_pending_comp_tx_locked(&self, s: &mut Tier3SubmitInner, mask: u16) -> Result<u16> {
        let mut ring_mask = 0u16;
        for qi in 0..COMP_QUEUES {
            let group = COMP_GROUP_OF[qi];
            let db_bit = tier3_db_bit(group, 2);
            let qbit = 1u16 << qi;
            if (mask & db_bit) != 0 && (s.comp_tx_pending_mask & qbit) != 0 {
                let first = !s.compute_queues[qi].announced;
                self.publish_tx_submission(
                    v27_2_tx_ring(group, 2),
                    2,
                    s.compute_queues[qi].queue.gpu_va,
                    s.compute_queues[qi].head as u16,
                    s.compute_queues[qi].event_slot as u8,
                    first,
                )?;
                s.compute_queues[qi].announced = true;
                s.comp_tx_pending_mask &= !qbit;
                ring_mask |= db_bit;
            }
        }
        Ok(ring_mask)
    }

    fn kick_undrained_queues_for_recovery(&self) {
        let kick_mask = {
            let mut s = self.submit.lock();
            let _ = self.flush_pending_comp_tx_locked(&mut s, u16::MAX);
            s.render_db_pending = 0;
            let mut mask = 0u16;
            for qi in 0..COMP_QUEUES {
                if s.compute_queues[qi].announced
                    && s.compute_queues[qi].retired_cursor() != s.compute_queues[qi].head
                {
                    mask |= tier3_db_bit(COMP_GROUP_OF[qi], 2);
                }
            }
            for qi in 0..FS_QUEUES {
                if s.fs_queues[qi].announced
                    && s.fs_queues[qi].retired_cursor() != s.fs_queues[qi].head
                {
                    mask |= tier3_db_bit(FS_GROUP_OF[qi], 1);
                }
            }
            for ti in 0..TA_QUEUES {
                if s.ta_queues[ti].announced
                    && s.ta_queues[ti].retired_cursor() != s.ta_queues[ti].head
                {
                    mask |= tier3_db_bit(TA_GROUP_OF[ti], 0);
                }
            }
            mask
        };
        for dm in [2usize, 1, 0] {
            for g in TIER3_PRIO_GROUPS {
                if (kick_mask & tier3_db_bit(g, dm)) != 0 {
                    let _ = self.send_doorbell(v27_2_tx_doorbell(g, dm));
                }
            }
        }
    }

    fn abort_in_flight(&self, err: Error) {
        {
            let mut s = self.submit.lock();
            self.retire_slots_if_ready();
            // Invalidate pre-recovery FwSource generations before aborting slots so
            // concurrent submitters cannot adopt a soon-to-be-aborted stamp.
            self.recovery_gen.fetch_add(1, Ordering::AcqRel);
            for slot in self.comp_slots.iter() {
                slot.abort_all(err);
            }
            self.render_slot.abort_all(err);
            let mut busy = s.comp_pool.state.busy_mask();
            while busy != 0 {
                let slot = busy.trailing_zeros() as usize;
                busy &= busy - 1;
                s.comp_slot_vm[slot] = None;
                s.comp_slot_stamp[slot] = 0;
                s.comp_pool.state.retire(slot, true);
            }
            s.comp_in_flight = 0;
            s.comp_tx_pending_mask = 0;
            s.render_db_pending = 0;
            s.g2_renders_since_g3_progress = 0;
            s.g3_head_since_ns = None;
            s.comp_records_late_since = None;
            s.render.records_late_since = None;
            s.render.handover.clear();
            for bidx in 0..RENDER_PASS_SLOTS {
                if matches!(s.render.slot_state[bidx], RenderSlotState::InFlight { .. }) {
                    s.render.slot_state[bidx] = RenderSlotState::Free;
                }
            }
            for cidx in 0..RENDER_CMD_SLOTS {
                if matches!(s.render.cmd_state[cidx], RenderCmdSlotState::InFlight { .. }) {
                    s.render.cmd_state[cidx] = RenderCmdSlotState::Unacked;
                }
            }
            if s.render.active_scenes != 0 {
                s.render.active_scenes = 0;
                s.render.last_fs = None;
                s.render.active_render_vm = None;
                if let Some(tok) = s.render.pb_token {
                    s.render.pb_slots.release(tok);
                }
            }
            s.render.pb_initialized = false;
            let mut gate = self.cursor_gate.lock();
            shim::dsb_ld();
            let mut raw_comp = [0u32; COMP_QUEUES];
            let mut comp_ret = [0u64; COMP_QUEUES];
            for qi in 0..COMP_QUEUES {
                raw_comp[qi] = rd32_vol(self.fs.comp_pos_cpu[qi] as *mut u8, 0);
                comp_ret[qi] = self.comp_slots[qi].retired_lockless();
            }
            let (g3_start, _) = tier3_comp_group_range(TIER3_PRIO_LOW);
            for i in 0..COMP_LOW_QUEUES {
                s.g3_retired_snapshot[i] = comp_ret[g3_start + i];
            }
            let mut raw_ta = [0u32; TA_QUEUES];
            for ti in 0..TA_QUEUES {
                raw_ta[ti] = rd32_vol(self.fs.ta_pos_cpu[ti] as *mut u8, 0);
            }
            let mut raw_fs = [0u32; FS_QUEUES];
            for qi in 0..FS_QUEUES {
                raw_fs[qi] = rd32_vol(self.fs.pos_cpu[qi] as *mut u8, 0);
            }
            gate.reset_after_abort_multi(
                raw_comp,
                raw_ta,
                raw_fs,
                comp_ret,
                self.render_slot.retired_lockless(),
            );
            for qi in 0..FS_QUEUES {
                let seq = s.fs_queues[qi].stamp_seq;
                self.fs.aborted_q_stamp[qi].fetch_max(seq, Ordering::Release);
            }
            drop(gate);
            self.render_recovery_epoch.fetch_add(1, Ordering::AcqRel);
            self.recovery_gen.fetch_add(1, Ordering::AcqRel);
            self.recovering.store(false, Ordering::Release);
        }
        self.drain_retired_ts();
    }

    /// Ring any coalesced Tier 3 doorbells (always FS before TA when both are set).
    pub(crate) fn ring_doorbells(&self, mask: u16) -> Result {
        if mask == 0 {
            return Ok(());
        }
        let mut s = self.submit.lock();
        match tier3_submit_gate(
            self.healthy.load(Ordering::Acquire),
            self.recovering.load(Ordering::Acquire),
        ) {
            Tier3SubmitGate::Unhealthy => return Err(ENODEV),
            Tier3SubmitGate::Retry => return Ok(()),
            Tier3SubmitGate::Allow => {}
        }
        let comp_ring = self.flush_pending_comp_tx_locked(&mut s, mask)?;
        for g in TIER3_PRIO_GROUPS {
            let db_bit = tier3_db_bit(g, 2);
            if (comp_ring & db_bit) != 0 {
                self.send_doorbell(v27_2_tx_doorbell(g, 2))?;
            }
        }
        for dm in [1usize, 0] {
            for g in TIER3_PRIO_GROUPS {
                let db_bit = tier3_db_bit(g, dm);
                if (mask & db_bit) != 0 && (s.render_db_pending & db_bit) != 0 {
                    self.send_doorbell(v27_2_tx_doorbell(g, dm))?;
                    s.render_db_pending &= !db_bit;
                }
            }
        }
        Ok(())
    }

    fn fender_word(&self) -> Option<u32> {
        let off = self.layout.fender_state;
        if self.sgx_base.is_null() || self.sgx_size < (off + 4) as u64 {
            return None;
        }
        // SAFETY: `off + 4 <= sgx_size` checked above.
        Some(u32::from_le(unsafe {
            core::ptr::read_volatile(self.sgx_base.add(off).cast::<u32>())
        }))
    }

    fn gpu_powered(&self) -> bool {
        self.fender_word()
            .is_some_and(|v| (v & 0x10) == 0 && (v & 0xf) != 0)
    }

    fn gpu_powered_off(&self) -> bool {
        self.fender_word().is_some_and(|v| (v & 0x1f) == 0)
    }

    fn send_doorbell(&self, msg: u64) -> Result {
        // SAFETY: `self.rtk` is a live RTKit handle owned by `Firmware`.
        to_result(unsafe {
            bindings::apple_rtkit_send_message(
                self.rtk,
                regs::EP_DOORBELL,
                msg,
                core::ptr::null_mut(),
                false,
            )
        })
    }

    fn devctl_ring_has_space(&self) -> bool {
        let _g = self.devctl_lock.lock();
        let st = &self.channels[2 * V27_2_CHAN_DEVCTL];
        shim::dsb_ld();
        let prod = rd32_vol(st.cpu, 0x20);
        let cons0 = rd32_vol(st.cpu, 0x00);
        let cons1 = rd32_vol(st.cpu, 0x10);
        if prod >= V27_2_RING_RECORDS || cons0 >= V27_2_RING_RECORDS || cons1 >= V27_2_RING_RECORDS
        {
            return false;
        }
        let next = (prod + 1) % V27_2_RING_RECORDS;
        next != cons0 && next != cons1
    }

    fn send_devctl_record(&self, words: &[u32; 16]) -> Result<u32> {
        let _g = self.devctl_lock.lock();
        let st = &self.channels[2 * V27_2_CHAN_DEVCTL];
        let ring = &self.channels[2 * V27_2_CHAN_DEVCTL + 1];
        shim::dsb_ld();
        let prod = rd32_vol(st.cpu, 0x20);
        let cons0 = rd32_vol(st.cpu, 0x00);
        let cons1 = rd32_vol(st.cpu, 0x10);
        if prod >= V27_2_RING_RECORDS || cons0 >= V27_2_RING_RECORDS || cons1 >= V27_2_RING_RECORDS
        {
            return Err(EIO);
        }
        let next = (prod + 1) % V27_2_RING_RECORDS;
        if next == cons0 || next == cons1 {
            return Err(EBUSY);
        }
        let at = (prod as usize) * V27_2_DEVCTL_BYTES;
        for (i, &w) in words.iter().enumerate() {
            wr32_vol(ring.cpu, at + i * 4, w);
        }
        shim::dsb_sy();
        wr32_vol(st.cpu, 0x20, next);
        shim::dsb_sy();
        self.send_doorbell(V27_2_DEVCTL_KICK)?;
        Ok(next)
    }

    fn set_idle_policy(&self, allow_off: bool, crashed: &AtomicI32) -> Result {
        let (target, generation) = {
            let _g = self.devctl_lock.lock();
            if !self.initialized() {
                return Err(EAGAIN);
            }
            let idx = self.devctl_indices();
            if idx[0] != idx[2] || idx[1] != idx[2] || idx[2] >= V27_2_RING_RECORDS {
                return Err(EBUSY);
            }
            let cursor = idx[2];
            let host = rd32_vol(self.globals.cpu, self.layout.idle_generation);
            let fw = self.idle_acknowledgement();
            let generation = host.max(fw).checked_add(1).ok_or(EOVERFLOW)?;

            let ring = &self.channels[2 * V27_2_CHAN_DEVCTL + 1];
            let at = (cursor as usize) * V27_2_DEVCTL_BYTES;
            for i in 0..16 {
                let w = match i {
                    0 => 0x0au32,
                    1 => u32::from(allow_off),
                    _ => 0,
                };
                wr32_vol(ring.cpu, at + i * 4, w);
            }
            wr32_vol(self.globals.cpu, self.layout.idle_generation, generation);
            shim::dsb_sy();
            let next = (cursor + 1) % V27_2_RING_RECORDS;
            wr32_vol(self.channels[2 * V27_2_CHAN_DEVCTL].cpu, 0x20, next);
            shim::dsb_sy();
            self.send_doorbell(V27_2_DEVCTL_KICK)?;
            (next, generation)
        };
        self.wait_cond(3000, crashed, || {
            self.devctl_indices() == [target; 3] && self.idle_acknowledgement() == generation
        })
    }

    fn sgx_read64(&self, off: usize) -> Option<u64> {
        if self.sgx_base.is_null() || self.sgx_size < (off + 8) as u64 {
            return None;
        }
        // SAFETY: `off + 8 <= sgx_size` checked above.
        Some(u64::from_le(unsafe {
            core::ptr::read_volatile(self.sgx_base.add(off).cast::<u64>())
        }))
    }

    fn read_fault_regs(&self) -> (Option<u64>, Option<u64>) {
        if !self.gpu_powered() {
            return (None, None);
        }
        if self.layout.wide_core_mask {
            (
                self.sgx_read64(SGX_FAULT_INFO_G14X),
                self.sgx_read64(SGX_FAULT_ADDR_G14X),
            )
        } else {
            (self.sgx_read64(SGX_FAULT_INFO_G13_G14G), None)
        }
    }

    fn tx_ring_free(&self, ring_idx: usize) -> usize {
        let st = &self.channels[2 * ring_idx];
        shim::dsb_ld();
        let prod = rd32_vol(st.cpu, 0x20);
        let cons = rd32_vol(st.cpu, 0x00);
        if prod >= V27_2_RING_RECORDS || cons >= V27_2_RING_RECORDS {
            return 0;
        }
        let used = (prod + V27_2_RING_RECORDS - cons) % V27_2_RING_RECORDS;
        (V27_2_RING_RECORDS - 1 - used) as usize
    }

    fn tx_ring_has_space(&self, ring_idx: usize) -> bool {
        self.tx_ring_free(ring_idx) > 0
    }

    fn publish_tx_submission(
        &self,
        ring_idx: usize,
        dm: u32,
        queue_va: u64,
        pos: u16,
        event_slot: u8,
        first: bool,
    ) -> Result {
        let st = &self.channels[2 * ring_idx];
        let ring = &self.channels[2 * ring_idx + 1];
        shim::dsb_ld();
        let prod = rd32_vol(st.cpu, 0x20);
        let cons = rd32_vol(st.cpu, 0x00);
        let next = (prod + 1) % V27_2_RING_RECORDS;
        if prod >= V27_2_RING_RECORDS || next == cons {
            return Err(EBUSY);
        }
        let entry =
            v27_2_root::encode_v27_2_submission_entry(dm, queue_va, pos, event_slot, first)?;
        let at = (prod as usize) * V27_2_SUBMISSION_BYTES;
        slice_mut(ring)[at..at + entry.len()].copy_from_slice(&entry);
        shim::dsb_sy();
        wr32_vol(st.cpu, 0x20, next);
        shim::dsb_sy();
        Ok(())
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn init_boot_tables(
        raw_dev: *mut bindings::device,
        soc: &'static V27_2SocParams,
        hw_cfg: &'static HwConfigV27_2,
        layout: &'static Layout,
        topo: &Topology,
        uat: &Arc<Uat>,
        pool: &Arc<FwPool>,
        sgx: &IoRegion,
    ) -> Result<KBox<Tier3BootTables>> {
        let dt = V27_2DtConfig::load(raw_dev, soc)?;
        let pwr = dt.as_power_params();
        let has_pwr_controller = dt.pwr_controller_from_dt;
        let preempt1 = soc.compute_preempt1;

        // Out of line: this function is close to the 2 KiB stack frame limit.
        #[inline(never)]
        fn alloc_channels(
            pool: &Arc<FwPool>,
            vas: &mut [u64; V27_2_CHANNEL_COUNT],
        ) -> Result<KVec<FwObj>> {
            let mut channels = KVec::new();
            for (i, slot) in vas.iter_mut().enumerate() {
                let sz = v27_2_root::v27_2_channel_alloc_size(i).ok_or(EINVAL)?;
                let obj = pool.alloc_raw_wc(sz.max(PAGE_SIZE), PTE_FW_SHARED_RW, true)?;
                *slot = obj.gpu_va;
                channels.push(obj, GFP_KERNEL)?;
            }
            Ok(channels)
        }

        let mut chan_vas = [0u64; V27_2_CHANNEL_COUNT];
        let channels = alloc_channels(pool, &mut chan_vas)?;

        let mut keepalive = KVec::with_capacity(20, GFP_KERNEL)?;
        let mut uat_aliases = Tier3UatAliases {
            uat: uat.clone(),
            bufmgr_low: false,
            bufmgr_high: false,
            boot_client_low_size: 0,
        };
        #[inline(never)]
        fn alloc_ka(
            pool: &Arc<FwPool>,
            keepalive: &mut KVec<FwObj>,
            size: usize,
            pte: u64,
        ) -> Result<(u64, usize)> {
            let obj = pool.alloc_raw_wc(size, pte, true)?;
            let va = obj.gpu_va;
            let idx = keepalive.len();
            keepalive.push(obj, GFP_KERNEL)?;
            Ok((va, idx))
        }

        let priv_pte = tier3_fw_pte(Tier3FwPteKind::Private);
        let shared_pte = tier3_fw_pte(Tier3FwPteKind::Shared);
        let (hardware_va, hw_idx) =
            alloc_ka(pool, &mut keepalive, layout.hardware_bytes, priv_pte)?;
        let board = V27_2BoardInput {
            soc,
            hw_cfg,
            sgx_base_pa: sgx.phys,
            sgx_size: sgx.size,
            uat_ttb_base: uat.ttbat_phys(),
            gpu_rev_id: topo.gpu_rev_id,
            num_clusters: topo.num_clusters_total,
            num_frags: topo.num_cores_per_cluster,
            total_active_cores: topo.num_cores_total,
            core_mask_wide: topo.core_mask_wide,
            id_unk18: topo.id_unk18_raw,
            id_clusters: topo.id_clusters_raw,
            copy_bytes: dt.copy_bytes,
            has_sram_table: dt.has_sram_table,
            pwr: &pwr,
        };
        v27_2_root::populate_v27_2_hwdata(&board, Some(uat), slice_mut(&keepalive[hw_idx]))?;

        let (extra_va, _) = alloc_ka(pool, &mut keepalive, PAGE_SIZE, shared_pte)?;
        let temp_gen_va = extra_va + 0x80;

        let mut record_vas = [0u64; 5];
        for (i, &(_, sz)) in layout.records.iter().enumerate() {
            let (va, _) = alloc_ka(pool, &mut keepalive, sz.max(PAGE_SIZE), priv_pte)?;
            record_vas[i] = va;
        }
        let tiler_state_va = record_vas[1];
        let frag_state_va = record_vas[2];
        let compute_state_va = record_vas[3];

        let (controller_va, ctrl_idx) =
            alloc_ka(pool, &mut keepalive, layout.controller_bytes, priv_pte)?;
        v27_2_root::populate_v27_2_controller(
            &board,
            temp_gen_va,
            slice_mut(&keepalive[ctrl_idx]),
        )?;

        let (ids_va, _) = alloc_ka(
            pool,
            &mut keepalive,
            layout.ids_bytes.max(PAGE_SIZE),
            priv_pte,
        )?;

        let pb_descriptor_va = if layout.pb_descriptor {
            alloc_ka(pool, &mut keepalive, PAGE_SIZE, PTE_GPU_FW_SHARED_RW)?.0
        } else {
            0
        };

        let (_, bufmgr_idx) = alloc_ka(pool, &mut keepalive, PAGE_SIZE, shared_pte)?;
        uat.map_lower_fw_pages(
            TIER3_BUFMGR_CTL_LOW_VA,
            &keepalive[bufmgr_idx].pages,
            PTE_GPU_SHARED_RW,
        )?;
        uat_aliases.bufmgr_low = true;
        uat.map_kernel_fw_pages(
            TIER3_BUFMGR_CTL_HIGH_VA - TTB1_BASE_39BIT,
            &keepalive[bufmgr_idx].pages,
            shared_pte,
        )?;
        uat_aliases.bufmgr_high = true;

        let log_payload_bytes =
            V27_2_LOG_THREADS * (V27_2_RING_RECORDS as usize) * V27_2_LOG_PAYLOAD_BYTES;
        let (log_payloads_va, _) =
            alloc_ka(pool, &mut keepalive, log_payload_bytes, shared_pte)?;

        let (directory_va, dir_idx) = alloc_ka(
            pool,
            &mut keepalive,
            V27_2_DIRECTORY_BYTES.max(PAGE_SIZE),
            priv_pte,
        )?;
        let daddrs = V27_2DirectoryAddrs {
            channels: chan_vas,
            hardware_va,
            record_vas,
            controller_va,
            ids_va,
            pb_descriptor_va,
            buffer_mgr_ctl_low_va: TIER3_BUFMGR_CTL_LOW_VA,
            buffer_mgr_ctl_high_va: TIER3_BUFMGR_CTL_HIGH_VA,
            log_payloads_va,
        };
        v27_2_root::populate_v27_2_directory(layout, &daddrs, slice_mut(&keepalive[dir_idx]))?;

        let status = pool.alloc_raw_wc(PAGE_SIZE, PTE_FW_SHARED_RW, true)?;
        let (boot_page_va, _) = alloc_ka(pool, &mut keepalive, PAGE_SIZE, PTE_FW_SHARED_RW)?;

        let globals =
            pool.alloc_raw_wc(layout.globals_bytes.max(PAGE_SIZE), PTE_FW_SHARED_RW, true)?;
        v27_2_root::populate_v27_2_globals(&board, slice_mut(&globals))?;

        let (flush_ring_va, _) = alloc_ka(pool, &mut keepalive, 0x4000, PTE_FW_SHARED_RW)?;
        let control = pool.alloc_raw_wc(layout.control_bytes, PTE_FW_SHARED_RW, true)?;
        v27_2_root::populate_v27_2_control(
            layout,
            flush_ring_va,
            flush_ring_va + 0x40,
            slice_mut(&control),
        )?;

        let (power_va, pwr_idx) = alloc_ka(
            pool,
            &mut keepalive,
            V27_2_POWER_BYTES.max(PAGE_SIZE),
            PTE_FW_SHARED_RW,
        )?;
        v27_2_root::populate_v27_2_power(
            &board,
            slice_ref(&keepalive[ctrl_idx]),
            slice_mut(&keepalive[pwr_idx]),
        )?;

        let _ = alloc_ka(pool, &mut keepalive, PAGE_SIZE, PTE_GPU_FW_SHARED_RW)?;

        let boot_client_sz = ((preempt1 as usize) + 0x4000 + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
        let (_, boot_cli_idx) = alloc_ka(pool, &mut keepalive, boot_client_sz, PTE_FW_SHARED_RW)?;
        put_u32(
            slice_mut(&keepalive[boot_cli_idx]),
            (preempt1 as usize) + 0x2000,
            0x4000_0000,
        );
        uat.map_lower_fw_pages(
            TIER3_BOOT_CLIENT_LOW_VA,
            &keepalive[boot_cli_idx].pages,
            PTE_GPU_SHARED_RW,
        )?;
        uat_aliases.boot_client_low_size = boot_client_sz as u64;

        let root = pool.alloc_raw_wc(PAGE_SIZE, PTE_FW_SHARED_RW, true)?;
        let raddrs = V27_2RootAddrs {
            boot_page_va,
            directory_va,
            globals_va: globals.gpu_va,
            status_va: status.gpu_va,
            control_va: control.gpu_va,
            power_va,
            extra_va,
        };
        v27_2_root::populate_v27_2_root(hw_cfg, layout, &raddrs, slice_mut(&root))?;

        let slot = KBox::<Tier3BootTables>::new_uninit(GFP_KERNEL)?;
        Ok(slot.write(Tier3BootTables {
            channels,
            uat_aliases,
            keepalive,
            status,
            globals,
            control,
            root,
            compute_state_va,
            tiler_state_va,
            frag_state_va,
            has_pwr_controller,
        }))
    }

    #[inline(never)]
    fn init_dm_queues(
        raw_dev: *mut bindings::device,
        pool: &Arc<FwPool>,
        layout: &'static Layout,
        preempt1: u64,
        auto_pm: v27_2_abi::AutoPmState,
    ) -> Result<(KBox<Tier3FsHandles>, KBox<Tier3SubmitInner>, usize)> {
        let compute_queues = Self::new_comp_queues(pool, layout)?;
        let ta_queues = Self::new_ta_queues(pool, layout)?;
        let fs_queues = Self::new_fs_queues(pool, layout)?;
        let fs_handles = Tier3FsHandles::new_boxed(&compute_queues, &ta_queues, &fs_queues)?;
        let (submit_inner, comp_preempt_bytes) = Tier3SubmitInner::new_boxed(
            raw_dev,
            compute_queues,
            ta_queues,
            fs_queues,
            pool,
            layout,
            preempt1,
            auto_pm,
        )?;
        Ok((fs_handles, submit_inner, comp_preempt_bytes))
    }

    /// Boot the Tier 3 (G13/G14) firmware 27.2 runtime through the 10-step
    /// handshake and BootJob verification.
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn boot(
        raw_dev: *mut bindings::device,
        spec: &'static ChipSpec,
        topo: &Topology,
        uat: Arc<Uat>,
        pool: Arc<FwPool>,
        sgx: &IoRegion,
        asc: &IoRegion,
        rtk: *mut bindings::apple_rtkit,
        _shmem_ready: &AtomicI32,
        crashed: &AtomicI32,
    ) -> Result<Arc<Self>> {
        let soc = v27_2_root::lookup_v27_2_soc(spec.chip_id).ok_or(ENODEV)?;
        let hw_cfg = v27_2_hw::lookup_v27_2_hw(spec.chip_id).ok_or(ENODEV)?;
        let layout = soc.layout;

        let auto_pm = v27_2_abi::AutoPmState::probe_clear(
            shim::set_auto_pm(raw_dev, false),
            EOPNOTSUPP,
        )?;

        if layout.pmp_agx_vote {
            shim::pmp_t602x_agx_vote(true)?;
        }

        let preempt1 = soc.compute_preempt1;
        let tables = Self::init_boot_tables(raw_dev, soc, hw_cfg, layout, topo, &uat, &pool, sgx)?;
        let Tier3BootTables {
            channels,
            uat_aliases,
            keepalive,
            status,
            globals,
            control,
            root,
            compute_state_va,
            tiler_state_va,
            frag_state_va,
            has_pwr_controller,
        } = KBox::into_inner(tables);

        /* Compute queues read `fw_stamp` + `retired_cursor`; render queues stay at
         * `depth <= 1` per slot so `user_stamp` is always flushed after fragment teardown. */
        let (fs_handles, submit_inner, comp_preempt_bytes) =
            Self::init_dm_queues(raw_dev, &pool, layout, preempt1, auto_pm)?;
        /* BootJob consumes compute stamp 1 (`0x100`) on queue 0; queues 1.. start at 0. */
        let comp_slots = Self::new_comp_slots()?;
        let render_slot = Arc::pin_init(
            StampSlot::new_with_base(FS_EVENT_SLOT, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        )?;
        let cursor_gate_box = Tier3CursorGate::new_boxed(1, 0)?;

        shim::dsb_sy();

        let rt = Arc::pin_init(
            pin_init!(Self {
                raw_dev,
                spec,
                soc,
                hw_cfg,
                layout,
                topo: *topo,
                pool,
                uat,
                sgx_base: sgx.base,
                sgx_size: sgx.size,
                rtk,
                channels,
                _uat_aliases: uat_aliases,
                _keepalive: keepalive,
                status,
                globals,
                control,
                root,
                compute_state_va,
                tiler_state_va,
                frag_state_va,
                fs: fs_handles,
                comp_slots,
                render_slot,
                comp_preempt_bytes,
                cursor_gate <- new_spinlock_irq!(cursor_gate_box),
                event_ring_lock <- new_spinlock_irq!(()),
                last_stall_comp: AtomicU64::new(u64::MAX),
                last_stall_render: AtomicU64::new(u64::MAX),
                last_channel_err_cons: AtomicU32::new(u32::MAX),
                last_channel_err_ns: AtomicU64::new(0),
                has_pwr_controller,
                idle_off_allowed: AtomicBool::new(false),
                healthy: AtomicBool::new(true),
                recovering: AtomicBool::new(false),
                recovery_gen: AtomicU32::new(0),
                render_recovery_epoch: AtomicU64::new(0),
                submit <- new_mutex!(submit_inner),
                event_lock <- new_mutex!(()),
                devctl_lock <- new_mutex!(()),
            }),
            GFP_KERNEL,
        )?;

        rt.uat.pre_run_ppl_bootstrap();
        // SAFETY: `rtk` is live.
        unsafe { bindings::apple_rtkit_set_recv_enabled(rtk, true) };
        if asc.size >= (regs::ASC_CPU_CONTROL + 4) as u64 {
            let v = asc.read32(regs::ASC_CPU_CONTROL);
            asc.write32(regs::ASC_CPU_CONTROL, v | regs::ASC_CPU_RUN);
            shim::dsb_sy();
        }
        let mut rtkit_booted = false;
        let boot_res: Result = (|| {
            rt.uat.await_ppl_magic()?;

            // SAFETY: `rtk` is live.
            to_result(unsafe { bindings::apple_rtkit_boot(rtk) })?;
            rtkit_booted = true;
            // SAFETY: `rtk` is live.
            to_result(unsafe { bindings::apple_rtkit_start_ep(rtk, regs::EP_FIRMWARE) })?;
            // SAFETY: `rtk` is live.
            to_result(unsafe { bindings::apple_rtkit_start_ep(rtk, regs::EP_DOORBELL) })?;

            let init_msg = regs::rtkit_msg_initdata(rt.root.gpu_va);
            // SAFETY: `rtk` is live.
            to_result(unsafe {
                bindings::apple_rtkit_send_message(
                    rtk,
                    regs::EP_FIRMWARE,
                    init_msg,
                    core::ptr::null_mut(),
                    false,
                )
            })?;

            rt.wait_cond(2000, crashed, || rt.initialized())?;
            rt.set_idle_policy(false, crashed)?;
            rt.wait_cond(500, crashed, || rt.commands_installed())?;

            let (boot_slot, boot_stamp, boot_trk_cpu, boot_cur_cpu) = rt.submit_boot_job()?;
            rt.wait_cond(3000, crashed, || {
                let s = rt.submit.lock();
                s.compute_queues[0].read_user_stamp() >= boot_stamp
                    && s.compute_queues[0].retired_cursor() == s.compute_queues[0].head
            })?;
            rt.sync_boot_compute_cursor();
            let _ = rt.wait_cond(200, crashed, || {
                shim::dsb_ld();
                rd32_vol(boot_trk_cpu, 0x0c) != 0
            });
            let boot_acked = Self::try_reap_tracking_pair(boot_trk_cpu, boot_cur_cpu);
            {
                let mut s = rt.submit.lock();
                s.comp_slot_stamp[boot_slot] = 0;
                s.comp_pool.state.retire(boot_slot, !boot_acked);
            }
            rt.drain_telemetry_rings();
            Ok(())
        })();
        if let Err(e) = boot_res {
            Self::stop_asc_before_drop(
                rtk,
                asc,
                rtkit_booted && crashed.load(Ordering::Acquire) == 0,
            );
            drop(rt);
            return Err(e);
        }

        if rt.has_pwr_controller && rt.set_idle_policy(true, crashed).is_ok() {
            rt.idle_off_allowed.store(true, Ordering::Release);
            rt.submit.lock().auto_pm.ensure_enabled(true, || shim::set_auto_pm(raw_dev, true));
        }

        if !raw_dev.is_null() {
            let auto_pm = rt.submit.lock().auto_pm;
            let auto_pm_str = if auto_pm.is_enabled() {
                "enabled"
            } else if auto_pm.is_unsupported() {
                "unsupported"
            } else {
                "disabled"
            };
            // SAFETY: `raw_dev` is live during probe.
            let dev: &kernel::device::Device = unsafe { kernel::device::Device::from_raw(raw_dev) };
            dev_info!(
                dev,
                "Tier 3 firmware 27.2 booted ({}, {} clusters x {} cores, idle_off={}, auto_pm={})\n",
                spec.name,
                topo.num_clusters_total,
                topo.num_cores_per_cluster,
                rt.idle_off_allowed.load(Ordering::Acquire),
                auto_pm_str,
            );
        }
        Ok(rt)
    }

    fn submit_boot_job(&self) -> Result<(usize, u32, *mut u8, *mut u8)> {
        let mut s = self.submit.lock();
        let off = s.comp_pool.state.allocate().ok_or(EBUSY)?;
        let slot = off.slot;
        let stamp_val = s.compute_queues[0].next_stamp();
        let cdm = TIER3_BOOT_CLIENT_LOW_VA + s.comp_pool.preempt1 + 0x2000;
        // SAFETY: `off.tracking` and `off.cursor` lie within `tracking` / `cursors` allocations.
        let trk_cpu = unsafe { s.comp_pool.tracking.cpu.add(off.tracking) };
        // SAFETY: as above.
        let cur_cpu = unsafe { s.comp_pool.cursors.cpu.add(off.cursor) };

        let cmd_va = s.comp_pool.commands.gpu_va + off.command as u64;
        let stream_va = s.comp_pool.streams.gpu_va + off.stream as u64;
        let tracking_va = s.comp_pool.tracking.gpu_va + off.tracking as u64;
        let timestamps_va = s.comp_pool.stamps.gpu_va + off.stamps as u64;

        slice_mut(&s.comp_pool.commands)[off.command..off.command + v27_2_abi::COMMAND_STRIDE]
            .fill(0);
        slice_mut(&s.comp_pool.streams)[off.stream..off.stream + v27_2_abi::STREAM_STRIDE].fill(0);
        reset_tier3_tracking(
            &mut slice_mut(&s.comp_pool.tracking)
                [off.tracking..off.tracking + v27_2_abi::TRACKING_STRIDE],
            &mut slice_mut(&s.comp_pool.cursors)[off.cursor..off.cursor + v27_2_abi::CURSOR_STRIDE],
        );

        let cmd = ComputeCommand {
            cmd_va,
            stream_va,
            tracking: tracking_va,
            timestamps: timestamps_va,
            queue: s.compute_queues[0].queue.gpu_va,
            slot: s.compute_queues[0].event_slot,
            stamp: s.compute_queues[0].user_stamp.gpu_va,
            fw_stamp: s.compute_queues[0].fw_stamp.gpu_va,
            compute_state: self.compute_state_va,
            stamp_value: stamp_val,
            context: 0,
            sequence: 0,
            cdm_base: cdm,
            cdm_end: cdm + 8,
            usc_base: 0x11_0000_0000,
            preempt: TIER3_BOOT_CLIENT_LOW_VA,
            preempt1: s.comp_pool.preempt1,
            user_timestamps: [0; 2],
            helper_binary: 0,
            helper_data: 0,
            helper_config: 0,
            sampler_heap: 0,
            sampler_count: 0,
        };
        let cmd_slice = &mut slice_mut(&s.comp_pool.commands)
            [off.command..off.command + v27_2_abi::COMMAND_STRIDE];
        let stream_slice = &mut slice_mut(&s.comp_pool.streams)
            [off.stream..off.stream + v27_2_abi::STREAM_STRIDE];
        if !v27_2_abi::encode_compute(&self.layout.compute, cmd_slice, stream_slice, &cmd) {
            s.comp_pool.state.cancel(slot);
            return Err(EINVAL);
        }
        shim::dsb_sy();

        let first = !s.compute_queues[0].announced;
        let (head, _) = s.compute_queues[0].push_command(cmd_va)?;
        s.comp_pool.state.publish(slot);
        s.comp_slot_stamp[slot] = u64::from(stamp_val >> 8);
        s.comp_slot_qi[slot] = 0;
        self.publish_tx_submission(
            V27_2_CHAN_COMPUTE_PRIO2,
            2,
            s.compute_queues[0].queue.gpu_va,
            head as u16,
            s.compute_queues[0].event_slot as u8,
            first,
        )?;
        s.compute_queues[0].announced = true;
        self.send_doorbell(V27_2_COMPUTE_KICK_PRIO2)?;
        Ok((slot, stamp_val, trk_cpu, cur_cpu))
    }

    #[inline(never)]
    fn new_comp_queues(
        pool: &Arc<FwPool>,
        layout: &Layout,
    ) -> Result<[KBox<Tier3DmQueue>; COMP_QUEUES]> {
        let mk = |qi: usize| {
            let g = COMP_GROUP_OF[qi];
            Tier3DmQueue::new(pool, layout, 2, v27_2_tx_ring(g, 2), g, COMP_EVENT_SLOTS[qi])
        };
        Ok([
            mk(0)?,
            mk(1)?,
            mk(2)?,
            mk(3)?,
            mk(4)?,
            mk(5)?,
            mk(6)?,
            mk(7)?,
        ])
    }

    #[inline(never)]
    fn new_comp_slots() -> Result<[Arc<StampSlot>; COMP_QUEUES]> {
        let mk = |qi: usize, base: u64| {
            Arc::pin_init(
                StampSlot::new_with_base(COMP_EVENT_SLOTS[qi], base, core::ptr::null_mut()),
                GFP_KERNEL,
            )
        };
        Ok([
            mk(0, 1)?,
            mk(1, 0)?,
            mk(2, 0)?,
            mk(3, 0)?,
            mk(4, 0)?,
            mk(5, 0)?,
            mk(6, 0)?,
            mk(7, 0)?,
        ])
    }

    #[inline(never)]
    fn new_ta_queues(
        pool: &Arc<FwPool>,
        layout: &Layout,
    ) -> Result<[KBox<Tier3DmQueue>; TA_QUEUES]> {
        let mk = |ti: usize| {
            let g = TA_GROUP_OF[ti];
            Tier3DmQueue::new(pool, layout, 0, v27_2_tx_ring(g, 0), g, TA_EVENT_SLOTS[ti])
        };
        Ok([mk(0)?, mk(1)?, mk(2)?])
    }

    #[inline(never)]
    fn new_fs_queues(
        pool: &Arc<FwPool>,
        layout: &Layout,
    ) -> Result<[KBox<Tier3DmQueue>; FS_QUEUES]> {
        let mk = |qi: usize| {
            let g = FS_GROUP_OF[qi];
            Tier3DmQueue::new(pool, layout, 1, v27_2_tx_ring(g, 1), g, FS_EVENT_SLOTS[qi])
        };
        Ok([
            mk(0)?,
            mk(1)?,
            mk(2)?,
            mk(3)?,
            mk(4)?,
            mk(5)?,
            mk(6)?,
            mk(7)?,
            mk(8)?,
            mk(9)?,
            mk(10)?,
            mk(11)?,
            mk(12)?,
            mk(13)?,
            mk(14)?,
            mk(15)?,
        ])
    }

    /// Whether a render that waits for compute is held back on the CPU instead of being published
    /// with a hardware wait. With one compute queue that wait can cover other programs' long jobs,
    /// and a published render keeps their renders out (`tier3_vm_switch_blocked`).
    pub(crate) const fn render_waits_on_cpu(&self) -> bool {
        self.soc.single_compute_queue()
    }

    #[inline]
    pub(crate) fn source_gen(&self) -> u64 {
        TIER3_SOURCE_GEN_TAG | u64::from(self.recovery_gen.load(Ordering::Acquire))
    }

    fn fw_stamp_va_for_slot(s: &Tier3SubmitInner, event_slot: u32) -> Option<u64> {
        if let Some(fs_qi) = tier3_fs_queue_for_slot(event_slot) {
            return Some(s.fs_queues[fs_qi].fw_stamp.gpu_va);
        }
        for qi in 0..COMP_QUEUES {
            if s.compute_queues[qi].event_slot == event_slot {
                return Some(s.compute_queues[qi].fw_stamp.gpu_va);
            }
        }
        None
    }

    fn is_wait_retired(&self, event_slot: u32, stamp: u64) -> bool {
        if let Some(fs_qi) = tier3_fs_queue_for_slot(event_slot) {
            return self.fs.retired_q_stamp[fs_qi].load(Ordering::Acquire) >= stamp;
        }
        for qi in 0..COMP_QUEUES {
            if COMP_EVENT_SLOTS[qi] == event_slot {
                return self.comp_slots[qi].retired_lockless() >= stamp;
            }
        }
        false
    }

    fn is_wait_aborted(&self, event_slot: u32, stamp: u64) -> bool {
        if let Some(fs_qi) = tier3_fs_queue_for_slot(event_slot) {
            let retired = self.fs.retired_q_stamp[fs_qi].load(Ordering::Acquire);
            let aborted = self.fs.aborted_q_stamp[fs_qi].load(Ordering::Acquire);
            return tier3_fs_q_stamp_aborted(stamp, retired, aborted);
        }
        for qi in 0..COMP_QUEUES {
            if COMP_EVENT_SLOTS[qi] == event_slot {
                return tier3_stamp_aborted(&self.comp_slots[qi], stamp);
            }
        }
        false
    }

    fn any_wait_aborted(&self, waits: &Tier3HwWaits) -> bool {
        waits.as_slice().iter().any(|w| self.is_wait_aborted(w.event_slot, w.stamp))
    }

    /// Submit one decoded UAPI compute command asynchronously on Tier 3 firmware 27.2.
    /// Selects the target priority group from `(uapi_prio, owner.ewma_us())` and picks
    /// a compute DM queue atomically under `self.submit`, signaling the returned `Fence`
    /// via `comp_slots[qi]` from the firmware event IRQ.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn submit_compute(
        &self,
        queue_id: u32,
        sticky_qi: &mut Option<usize>,
        uapi_prio: u8,
        owner: Option<&Arc<fence::ComputeOwner>>,
        vm: &Arc<Vm>,
        usc_exec_base: u64,
        decoded: &DecodedCmd,
        ts_node: &mut Option<KBox<TsDropNode>>,
        pending_db: &mut u16,
        hw_waits: &Tier3HwWaits,
        on_pick: impl FnOnce(usize),
    ) -> Result<Tier3Submit> {
        match tier3_submit_gate(
            self.healthy.load(Ordering::Acquire),
            self.recovering.load(Ordering::Acquire),
        ) {
            Tier3SubmitGate::Unhealthy => return Err(ENODEV),
            Tier3SubmitGate::Retry => return Ok(Tier3Submit::Retry),
            Tier3SubmitGate::Allow => {}
        }
        let stamp_mem = fence::StampMemory::new(GFP_KERNEL)?;
        self.drain_retired_ts();

        let vm_asid = vm.asid();
        let vm_uid = vm.uid();
        let c = &decoded.compute;
        vm.ensure_tier3_comp_preempt(
            TIER3_COMP_PREEMPT_LOWER_BASE,
            self.comp_preempt_bytes * COMP_QUEUES,
        )?;
        let ewma_us = owner.map_or(0, |o| o.ewma_us());
        let target_group = tier3_effective_compute_group(uapi_prio, ewma_us);
        let (g_start, g_end) = tier3_comp_group_range(target_group);
        let tx_ring = v27_2_tx_ring(target_group, 2);

        let mut s = self.submit.lock();
        match tier3_submit_gate(
            self.healthy.load(Ordering::Acquire),
            self.recovering.load(Ordering::Acquire),
        ) {
            Tier3SubmitGate::Unhealthy => return Err(ENODEV),
            Tier3SubmitGate::Retry => return Ok(Tier3Submit::Retry),
            Tier3SubmitGate::Allow => {}
        }
        self.reap_retired_locked(&mut s);

        let mut in_flight = [0usize; COMP_QUEUES];
        let mut drained = [false; COMP_QUEUES];
        for qi in 0..COMP_QUEUES {
            in_flight[qi] = self.comp_slots[qi].in_flight();
            drained[qi] = s.compute_queues[qi].retired_cursor() == s.compute_queues[qi].head;
        }
        let sticky_local = sticky_qi
            .and_then(|q| (q >= g_start && q < g_end).then_some(q - g_start));
        let single = self.soc.single_compute_queue();
        let qi = g_start
            + tier3_pick_comp_queue(queue_id, sticky_local, &in_flight[g_start..g_end], single);
        if single {
            match tier3_single_comp_check(qi, &in_flight, &drained) {
                Tier3SingleCompCheck::Allow => {}
                Tier3SingleCompCheck::WaitQueue(other) => {
                    return Ok(self.comp_slots[other]
                        .oldest_pending()
                        .map_or(Tier3Submit::Retry, Tier3Submit::Wait));
                }
                Tier3SingleCompCheck::RetryUndrained => return Ok(Tier3Submit::Retry),
            }
        }

        let cur_gen = self.source_gen();
        if !hw_waits.is_empty() && (hw_waits.gen() != cur_gen || self.any_wait_aborted(hw_waits)) {
            return Ok(Tier3Submit::Retry);
        }
        let (filtered_waits, n_waits) = filter_tier3_hw_waits(
            hw_waits.as_slice(),
            s.compute_queues[qi].event_slot,
            |ev, st| self.is_wait_retired(ev, st),
        );
        let need_cmds = (n_waits + 1) as u32;

        let qbit = 1u16 << qi;
        let group_mask = ((1u16 << (g_end - g_start)) - 1) << g_start;
        let need_tx = ((s.comp_tx_pending_mask | qbit) & group_mask).count_ones() as usize;
        let total_comp_in_flight: usize = in_flight.iter().sum();
        if (((s.comp_tx_pending_mask & qbit) == 0) && self.tx_ring_free(tx_ring) < need_tx)
            || !s.compute_queues[qi].can_push(need_cmds)
            || total_comp_in_flight >= v27_2_abi::POOL_SLOTS - 1
        {
            let wait_f = self.comp_slots[qi]
                .oldest_pending()
                .or_else(|| self.comp_slots.iter().find_map(|sl| sl.oldest_pending()));
            return Ok(wait_f.map_or(Tier3Submit::Retry, Tier3Submit::Wait));
        }
        const TIER3_RECORDS_LATE_TIMEOUT_MS: i64 = 5000;
        let busy_mask = s.comp_pool.state.busy_mask();
        let unacked_mask = s.comp_pool.state.unacked_mask();
        let blocked = busy_mask | unacked_mask;
        let start = s.comp_pool.state.next_slot();
        let mut chosen = None;
        let mut free = 0usize;
        shim::dsb_ld();
        for k in 0..v27_2_abi::POOL_SLOTS {
            let slot = (start + k) % v27_2_abi::POOL_SLOTS;
            if (blocked & (1u64 << slot)) != 0 {
                continue;
            }
            if let Some(pub_off) = s.comp_pool.state.published_offsets(slot) {
                // SAFETY: `pub_off.tracking` and `pub_off.cursor` lie within pool allocations.
                let trk_cpu = unsafe { s.comp_pool.tracking.cpu.add(pub_off.tracking) };
                // SAFETY: as above.
                let cur_cpu = unsafe { s.comp_pool.cursors.cpu.add(pub_off.cursor) };
                if rd32_vol(trk_cpu, 0x94) != 0 {
                    let _ = Self::try_reap_tracking_pair(trk_cpu, cur_cpu);
                    continue;
                }
            }
            let Some(spare_off) =
                v27_2_pool::slot_offsets(slot, s.comp_pool.state.spare_buffer(slot))
            else {
                continue;
            };
            // SAFETY: `spare_off.tracking` and `spare_off.cursor` lie within pool allocations.
            let spare_trk_cpu = unsafe { s.comp_pool.tracking.cpu.add(spare_off.tracking) };
            // SAFETY: as above.
            let spare_cur_cpu = unsafe { s.comp_pool.cursors.cpu.add(spare_off.cursor) };
            if rd32_vol(spare_trk_cpu, 0x94) != 0 {
                let _ = Self::try_reap_tracking_pair(spare_trk_cpu, spare_cur_cpu);
                continue;
            }
            if chosen.is_none() {
                chosen = Some(slot);
            }
            free += 1;
            if free > 1 {
                break;
            }
        }
        let chosen_slot = match v27_2_abi::pool_admission(free, 1, blocked != 0) {
            v27_2_abi::PoolAdmission::Take => {
                s.comp_records_late_since = None;
                chosen
            }
            v27_2_abi::PoolAdmission::Settle if busy_mask != 0 => {
                s.comp_records_late_since = None;
                let wait_f = self.comp_slots[qi]
                    .oldest_pending()
                    .or_else(|| self.comp_slots.iter().find_map(|sl| sl.oldest_pending()));
                return Ok(wait_f.map_or(Tier3Submit::Retry, Tier3Submit::Wait));
            }
            v27_2_abi::PoolAdmission::Settle => {
                let expired = match s.comp_records_late_since {
                    None => {
                        s.comp_records_late_since = Some(Instant::<Monotonic>::now());
                        false
                    }
                    Some(since) => {
                        since.elapsed() >= Delta::from_millis(TIER3_RECORDS_LATE_TIMEOUT_MS)
                    }
                };
                if !expired {
                    return Ok(Tier3Submit::Retry);
                }
                if !self.raw_dev.is_null() {
                    // SAFETY: `raw_dev` is live for the lifetime of `Tier3Runtime`.
                    let dev: &kernel::device::Device =
                        unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                    dev_warn!(
                        dev,
                        "Tier 3 compute pool records late (unacked={:#x}); using last free slot\n",
                        unacked_mask,
                    );
                }
                s.comp_records_late_since = None;
                chosen
            }
            v27_2_abi::PoolAdmission::Unlink => {
                s.comp_records_late_since = None;
                None
            }
        };
        let Some(off) = chosen_slot.and_then(|slot| s.comp_pool.state.allocate_slot(slot)) else {
            let wait_f = self.comp_slots[qi]
                .oldest_pending()
                .or_else(|| self.comp_slots.iter().find_map(|sl| sl.oldest_pending()));
            if let Some(f) = wait_f {
                return Ok(Tier3Submit::Wait(f));
            }
            for g in TIER3_PRIO_GROUPS {
                let (gs, ge) = tier3_comp_group_range(g);
                if s.compute_queues[gs..ge].iter().any(|q| q.announced) {
                    let _ = self.send_doorbell(v27_2_tx_doorbell(g, 2));
                }
            }
            return Ok(Tier3Submit::Retry);
        };
        s.last_comp_vm_uid[qi] = vm_uid;

        let slot = off.slot;
        let seq = s.sequence;
        s.sequence = s.sequence.wrapping_add(1);
        // SAFETY: `off.stamps` lies within the device-lifetime WC `stamps` allocation.
        let ts_cpu = unsafe { s.comp_pool.stamps.cpu.add(off.stamps) };

        let cmd_va = s.comp_pool.commands.gpu_va + off.command as u64;
        let stream_va = s.comp_pool.streams.gpu_va + off.stream as u64;
        let tracking_va = s.comp_pool.tracking.gpu_va + off.tracking as u64;
        let timestamps_va = s.comp_pool.stamps.gpu_va + off.stamps as u64;

        let cmd_bytes = self.layout.compute.command_buffer_bytes();
        let stream_bytes = self.layout.compute.stream_bytes();
        slice_mut(&s.comp_pool.commands)[off.command..off.command + cmd_bytes].fill(0);
        slice_mut(&s.comp_pool.streams)[off.stream..off.stream + stream_bytes].fill(0);
        slice_mut(&s.comp_pool.stamps)[off.stamps..off.stamps + 16].fill(0);
        reset_tier3_tracking(
            &mut slice_mut(&s.comp_pool.tracking)
                [off.tracking..off.tracking + v27_2_abi::TRACKING_STRIDE],
            &mut slice_mut(&s.comp_pool.cursors)[off.cursor..off.cursor + v27_2_abi::CURSOR_STRIDE],
        );

        on_pick(qi);
        let mut prep = match self.comp_slots[qi].prepare_in(true, stamp_mem) {
            Ok(p) => p,
            Err(e) => {
                s.comp_pool.state.cancel(slot);
                return Err(e);
            }
        };
        prep.owner = owner.cloned();
        let (fence, stamp_val) = match self.comp_slots[qi].push_full(
            &mut prep,
            ts_node.take(),
            FwTimes::Tier3Compute(ts_cpu.cast_const()),
        ) {
            Ok(v) => v,
            Err(e) => {
                s.comp_pool.state.cancel(slot);
                return Err(e);
            }
        };
        let wire_stamp = (stamp_val as u32) << 8;

        let cmd = ComputeCommand {
            cmd_va,
            stream_va,
            tracking: tracking_va,
            timestamps: timestamps_va,
            queue: s.compute_queues[qi].queue.gpu_va,
            slot: s.compute_queues[qi].event_slot,
            stamp: s.compute_queues[qi].user_stamp.gpu_va,
            fw_stamp: s.compute_queues[qi].fw_stamp.gpu_va,
            compute_state: self.compute_state_va,
            stamp_value: wire_stamp,
            context: vm_asid,
            sequence: seq,
            cdm_base: c.cdm_ctrl_stream_base,
            cdm_end: c.cdm_ctrl_stream_end,
            usc_base: usc_exec_base,
            preempt: TIER3_COMP_PREEMPT_LOWER_BASE + (qi * self.comp_preempt_bytes) as u64,
            preempt1: s.comp_pool.preempt1,
            /* The firmware writes no user memory: StampSlot publishes user timestamps on IRQ. */
            user_timestamps: [0; 2],
            helper_binary: decoded.helpers[0].binary,
            helper_data: decoded.helpers[0].data,
            helper_config: decoded.helpers[0].config,
            sampler_heap: c.sampler_heap,
            sampler_count: c.sampler_count,
        };
        let cmd_slice = &mut slice_mut(&s.comp_pool.commands)
            [off.command..off.command + v27_2_abi::COMMAND_STRIDE];
        let stream_slice = &mut slice_mut(&s.comp_pool.streams)
            [off.stream..off.stream + v27_2_abi::STREAM_STRIDE];
        if !v27_2_abi::encode_compute(&self.layout.compute, cmd_slice, stream_slice, &cmd) {
            self.comp_slots[qi].rollback(stamp_val, EINVAL);
            s.comp_pool.state.cancel(slot);
            return Err(EINVAL);
        }
        let mut ptrs = [0u64; TIER3_MAX_EXT_BARRIERS + 1];
        for (i, w) in filtered_waits[..n_waits].iter().enumerate() {
            let Some(wait_fw_stamp) = Self::fw_stamp_va_for_slot(&s, w.event_slot) else {
                self.comp_slots[qi].rollback(stamp_val, EINVAL);
                s.comp_pool.state.cancel(slot);
                return Err(EINVAL);
            };
            let bar_off =
                off.command + TIER3_EXT_BARRIER_BASE + i * v27_2_render::OWN_BARRIER_SIZE;
            let bar_sl = &mut slice_mut(&s.comp_pool.commands)
                [bar_off..bar_off + v27_2_render::OWN_BARRIER_SIZE];
            bar_sl.fill(0);
            if v27_2_render::encode_barrier(
                bar_sl,
                wait_fw_stamp,
                (w.stamp as u32) << 8,
                w.event_slot,
                wire_stamp,
            )
            .is_err()
            {
                self.comp_slots[qi].rollback(stamp_val, EINVAL);
                s.comp_pool.state.cancel(slot);
                return Err(EINVAL);
            }
            ptrs[i] = cmd_va
                + (TIER3_EXT_BARRIER_BASE + i * v27_2_render::OWN_BARRIER_SIZE) as u64;
        }
        ptrs[n_waits] = cmd_va;
        shim::dsb_sy();

        let (_head, comp_ord) = match s.compute_queues[qi].push_commands(&ptrs[..n_waits + 1]) {
            Ok(h) => h,
            Err(e) => {
                self.comp_slots[qi].rollback(stamp_val, e);
                s.comp_pool.state.cancel(slot);
                return Err(e);
            }
        };
        fence::export_source(
            &fence,
            FwSource {
                qid: s.compute_queues[qi].event_slot,
                ts: stamp_val,
                render: false,
                vm: vm.id,
                gen: cur_gen,
                has_host_ts: self.comp_slots[qi].host_timestamps_pending(),
            },
        );
        self.cursor_gate.lock().push_compute(qi, stamp_val, comp_ord);
        s.comp_pool.state.publish(slot);
        s.comp_slot_stamp[slot] = stamp_val;
        s.comp_slot_qi[slot] = qi as u8;
        s.comp_slot_vm[slot] = Some(vm.clone());
        s.comp_in_flight += 1;
        s.comp_tx_pending_mask |= qbit;
        *pending_db |= tier3_db_bit(target_group, 2);
        *sticky_qi = Some(qi);
        Ok(Tier3Submit::Submitted(fence))
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn encode_render_records(
        &self,
        s: &mut Tier3SubmitInner,
        decoded: &DecodedCmd,
        off: &RenderCmdOffsets,
        bidx: usize,
        ta_qi: usize,
        fs_qi: usize,
        vm_asid: u32,
        usc_exec_base: u64,
        family: GpuFamily,
        eff_clusters: u32,
        mapped_flags: u32,
        t_out: &v27_2_tiling::TilingLayout,
        scratch_layout: &SceneScratchLayout,
        pb_op: Option<v27_2_render::BufferOp>,
        pb_slot: u32,
        prev_fs: Option<(usize, u32)>,
        need_fs_barrier: bool,
        ta_stamp: u32,
        fs_stamp: u32,
        filtered_ta_waits: &[Tier3HwWait],
        filtered_fs_waits: &[Tier3HwWait],
        ta_ptrs: &mut [u64; TIER3_MAX_EXT_BARRIERS + 2],
        fs_ptrs: &mut [u64; TIER3_MAX_EXT_BARRIERS + 3],
    ) -> Result<(usize, usize)> {
        let r = &decoded.render;
        let ta_cmd_va = s.render.cmd_pool.commands.gpu_va + off.ta_cmd as u64;
        let ta_stream_va = s.render.cmd_pool.streams.gpu_va + off.ta_stream as u64;
        let ta_trk_va = s.render.cmd_pool.tracking.gpu_va + off.ta_tracking as u64;
        let ta_ts_va = s.render.cmd_pool.stamps.gpu_va + off.ta_stamps as u64;
        let fs_cmd_va = s.render.cmd_pool.commands.gpu_va + off.fs_cmd as u64;
        let fs_stream_va = s.render.cmd_pool.streams.gpu_va + off.fs_stream as u64;
        let fs_trk_va = s.render.cmd_pool.tracking.gpu_va + off.fs_tracking as u64;
        let fs_ts_va = s.render.cmd_pool.stamps.gpu_va + off.fs_stamps as u64;
        let scene27_va = s.render.cmd_pool.scenes.gpu_va + off.scene as u64;
        let info_va = s.render.pb.pb_info.gpu_va;
        let control_word_va = if !self.layout.render.scene_control_words.is_empty() {
            Some(s.render.cmd_pool.control_words.gpu_va + off.control_word as u64)
        } else {
            None
        };

        let ta_cmd_bytes = self.layout.render.vertex.bytes;
        let fs_cmd_bytes = self.layout.render.fragment.bytes;
        {
            let cmds = slice_mut(&s.render.cmd_pool.commands);
            cmds[off.ta_cmd..off.ta_cmd + ta_cmd_bytes].fill(0);
            if pb_op.is_some() {
                cmds[off.ta_cmd + v27_2_render::INITBUF_AT
                    ..off.ta_cmd + v27_2_render::INITBUF_AT + 0x40]
                    .fill(0);
            }
            cmds[off.fs_cmd..off.fs_cmd + fs_cmd_bytes].fill(0);
            cmds[off.fs_cmd + v27_2_render::OWN_BARRIER_AT
                ..off.fs_cmd + v27_2_render::OWN_BARRIER_AT + v27_2_render::OWN_BARRIER_SIZE]
                .fill(0);
            if need_fs_barrier {
                cmds[off.fs_cmd + v27_2_render::FS_BARRIER_AT
                    ..off.fs_cmd + v27_2_render::FS_BARRIER_AT + v27_2_render::OWN_BARRIER_SIZE]
                    .fill(0);
            }
        }
        {
            let streams = slice_mut(&s.render.cmd_pool.streams);
            streams[off.ta_stream..off.ta_stream + v27_2_abi::VERTEX_STREAM_BYTES].fill(0);
            streams[off.fs_stream..off.fs_stream + v27_2_abi::FRAGMENT_STREAM_BYTES].fill(0);
        }
        reset_tier3_tracking(
            &mut slice_mut(&s.render.cmd_pool.tracking)
                [off.ta_tracking..off.ta_tracking + v27_2_abi::TRACKING_STRIDE],
            &mut slice_mut(&s.render.cmd_pool.cursors)
                [off.ta_cursor..off.ta_cursor + v27_2_abi::CURSOR_STRIDE],
        );
        reset_tier3_tracking(
            &mut slice_mut(&s.render.cmd_pool.tracking)
                [off.fs_tracking..off.fs_tracking + v27_2_abi::TRACKING_STRIDE],
            &mut slice_mut(&s.render.cmd_pool.cursors)
                [off.fs_cursor..off.fs_cursor + v27_2_abi::CURSOR_STRIDE],
        );
        let scene_sl =
            &mut slice_mut(&s.render.cmd_pool.scenes)[off.scene..off.scene + RENDER_SCENE_STRIDE];
        scene_sl[..self.layout.render.scene_bytes].fill(0);
        if control_word_va.is_some() {
            slice_mut(&s.render.cmd_pool.control_words)
                [off.control_word..off.control_word + 0x40]
                .fill(0);
        }

        let scratch_base = Tier3RenderState::slot_va(TIER3_RENDER_SCENE_SCRATCH_VA, bidx);
        let heapmeta_va = scratch_base + RENDER_SCENE_HEAPMETA_OFF as u64;
        let preempt_va = scratch_base + RENDER_SCENE_PREEMPT_OFF as u64;
        let (cluster_tilemaps_va, cluster_meta_va) = if eff_clusters > 1 {
            (
                Tier3RenderState::slot_va(TIER3_RENDER_CLUSTER_TILEMAPS_VA, bidx),
                Tier3RenderState::slot_va(TIER3_RENDER_CLUSTER_META_VA, bidx),
            )
        } else {
            (0, 0)
        };
        let scene_refs = scratch_layout.build_scene_refs(
            pb_slot,
            scratch_base,
            s.render.pb.stats.gpu_va,
            s.render.pb.kernel_buf.gpu_va,
            if scratch_layout.tvb_tilemap_bytes > RENDER_TILEMAP_BYTES {
                TIER3_RENDER_LARGE_TILEMAP_VA
            } else {
                Tier3RenderState::slot_va(TIER3_RENDER_TILEMAP_VA, bidx)
            },
            if scratch_layout.tpc_bytes > RENDER_TPC_BYTES {
                TIER3_RENDER_LARGE_TPC_VA
            } else {
                Tier3RenderState::slot_va(TIER3_RENDER_TPC_VA, bidx)
            },
            heapmeta_va,
            preempt_va,
            cluster_tilemaps_va,
            cluster_meta_va,
        );
        v27_2_render::encode_scene27(
            scene_sl,
            &self.layout.render,
            scene_refs.user_buffer,
            scene_refs.statistics,
            control_word_va,
        )
        .map_err(|_| EINVAL)?;

        let ta_qinfo = RenderQueueInfo {
            queue: s.ta_queues[ta_qi].queue.gpu_va,
            stamp: s.ta_queues[ta_qi].user_stamp.gpu_va,
            fw_stamp: s.ta_queues[ta_qi].fw_stamp.gpu_va,
            slot: s.ta_queues[ta_qi].event_slot,
        };
        let fs_qinfo = RenderQueueInfo {
            queue: s.fs_queues[fs_qi].queue.gpu_va,
            stamp: s.fs_queues[fs_qi].user_stamp.gpu_va,
            fw_stamp: s.fs_queues[fs_qi].fw_stamp.gpu_va,
            slot: s.fs_queues[fs_qi].event_slot,
        };
        let prev_fs_barrier = prev_fs.filter(|_| need_fs_barrier).map(|(pqi, pstamp)| {
            (
                s.fs_queues[pqi].fw_stamp.gpu_va,
                pstamp,
                s.fs_queues[pqi].event_slot,
            )
        });

        let ta_seq = s.sequence;
        let fs_seq = ta_seq.wrapping_add(1);
        s.sequence = ta_seq.wrapping_add(2);
        let ta_common = Common {
            cmd_va: ta_cmd_va,
            stream_va: ta_stream_va,
            tracking: ta_trk_va,
            timestamps: ta_ts_va,
            context: vm_asid,
            sequence: ta_seq,
            stamp_value: ta_stamp,
        };
        let fs_common = Common {
            cmd_va: fs_cmd_va,
            stream_va: fs_stream_va,
            tracking: fs_trk_va,
            timestamps: fs_ts_va,
            context: vm_asid,
            sequence: fs_seq,
            stamp_value: fs_stamp,
        };

        let core_masks = [
            self.topo.core_mask_wide as u32,
            (self.topo.core_mask_wide >> 32) as u32,
        ];
        let tiling_control = self.soc.tiling_control | if eff_clusters == 1 { 1 } else { 0 };
        let prep_r = RenderPrep {
            scene: scene_refs,
            tile: t_out.tile,
            scene27_va,
            control_word_va,
            info_va,
            aux_fb_va: Tier3RenderState::slot_va(TIER3_RENDER_AUX_FB_VA, bidx),
            usc_base: usc_exec_base,
            family,
            layout: &self.layout.render,
            tiling_control,
            core_masks,
        };

        let stencil_clear = if (r.isp_bgobjvals & 0xffff_ff00) == 0 {
            0x300 | (r.isp_bgobjvals & 0xff)
        } else {
            r.isp_bgobjvals
        };
        let params = RenderParams {
            width: r.width_px as u16,
            height: r.height_px as u16,
            layers: r.layers,
            samples: r.samples as u8,
            sample_size: r.sample_size_bytes as u8,
            utile_width: u16::from(r.utile_width_px),
            utile_height: u16::from(r.utile_height_px),
            flags: mapped_flags,
            vdm_base: r.vdm_ctrl_stream_base,
            multisample_control: r.ppp_multisamplectl,
            scissor_base: r.isp_scissor_base,
            depth_bias_base: r.isp_dbias_base,
            occlusion_query_base: r.isp_oclqry_base,
            zls_control: r.zls_ctrl,
            depth_dimensions: r.isp_zls_pixels,
            depth_clear: r.depth_clear_value,
            stencil_clear,
            merge_upper_x: r.isp_merge_upper_x,
            merge_upper_y: r.isp_merge_upper_y,
            sampler_heap: r.sampler_heap,
            sampler_count: r.sampler_count as u16,
            vertex_helper: decoded.helpers[0],
            fragment_helper: decoded.helpers[1],
            background: UscStage {
                resource_spec: r.bg.rsrc_spec,
                usc: r.bg.usc_offset,
            },
            end_of_tile: UscStage {
                resource_spec: r.eot.rsrc_spec,
                usc: r.eot.usc_offset,
            },
            partial_background: UscStage {
                resource_spec: r.partial_bg.rsrc_spec,
                usc: r.partial_bg.usc_offset,
            },
            partial_end_of_tile: UscStage {
                resource_spec: r.partial_eot.rsrc_spec,
                usc: r.partial_eot.usc_offset,
            },
            depth: ZlsBuffer {
                base: r.depth_base,
                stride: r.depth_stride_bytes,
                compression_base: r.depth_comp_base,
                compression_stride: r.depth_comp_stride_bytes,
            },
            stencil: ZlsBuffer {
                base: r.stencil_base,
                stride: r.stencil_stride_bytes,
                compression_base: r.stencil_comp_base,
                compression_stride: r.stencil_comp_stride_bytes,
            },
        };

        let mut att = Attachments::default();
        let natt = decoded.attachments.count.min(16);
        let mut att_idx = 0usize;
        for i in 0..natt {
            let (raw_start, raw_end) = decoded.attachments.ranges[i];
            if raw_end > raw_start {
                let start = raw_start & !127;
                let end = raw_end.checked_add(127).ok_or(EINVAL)? & !127;
                let lines = u32::try_from((end - start) >> 7).map_err(|_| EINVAL)?;
                let base = att_idx * 16;
                put_u64(&mut att.bytes, base, start);
                put_u32(&mut att.bytes, base + 8, lines);
                put_u16(&mut att.bytes, base + 12, 0x0018);
                put_u16(&mut att.bytes, base + 14, 0x0001);
                att_idx += 1;
            }
        }
        att.count = att_idx as u8;

        let mut ta_wait_vas = [0u64; TIER3_MAX_EXT_BARRIERS];
        for (i, w) in filtered_ta_waits.iter().enumerate() {
            ta_wait_vas[i] = Self::fw_stamp_va_for_slot(s, w.event_slot).ok_or(EINVAL)?;
        }
        let mut fs_wait_vas = [0u64; TIER3_MAX_EXT_BARRIERS];
        for (i, w) in filtered_fs_waits.iter().enumerate() {
            fs_wait_vas[i] = Self::fw_stamp_va_for_slot(s, w.event_slot).ok_or(EINVAL)?;
        }

        let (ta_cmd_sl, fs_cmd_sl) = slice_mut(&s.render.cmd_pool.commands)
            [off.ta_cmd..off.fs_cmd + v27_2_abi::COMMAND_STRIDE]
            .split_at_mut(v27_2_abi::COMMAND_STRIDE);
        let (ta_stream_sl, fs_stream_sl) = slice_mut(&s.render.cmd_pool.streams)
            [off.ta_stream..off.fs_stream + v27_2_abi::STREAM_STRIDE]
            .split_at_mut(v27_2_abi::STREAM_STRIDE);

        if let Some(op) = pb_op {
            v27_2_render::encode_buffer_op(
                &mut ta_cmd_sl[v27_2_render::INITBUF_AT..],
                &ta_common,
                pb_slot,
                info_va,
                op,
            )
            .map_err(|_| EINVAL)?;
        }

        let mut ta_len = 0usize;
        for (i, w) in filtered_ta_waits.iter().enumerate() {
            let bar_off = TIER3_EXT_BARRIER_BASE + i * v27_2_render::OWN_BARRIER_SIZE;
            let bar_sl = &mut ta_cmd_sl[bar_off..bar_off + v27_2_render::OWN_BARRIER_SIZE];
            bar_sl.fill(0);
            v27_2_render::encode_barrier(
                bar_sl,
                ta_wait_vas[i],
                (w.stamp as u32) << 8,
                w.event_slot,
                ta_stamp,
            )
            .map_err(|_| EINVAL)?;
            ta_ptrs[ta_len] = ta_cmd_va + bar_off as u64;
            ta_len += 1;
        }
        if pb_op.is_some() {
            ta_ptrs[ta_len] = ta_cmd_va + v27_2_render::INITBUF_AT as u64;
            ta_len += 1;
        }
        ta_ptrs[ta_len] = ta_cmd_va;
        ta_len += 1;

        let mut fs_len = 0usize;
        for (i, w) in filtered_fs_waits.iter().enumerate() {
            let bar_off = TIER3_EXT_BARRIER_BASE + i * v27_2_render::OWN_BARRIER_SIZE;
            let bar_sl = &mut fs_cmd_sl[bar_off..bar_off + v27_2_render::OWN_BARRIER_SIZE];
            bar_sl.fill(0);
            v27_2_render::encode_barrier(
                bar_sl,
                fs_wait_vas[i],
                (w.stamp as u32) << 8,
                w.event_slot,
                fs_stamp,
            )
            .map_err(|_| EINVAL)?;
            fs_ptrs[fs_len] = fs_cmd_va + bar_off as u64;
            fs_len += 1;
        }
        if need_fs_barrier {
            fs_ptrs[fs_len] = fs_cmd_va + v27_2_render::FS_BARRIER_AT as u64;
            fs_len += 1;
        }
        fs_ptrs[fs_len] = fs_cmd_va + v27_2_render::OWN_BARRIER_AT as u64;
        fs_len += 1;
        fs_ptrs[fs_len] = fs_cmd_va;
        fs_len += 1;

        v27_2_render::encode_vertex(
            ta_cmd_sl,
            ta_stream_sl,
            &ta_common,
            &ta_qinfo,
            self.tiler_state_va,
            &params,
            &prep_r,
            fs_stamp,
            fs_qinfo.slot,
            [0; 2],
            &v27_2_render::EMPTY_ATTACHMENTS,
        )
        .map_err(|_| EINVAL)?;
        if let Some((prev_va, prev_stamp, prev_slot)) = prev_fs_barrier {
            v27_2_render::encode_barrier(
                &mut fs_cmd_sl[v27_2_render::FS_BARRIER_AT..],
                prev_va,
                prev_stamp,
                prev_slot,
                fs_stamp,
            )
            .map_err(|_| EINVAL)?;
        }
        v27_2_render::encode_own_barrier(
            &mut fs_cmd_sl[v27_2_render::OWN_BARRIER_AT..],
            &ta_qinfo,
            ta_stamp,
            fs_stamp,
        )
        .map_err(|_| EINVAL)?;
        v27_2_render::encode_fragment(
            fs_cmd_sl,
            fs_stream_sl,
            &fs_common,
            &fs_qinfo,
            self.frag_state_va,
            &params,
            &prep_r,
            [0; 2],
            &att,
        )
        .map_err(|_| EINVAL)?;

        Ok((ta_len, fs_len))
    }

    /// Submit one decoded UAPI render command (TA + 3D pair) asynchronously on Tier 3 27.2.
    /// Up to `RENDER_PASS_SLOTS` scenes pipeline concurrently on the same VM; signals the
    /// returned `Fence` via `render_slot` from the firmware event IRQ.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn submit_render(
        &self,
        uapi_prio: u8,
        vm: &Arc<Vm>,
        usc_exec_base: u64,
        decoded: &DecodedCmd,
        ts_node: &mut Option<KBox<TsDropNode>>,
        pending_db: &mut u16,
        allow_expand: bool,
        ta_waits: &Tier3HwWaits,
        fs_waits: &Tier3HwWaits,
    ) -> Result<Tier3Submit> {
        match tier3_submit_gate(
            self.healthy.load(Ordering::Acquire),
            self.recovering.load(Ordering::Acquire),
        ) {
            Tier3SubmitGate::Unhealthy => return Err(ENODEV),
            Tier3SubmitGate::Retry => return Ok(Tier3Submit::Retry),
            Tier3SubmitGate::Allow => {}
        }
        let vm_asid = vm.asid();
        let vm_uid = vm.uid();
        let r = &decoded.render;
        let mapped_flags = map_uapi_render_flags(r.render_flags);
        let family = gpu_family_for_chip(self.soc);
        let cluster_cfg = self.soc.clustering;
        let mut eff_clusters = v27_2_tiling::effective_clusters(
            self.topo.num_clusters_total,
            mapped_flags,
            cluster_cfg.is_none(),
        );
        let t_in = TilingInput {
            flags: mapped_flags,
            width: r.width_px as u16,
            height: r.height_px as u16,
            layers: r.layers,
            utile_width: u16::from(r.utile_width_px),
            utile_height: u16::from(r.utile_height_px),
            ppp_ctrl: r.ppp_ctrl as u32,
            vertex_helper_cfg: decoded.helpers[0].config,
        };
        let preempt3 = if self.layout.wide_core_mask { 0x40 } else { 0x20 };
        let mut t_out =
            v27_2_tiling::compute_tiling_params(&t_in, eff_clusters, family).map_err(|_| EINVAL)?;
        let mut scratch_layout = SceneScratchLayout::compute(
            &t_out,
            eff_clusters as usize,
            [0x540, 0x280, preempt3],
            if eff_clusters > 1 {
                cluster_cfg.as_ref()
            } else {
                None
            },
        )
        .map_err(|_| EINVAL)?;
        if eff_clusters > 1
            && (scratch_layout.cluster_tilemaps_bytes > RENDER_CLUSTER_TILEMAPS_BYTES
                || scratch_layout.cluster_meta_bytes > RENDER_CLUSTER_META_BYTES
                || scratch_layout.tpc_bytes > 0x10_0000)
        {
            eff_clusters = 1;
            t_out = v27_2_tiling::compute_tiling_params(&t_in, 1, family).map_err(|_| EINVAL)?;
            scratch_layout = SceneScratchLayout::compute(&t_out, 1, [0x540, 0x280, preempt3], None)
                .map_err(|_| EINVAL)?;
        }

        let multi_cluster = self.topo.num_clusters_total > 1 && cluster_cfg.is_some();
        let need_large_tpc = scratch_layout.tpc_bytes > RENDER_TPC_BYTES;
        let need_large_tilemap = scratch_layout.tvb_tilemap_bytes > RENDER_TILEMAP_BYTES;
        if scratch_layout.user_buffer_bytes > RENDER_SCENE_HEAPMETA_OFF
            || RENDER_SCENE_HEAPMETA_OFF + scratch_layout.tvb_heapmeta_bytes
                > RENDER_SCENE_PREEMPT_OFF
            || RENDER_SCENE_PREEMPT_OFF + scratch_layout.preempt_total_bytes
                > RENDER_SCENE_SCRATCH_BYTES
            || scratch_layout.tpc_bytes > RENDER_LARGE_TPC_MAX_BYTES
            || scratch_layout.tvb_tilemap_bytes > RENDER_LARGE_TILEMAP_MAX_BYTES
            || (eff_clusters > 1
                && (!multi_cluster
                    || scratch_layout.cluster_tilemaps_bytes > RENDER_CLUSTER_TILEMAPS_BYTES
                    || scratch_layout.cluster_meta_bytes > RENDER_CLUSTER_META_BYTES))
        {
            return Err(ENOMEM);
        }

        let scratch_epoch =
            vm.ensure_tier3_render_scratch(multi_cluster, &self.render_recovery_epoch)?;

        let mut prep = self.render_slot.prepare_with_flags(false, GFP_KERNEL)?;
        self.drain_retired_ts();

        let mut s = self.submit.lock();
        match tier3_submit_gate(
            self.healthy.load(Ordering::Acquire),
            self.recovering.load(Ordering::Acquire),
        ) {
            Tier3SubmitGate::Unhealthy => return Err(ENODEV),
            Tier3SubmitGate::Retry => return Ok(Tier3Submit::Retry),
            Tier3SubmitGate::Allow => {}
        }
        // Abort advances the epoch under this lock. Reprepare outside it
        // if the scratch we acquired belongs to the previous generation.
        if scratch_epoch != self.render_recovery_epoch.load(Ordering::Relaxed) {
            return Ok(Tier3Submit::Retry);
        }
        self.reap_retired_locked(&mut s);

        let render_group = tier3_render_group(uapi_prio);
        let ta_qi = tier3_ta_idx_for_group(render_group);
        let (fs_start, fs_end) = tier3_fs_group_range(render_group);
        let ta_ring = v27_2_tx_ring(render_group, 0);
        let fs_ring = v27_2_tx_ring(render_group, 1);

        let mut g3_in_flight = false;
        if render_group == TIER3_PRIO_MEDIUM {
            let (g3_start, g3_end) = tier3_comp_group_range(TIER3_PRIO_LOW);
            let mut g3_progressed = false;
            let mut oldest_g3 = None;
            for (i, qi) in (g3_start..g3_end).enumerate() {
                let ret = self.comp_slots[qi].retired_lockless();
                if ret > s.g3_retired_snapshot[i] {
                    s.g3_retired_snapshot[i] = ret;
                    g3_progressed = true;
                }
                if self.comp_slots[qi].in_flight() != 0 {
                    g3_in_flight = true;
                    if oldest_g3.is_none() {
                        oldest_g3 = self.comp_slots[qi].oldest_pending();
                    }
                }
            }
            let now = crate::fence::now_ns();
            if !g3_in_flight {
                s.g2_renders_since_g3_progress = 0;
                s.g3_head_since_ns = None;
            } else if g3_progressed {
                s.g2_renders_since_g3_progress = 0;
                s.g3_head_since_ns = Some(now);
            } else {
                let since = *s.g3_head_since_ns.get_or_insert(now);
                if tier3_group3_starving(
                    true,
                    s.g2_renders_since_g3_progress,
                    now.saturating_sub(since),
                ) {
                    return Ok(oldest_g3.map_or(Tier3Submit::Retry, Tier3Submit::Wait));
                }
            }
        }

        let dm_drained = s.ta_queues.iter().all(|q| q.retired_cursor() == q.head)
            && s.fs_queues.iter().all(|q| q.retired_cursor() == q.head);
        if s.render.last_vm_uid != vm_uid {
            if tier3_vm_switch_blocked(
                s.render.last_vm_uid,
                vm_uid,
                s.render.active_scenes,
                dm_drained,
            ) {
                s.render.handover.note_waiting(vm_uid);
                return Ok(self
                    .render_slot
                    .latest_pending()
                    .map_or(Tier3Submit::Retry, Tier3Submit::Wait));
            }
            if !s.render.handover.is_empty() {
                let render_idle = s.render.active_scenes == 0 && dm_drained;
                if s.render
                    .handover
                    .should_yield(vm_uid, render_idle, crate::fence::now_ns())
                {
                    return Ok(self
                        .render_slot
                        .latest_pending()
                        .map_or(Tier3Submit::Retry, Tier3Submit::Wait));
                }
            }
        } else if !s.render.handover.is_empty() {
            let render_idle = s.render.active_scenes == 0 && dm_drained;
            if s.render
                .handover
                .should_yield(vm_uid, render_idle, crate::fence::now_ns())
            {
                return Ok(self
                    .render_slot
                    .latest_pending()
                    .map_or(Tier3Submit::Retry, Tier3Submit::Wait));
            }
        }
        if (need_large_tpc || need_large_tilemap) && s.render.active_scenes != 0 {
            return Ok(self
                .render_slot
                .latest_pending()
                .map_or(Tier3Submit::Retry, Tier3Submit::Wait));
        }

        let fs_busy = |s: &Tier3SubmitInner, qi: usize| {
            s.render
                .slot_state
                .iter()
                .any(|st| matches!(st, RenderSlotState::InFlight { fs_qi, .. } if *fs_qi == qi))
                || s.fs_queues[qi].retired_cursor() != s.fs_queues[qi].head
        };
        let mapped = vm
            .tier3_render_mapped_slots()
            .clamp(RENDER_PASS_SLOTS_BASE, RENDER_PASS_SLOTS);
        let start = s.render.next_buf % mapped;
        let mut bidx = None;
        for i in 0..mapped {
            let idx = (start + i) % mapped;
            if matches!(s.render.slot_state[idx], RenderSlotState::Free)
                && (render_group != TIER3_PRIO_MEDIUM || !fs_busy(&s, idx))
            {
                bidx = Some(idx);
                break;
            }
        }
        if bidx.is_none() && render_group == TIER3_PRIO_MEDIUM {
            for i in 0..mapped {
                let idx = (start + i) % mapped;
                if matches!(s.render.slot_state[idx], RenderSlotState::Free) {
                    bidx = Some(idx);
                    break;
                }
            }
        }
        let Some(bidx) = bidx else {
            if allow_expand && mapped < RENDER_PASS_SLOTS {
                return Ok(Tier3Submit::ExpandRenderScratch);
            }
            return Ok(self
                .render_slot
                .oldest_pending()
                .map_or(Tier3Submit::Retry, Tier3Submit::Wait));
        };
        let fs_qi = if render_group == TIER3_PRIO_MEDIUM && !fs_busy(&s, bidx) {
            Some(bidx)
        } else {
            let g_len = fs_end - fs_start;
            let fs_off = start % g_len;
            (0..g_len)
                .map(|i| fs_start + ((fs_off + i) % g_len))
                .find(|&qi| !fs_busy(&s, qi))
        };
        let Some(fs_qi) = fs_qi else {
            return Ok(self
                .render_slot
                .oldest_pending()
                .map_or(Tier3Submit::Retry, Tier3Submit::Wait));
        };

        const TIER3_RECORDS_LATE_TIMEOUT_MS: i64 = 5000;
        let cmd_start = s.render.next_cmd_slot;
        let mut cidx = None;
        let mut free_cmd = 0usize;
        let mut render_busy = false;
        let mut render_unacked = false;
        for st in s.render.cmd_state.iter() {
            match st {
                RenderCmdSlotState::InFlight { .. } => render_busy = true,
                RenderCmdSlotState::Unacked => render_unacked = true,
                RenderCmdSlotState::Free => {}
            }
        }
        for i in 0..RENDER_CMD_SLOTS {
            let idx = (cmd_start + i) % RENDER_CMD_SLOTS;
            if s.render.cmd_state[idx] != RenderCmdSlotState::Free {
                continue;
            }
            let pub_s = s.render.cmd_pub_side[idx];
            let spare_s = render_spare_side(pub_s);
            let (Some(pub_off), Some(spare_off)) = (
                render_cmd_offsets(idx, pub_s),
                render_cmd_offsets(idx, spare_s),
            ) else {
                continue;
            };
            shim::dsb_ld();
            // SAFETY: offsets lie within `cmd_pool.tracking` / `cmd_pool.cursors`.
            let (pub_ta_trk, pub_fs_trk, spare_ta_trk, spare_fs_trk) = unsafe {
                (
                    s.render.cmd_pool.tracking.cpu.add(pub_off.ta_tracking),
                    s.render.cmd_pool.tracking.cpu.add(pub_off.fs_tracking),
                    s.render.cmd_pool.tracking.cpu.add(spare_off.ta_tracking),
                    s.render.cmd_pool.tracking.cpu.add(spare_off.fs_tracking),
                )
            };
            let pub_ta_reg = rd32_vol(pub_ta_trk, 0x94);
            let pub_fs_reg = rd32_vol(pub_fs_trk, 0x94);
            let spare_ta_reg = rd32_vol(spare_ta_trk, 0x94);
            let spare_fs_reg = rd32_vol(spare_fs_trk, 0x94);
            if !tier3_render_slot_unlinked(pub_ta_reg, pub_fs_reg, spare_ta_reg, spare_fs_reg) {
                if pub_ta_reg != 0 || pub_fs_reg != 0 {
                    // SAFETY: offsets lie within `cmd_pool.cursors`.
                    unsafe {
                        let _ = Self::try_reap_tracking_pair(
                            pub_ta_trk,
                            s.render.cmd_pool.cursors.cpu.add(pub_off.ta_cursor),
                        );
                        let _ = Self::try_reap_tracking_pair(
                            pub_fs_trk,
                            s.render.cmd_pool.cursors.cpu.add(pub_off.fs_cursor),
                        );
                    }
                }
                if spare_ta_reg != 0 || spare_fs_reg != 0 {
                    // SAFETY: offsets lie within `cmd_pool.cursors`.
                    unsafe {
                        let _ = Self::try_reap_tracking_pair(
                            spare_ta_trk,
                            s.render.cmd_pool.cursors.cpu.add(spare_off.ta_cursor),
                        );
                        let _ = Self::try_reap_tracking_pair(
                            spare_fs_trk,
                            s.render.cmd_pool.cursors.cpu.add(spare_off.fs_cursor),
                        );
                    }
                }
                continue;
            }
            if cidx.is_none() {
                cidx = Some(idx);
            }
            free_cmd += 1;
            if free_cmd > 1 {
                break;
            }
        }
        let cidx = match v27_2_abi::pool_admission(free_cmd, 1, render_busy || render_unacked) {
            v27_2_abi::PoolAdmission::Take => {
                s.render.records_late_since = None;
                cidx
            }
            v27_2_abi::PoolAdmission::Settle if render_busy => {
                s.render.records_late_since = None;
                return Ok(self
                    .render_slot
                    .oldest_pending()
                    .map_or(Tier3Submit::Retry, Tier3Submit::Wait));
            }
            v27_2_abi::PoolAdmission::Settle => {
                let expired = match s.render.records_late_since {
                    None => {
                        s.render.records_late_since = Some(Instant::<Monotonic>::now());
                        false
                    }
                    Some(since) => {
                        since.elapsed() >= Delta::from_millis(TIER3_RECORDS_LATE_TIMEOUT_MS)
                    }
                };
                if !expired {
                    return Ok(Tier3Submit::Retry);
                }
                if !self.raw_dev.is_null() {
                    // SAFETY: `raw_dev` is live for the lifetime of `Tier3Runtime`.
                    let dev: &kernel::device::Device =
                        unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                    dev_warn!(
                        dev,
                        "Tier 3 render pool records late; using last free command slot\n",
                    );
                }
                s.render.records_late_since = None;
                cidx
            }
            v27_2_abi::PoolAdmission::Unlink => {
                s.render.records_late_since = None;
                None
            }
        };
        let Some(cidx) = cidx else {
            if let Some(f) = self.render_slot.oldest_pending() {
                return Ok(Tier3Submit::Wait(f));
            }
            for g in TIER3_PRIO_GROUPS {
                let (fs_s, fs_e) = tier3_fs_group_range(g);
                if s.fs_queues[fs_s..fs_e].iter().any(|q| q.announced) {
                    let _ = self.send_doorbell(v27_2_tx_doorbell(g, 1));
                }
            }
            for g in TIER3_PRIO_GROUPS {
                let ti = tier3_ta_idx_for_group(g);
                if s.ta_queues[ti].announced {
                    let _ = self.send_doorbell(v27_2_tx_doorbell(g, 0));
                }
            }
            return Ok(Tier3Submit::Retry);
        };

        let prev_fs = s.render.last_fs;
        let need_fs_barrier = tier3_render_needs_fs_barrier(
            r.frag_prior_render,
            s.render.active_scenes,
            prev_fs.map(|(_, st, _)| st),
        );
        let cur_gen = self.source_gen();
        if (!ta_waits.is_empty() && (ta_waits.gen() != cur_gen || self.any_wait_aborted(ta_waits)))
            || (!fs_waits.is_empty()
                && (fs_waits.gen() != cur_gen || self.any_wait_aborted(fs_waits)))
        {
            return Ok(Tier3Submit::Retry);
        }
        let (filtered_ta_waits, n_ta_waits) = filter_tier3_hw_waits(
            ta_waits.as_slice(),
            s.ta_queues[ta_qi].event_slot,
            |ev, st| self.is_wait_retired(ev, st),
        );
        let (mut filtered_fs_waits, mut n_fs_waits) = filter_tier3_hw_waits(
            fs_waits.as_slice(),
            s.fs_queues[fs_qi].event_slot,
            |ev, st| self.is_wait_retired(ev, st),
        );
        if let Some((prev_qi, _, prev_covers_prior)) = prev_fs.filter(|_| need_fs_barrier) {
            if !prev_covers_prior {
                let mut active = [(0usize, 0u64); RENDER_PASS_SLOTS];
                let mut n_active = 0usize;
                for slot_st in s.render.slot_state.iter() {
                    if let RenderSlotState::InFlight {
                        fs_qi: active_fs_qi,
                        q_stamp,
                        ..
                    } = *slot_st
                    {
                        active[n_active] = (active_fs_qi, q_stamp);
                        n_active += 1;
                    }
                }
                if tier3_collect_uncovered_fs_waits(
                    prev_qi,
                    prev_covers_prior,
                    &active[..n_active],
                    &mut filtered_fs_waits,
                    &mut n_fs_waits,
                )
                .is_err()
                {
                    return Ok(self
                        .render_slot
                        .oldest_pending()
                        .map_or(Tier3Submit::Retry, Tier3Submit::Wait));
                }
            }
        }
        let this_covers_prior = s.render.active_scenes == 0 || need_fs_barrier;
        let ta_need_cmds = (n_ta_waits + 2) as u32;
        let fs_cmds_needed = (n_fs_waits + 2 + usize::from(need_fs_barrier)) as u32;

        if !self.tx_ring_has_space(fs_ring)
            || !s.fs_queues[fs_qi].can_push(fs_cmds_needed)
            || !self.tx_ring_has_space(ta_ring)
            || !s.ta_queues[ta_qi].can_push(ta_need_cmds)
            || self.render_slot.in_flight() >= RENDER_PASS_SLOTS
        {
            return Ok(self
                .render_slot
                .oldest_pending()
                .map_or(Tier3Submit::Retry, Tier3Submit::Wait));
        }

        if let Err(e) = s.render.ensure_tvb_mapped(vm) {
            s.render.handover.remove(vm_uid);
            return Err(e);
        }
        if need_large_tpc || need_large_tilemap {
            if let Err(e) = vm.ensure_tier3_large_render_scratch(
                if need_large_tpc {
                    scratch_layout.tpc_bytes
                } else {
                    0
                },
                if need_large_tilemap {
                    scratch_layout.tvb_tilemap_bytes
                } else {
                    0
                },
            ) {
                s.render.handover.remove(vm_uid);
                return Err(e);
            }
        }
        let prev_active_vm = s.render.active_render_vm.is_some();
        if !prev_active_vm {
            s.render.active_render_vm = Some(vm.clone());
        }
        shim::dsb_ld();
        let max_pages_used =
            rd32_vol(s.render.pb.stats.cpu, v27_2_buffer::PB_STATS_MAX_PAGES_OFF) as usize;
        let stats_want = v27_2_buffer::stats_target_blocks(
            max_pages_used,
            s.render.allocated_blocks as usize,
            PB_MAX_BLOCKS_NOMEMLESS,
        )
        .map_or(0, |w| w as u32);
        let need_blocks = (t_out.min_tvb_blocks as u32).max(stats_want);
        if need_blocks > s.render.allocated_blocks {
            let extra = need_blocks - s.render.allocated_blocks;
            if s.render.grow_blocks(self.raw_dev, extra, false) {
                if stats_want > 0 {
                    let _ = v27_2_buffer::init_pb_stats(slice_mut(&s.render.pb.stats));
                    shim::dsb_sy();
                }
            } else if (t_out.min_tvb_blocks as u32) > s.render.allocated_blocks {
                if !prev_active_vm {
                    s.render.active_render_vm = None;
                }
                s.render.handover.remove(vm_uid);
                return Err(ENOMEM);
            }
        }

        let (tok, rebind_slot, acquired_tok) = if s.render.active_scenes == 0 {
            let prev_tok = s.render.pb_token;
            let Some((tok, rebind)) = s.render.pb_slots.acquire(prev_tok) else {
                if !prev_active_vm {
                    s.render.active_render_vm = None;
                }
                s.render.handover.remove(vm_uid);
                return Err(EBUSY);
            };
            (tok, rebind, true)
        } else {
            let Some(tok) = s.render.pb_token else {
                s.render.handover.remove(vm_uid);
                return Err(EIO);
            };
            (tok, false, false)
        };

        let spare = render_spare_side(s.render.cmd_pub_side[cidx]);
        let Some(off) = render_cmd_offsets(cidx, spare) else {
            if acquired_tok {
                s.render.pb_slots.release(tok);
            }
            if !prev_active_vm {
                s.render.active_render_vm = None;
            }
            s.render.handover.remove(vm_uid);
            return Err(EIO);
        };
        slice_mut(&s.render.cmd_pool.stamps)[off.ta_stamps..off.ta_stamps + 16].fill(0);
        slice_mut(&s.render.cmd_pool.stamps)[off.fs_stamps..off.fs_stamps + 16].fill(0);
        // SAFETY: `off.{ta,fs}_stamps` lie within `cmd_pool.stamps`.
        let ta_ts_cpu = unsafe { s.render.cmd_pool.stamps.cpu.add(off.ta_stamps) };
        // SAFETY: as above.
        let fs_ts_cpu = unsafe { s.render.cmd_pool.stamps.cpu.add(off.fs_stamps) };
        let (fence, fs_stamp_val) = match self.render_slot.push_full(
            &mut prep,
            ts_node.take(),
            FwTimes::Tier3Render(ta_ts_cpu.cast_const(), fs_ts_cpu.cast_const()),
        ) {
            Ok(v) => v,
            Err(e) => {
                if acquired_tok {
                    s.render.pb_slots.release(tok);
                }
                if !prev_active_vm {
                    s.render.active_render_vm = None;
                }
                s.render.handover.remove(vm_uid);
                return Err(e);
            }
        };

        let submit_res: Result<(u64, u32)> = (|| {
            let prev_vm_uid = s.render.last_vm_uid;
            let vm_changed = prev_vm_uid != vm_uid;
            s.render.last_vm_uid = vm_uid;
            s.render.pb_token = Some(tok);
            let pb_op = v27_2_buffer::plan_buffer_op(
                s.render.pb_initialized && !rebind_slot && !vm_changed,
                s.render.published_blocks,
                s.render.allocated_blocks,
            );
            if matches!(pb_op, Some(v27_2_render::BufferOp::Rebuild)) {
                slice_mut(&s.render.pb.pb_info).fill(0);
                let pb_params = v27_2_buffer::build_pb_info_params(
                    tok.slot,
                    s.render.pb.page_list.gpu_va,
                    s.render.pb.block_list.gpu_va,
                    s.render.pb.block_ctl.gpu_va,
                    s.render.pb.counter.gpu_va,
                );
                v27_2_render::encode_pb_info(
                    slice_mut(&s.render.pb.pb_info),
                    &self.layout.render,
                    &pb_params,
                )
                .map_err(|_| EINVAL)?;
            }

            let (ta_stamp_val, ta_stamp_wire) = s.ta_queues[ta_qi].next_stamp_pair();
            let (q_stamp_val, q_stamp_wire) = s.fs_queues[fs_qi].next_stamp_pair();
            let mut ta_ptrs = [0u64; TIER3_MAX_EXT_BARRIERS + 2];
            let mut fs_ptrs = [0u64; TIER3_MAX_EXT_BARRIERS + 3];
            let (ta_len, fs_len) = self.encode_render_records(
                &mut s,
                decoded,
                &off,
                bidx,
                ta_qi,
                fs_qi,
                vm_asid,
                usc_exec_base,
                family,
                eff_clusters,
                mapped_flags,
                &t_out,
                &scratch_layout,
                pb_op,
                tok.slot,
                prev_fs.map(|(qi, st, _)| (qi, st)),
                need_fs_barrier,
                ta_stamp_wire,
                q_stamp_wire,
                &filtered_ta_waits[..n_ta_waits],
                &filtered_fs_waits[..n_fs_waits],
                &mut ta_ptrs,
                &mut fs_ptrs,
            )?;
            shim::dsb_sy();

            /* Publish parameter counter before ringing doorbells. */
            s.render.counter_seq = s.render.counter_seq.wrapping_add(1);
            wr32_vol(s.render.pb.counter.cpu, 0, s.render.counter_seq);
            shim::dsb_sy();

            let ta_first = !s.ta_queues[ta_qi].announced;
            let (ta_head, ta_ord) = s.ta_queues[ta_qi].push_commands(&ta_ptrs[..ta_len])?;
            let fs_first = !s.fs_queues[fs_qi].announced;
            let (fs_head, fs_ord) = s.fs_queues[fs_qi].push_commands(&fs_ptrs[..fs_len])?;
            self.cursor_gate.lock().push_render_multi(
                fs_stamp_val,
                ta_stamp_val,
                ta_qi,
                fs_qi,
                q_stamp_val,
                ta_ord,
                fs_ord,
            );
            if let Err(e) = self.publish_tx_submission(
                fs_ring,
                1,
                s.fs_queues[fs_qi].queue.gpu_va,
                fs_head as u16,
                s.fs_queues[fs_qi].event_slot as u8,
                fs_first,
            ) {
                self.cursor_gate.lock().pop_back_render();
                return Err(e);
            }
            s.fs_queues[fs_qi].announced = true;

            if let Err(e) = self.publish_tx_submission(
                ta_ring,
                0,
                s.ta_queues[ta_qi].queue.gpu_va,
                ta_head as u16,
                s.ta_queues[ta_qi].event_slot as u8,
                ta_first,
            ) {
                self.cursor_gate.lock().pop_back_render();
                return Err(e);
            }
            s.ta_queues[ta_qi].announced = true;
            if pb_op.is_some() {
                s.render.pb_initialized = true;
                s.render.published_blocks = s.render.allocated_blocks;
            }
            if this_covers_prior {
                fence::export_source(
                    &fence,
                    FwSource {
                        qid: s.fs_queues[fs_qi].event_slot,
                        ts: q_stamp_val,
                        render: true,
                        vm: vm.id,
                        gen: cur_gen,
                        has_host_ts: self.render_slot.host_timestamps_pending(),
                    },
                );
            }
            Ok((q_stamp_val, q_stamp_wire))
        })();

        let (q_stamp_val, q_stamp_wire) = match submit_res {
            Ok(v) => v,
            Err(e) => {
                self.render_slot.rollback(fs_stamp_val, e);
                if acquired_tok {
                    s.render.pb_initialized = false;
                    s.render.active_render_vm = None;
                    s.render.pb_slots.release(tok);
                }
                s.render.handover.remove(vm_uid);
                return Err(e);
            }
        };

        s.render.handover.remove(vm_uid);
        s.render.cmd_pub_side[cidx] = spare;
        s.render.cmd_state[cidx] = RenderCmdSlotState::InFlight {
            fs_stamp: fs_stamp_val,
        };
        s.render.next_cmd_slot = (cidx + 1) % RENDER_CMD_SLOTS;
        s.render.slot_state[bidx] = RenderSlotState::InFlight {
            fs_stamp: fs_stamp_val,
            q_stamp: q_stamp_val,
            fs_qi,
            _vm: vm.clone(),
        };
        s.render.active_scenes += 1;
        s.render.last_fs = Some((fs_qi, q_stamp_wire, this_covers_prior));
        s.render.next_buf = (bidx + 1) % mapped;
        let db_bits = tier3_db_bit(render_group, 1) | tier3_db_bit(render_group, 0);
        s.render_db_pending |= db_bits;
        *pending_db |= db_bits;
        if g3_in_flight {
            s.g2_renders_since_g3_progress = s.g2_renders_since_g3_progress.saturating_add(1);
        }
        Ok(Tier3Submit::Submitted(fence))
    }

    /// Consume event-ring records up to and including the first `Fault` or `Timeout`, answering
    /// `Grow` and `ChannelError` requests. Never answers recovery itself, so the recovery drain
    /// can call it. The caller holds `event_lock`.
    #[inline(never)]
    fn answer_events(&self) -> Tier3EventPass {
        let st = &self.channels[2 * V27_2_CHAN_EVENT];
        let ring = &self.channels[2 * V27_2_CHAN_EVENT + 1];
        let mut blamed_mask = 0u32;
        let mut blamed_cursor = [0u32; TIER3_DM_QUEUES];
        let mut processed = 0u32;
        let mut need_recovery = false;
        let mut blocked = false;
        while processed < V27_2_RING_RECORDS {
            let next_ev = {
                let _ring_guard = self.event_ring_lock.lock();
                shim::dsb_ld();
                let cons = rd32_vol(st.cpu, 0x00);
                let prod = rd32_vol(st.cpu, 0x20);
                if cons == prod {
                    None
                } else {
                    let at = ((cons % V27_2_RING_RECORDS) as usize) * v27_2_root::V27_2_RX_BYTES;
                    let rec = &slice_ref(ring)[at..at + v27_2_root::V27_2_RX_BYTES];
                    let ev = v27_2_sched::decode_event_record(rec);
                    let consume_now = !matches!(
                        ev,
                        Some(DecodedEvent::Grow(_) | DecodedEvent::ChannelError { .. })
                    );
                    if consume_now {
                        let next_cons = (cons + 1) % V27_2_RING_RECORDS;
                        wr32_vol(st.cpu, 0x00, next_cons);
                        shim::dsb_sy();
                    }
                    Some((cons, ev))
                }
            };
            let Some((cons, ev)) = next_ev else {
                break;
            };
            if let Some(ev) = ev {
                match ev {
                    DecodedEvent::Notification(_) => {}
                    DecodedEvent::Grow(req) => {
                        if !self.devctl_ring_has_space() {
                            blocked = true;
                            break;
                        }
                        let granted = {
                            let mut s = self.submit.lock();
                            let rem = MAX_TVB_BLOCKS.saturating_sub(s.render.allocated_blocks);
                            let ok = rem > 0 && s.render.grow_blocks(self.raw_dev, rem.min(64), true);
                            if ok {
                                let _ = v27_2_buffer::init_pb_stats(slice_mut(&s.render.pb.stats));
                                shim::dsb_sy();
                            }
                            ok
                        };
                        let reply = req.reply(granted);
                        if self.send_devctl_record(&reply) == Err(EBUSY) {
                            blocked = true;
                            break;
                        }
                        let _ring_guard = self.event_ring_lock.lock();
                        let next_cons = (cons + 1) % V27_2_RING_RECORDS;
                        wr32_vol(st.cpu, 0x00, next_cons);
                        shim::dsb_sy();
                    }
                    DecodedEvent::ChannelError {
                        error_type,
                        pipe_type,
                        event_slot,
                        event_value,
                    } => {
                        if !self.devctl_ring_has_space() {
                            blocked = true;
                            break;
                        }
                        let comp_qi_opt = tier3_comp_queue_for_slot(event_slot);
                        let comp_qi = comp_qi_opt.unwrap_or(0);
                        let ta_qi_opt = tier3_ta_queue_for_slot(event_slot);
                        let ta_qi_log = ta_qi_opt.unwrap_or(0);
                        let fs_qi_opt = tier3_fs_queue_for_slot(event_slot);
                        let fs_qi_log = fs_qi_opt.unwrap_or(0);
                        let queue_va = {
                            let s = self.submit.lock();
                            match pipe_type {
                                0 => ta_qi_opt.map_or(0, |qi| s.ta_queues[qi].queue.gpu_va),
                                1 => fs_qi_opt.map_or(0, |qi| s.fs_queues[qi].queue.gpu_va),
                                2 => comp_qi_opt.map_or(0, |qi| s.compute_queues[qi].queue.gpu_va),
                                _ => 0,
                            }
                        };
                        let is_first_pass =
                            self.last_channel_err_cons.swap(cons, Ordering::AcqRel) != cons;
                        if !self.raw_dev.is_null() && is_first_pass {
                            // SAFETY: `raw_dev` is live.
                            let dev: &kernel::device::Device =
                                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                            if queue_va == 0 {
                                dev_warn!(
                                    dev,
                                    "Tier 3 ChannelError: unexpected pipe={} (err={} slot={} val={:#x}); no recovery reply sent\n",
                                    pipe_type,
                                    error_type,
                                    event_slot,
                                    event_value,
                                );
                            } else {
                                const CHANNEL_ERR_LOG_MIN_NS: u64 = 1_000_000_000;
                                let now = crate::fence::now_ns();
                                let prev = self.last_channel_err_ns.load(Ordering::Relaxed);
                                if prev == 0 || now.saturating_sub(prev) >= CHANNEL_ERR_LOG_MIN_NS {
                                    self.last_channel_err_ns.store(now, Ordering::Relaxed);
                                    let (finfo, faddr) = self.read_fault_regs();
                                    shim::dsb_ld();
                                    let phase =
                                        rd32_vol(self.control.cpu, self.layout.recovery_phase);
                                    let c_ret =
                                        rd32_vol(self.fs.comp_pos_cpu[comp_qi] as *mut u8, 0);
                                    let c_head =
                                        rd32_vol(self.fs.comp_pos_cpu[comp_qi] as *mut u8, 0x40);
                                    let ta_ret =
                                        rd32_vol(self.fs.ta_pos_cpu[ta_qi_log] as *mut u8, 0);
                                    let ta_head =
                                        rd32_vol(self.fs.ta_pos_cpu[ta_qi_log] as *mut u8, 0x40);
                                    let fs_ret = rd32_vol(self.fs.pos_cpu[fs_qi_log] as *mut u8, 0);
                                    let fs_head =
                                        rd32_vol(self.fs.pos_cpu[fs_qi_log] as *mut u8, 0x40);
                                    dev_err!(
                                        dev,
                                        "Tier 3 ChannelError: err={} pipe={} slot={} val={:#x} qva={:#x} phase={} fender={:?} fault_info={:#x?} fault_addr={:#x?} q=c:{}/{},ta:{}/{},fs:{}/{}\n",
                                        error_type,
                                        pipe_type,
                                        event_slot,
                                        event_value,
                                        queue_va,
                                        phase,
                                        self.fender_word(),
                                        finfo,
                                        faddr,
                                        c_ret,
                                        c_head,
                                        ta_ret,
                                        ta_head,
                                        fs_ret,
                                        fs_head,
                                    );
                                }
                            }
                        }
                        let err = if error_type == 1 { ETIMEDOUT } else { EIO };
                        let stamp_val = u64::from(event_value >> 8);
                        if pipe_type == 2 {
                            if let Some(comp_qi) = comp_qi_opt {
                                let target = self
                                    .cursor_gate
                                    .lock()
                                    .mark_compute_flight_failed(comp_qi, stamp_val)
                                    .unwrap_or(stamp_val);
                                let _ = self.comp_slots[comp_qi].mark_entry_failed(target, err);
                            }
                        } else if pipe_type == 1 {
                            if let Some(fs_qi) = fs_qi_opt {
                                let global_stamp = self
                                    .cursor_gate
                                    .lock()
                                    .mark_render_flight_failed(fs_qi, stamp_val);
                                if let Some(global_stamp) = global_stamp {
                                    let _ = self.render_slot.mark_entry_failed(global_stamp, err);
                                }
                            }
                        } else if pipe_type == 0 {
                            if let Some(ta_qi) = ta_qi_opt {
                                let render_stamp = self
                                    .cursor_gate
                                    .lock()
                                    .render_stamp_of_ta_q(ta_qi, stamp_val);
                                if let Some(render_stamp) = render_stamp {
                                    let _ = self.render_slot.mark_entry_failed(render_stamp, err);
                                }
                            }
                        }
                        self.recovery_gen.fetch_add(1, Ordering::AcqRel);
                        if queue_va != 0 {
                            let dm = match pipe_type {
                                0 => ta_qi_opt.map(|qi| TIER3_DM_TA + qi),
                                1 => fs_qi_opt.map(|qi| TIER3_DM_FS + qi),
                                _ => comp_qi_opt,
                            };
                            let cursors = self.retired_cursors();
                            let reply = v27_2_abi::encode_recover_channel(
                                pipe_type,
                                queue_va,
                                event_value,
                            );
                            if self.send_devctl_record(&reply) == Err(EBUSY) {
                                blocked = true;
                                break;
                            }
                            if let Some(dm) = dm {
                                blamed_mask |= 1u32 << dm;
                                blamed_cursor[dm] = cursors[dm];
                            }
                        }
                        let _ring_guard = self.event_ring_lock.lock();
                        let next_cons = (cons + 1) % V27_2_RING_RECORDS;
                        wr32_vol(st.cpu, 0x00, next_cons);
                        shim::dsb_sy();
                        self.last_channel_err_cons.store(u32::MAX, Ordering::Release);
                    }
                    DecodedEvent::Fault | DecodedEvent::Timeout { .. } => {
                        if !self.raw_dev.is_null() {
                            let (finfo, faddr) = self.read_fault_regs();
                            shim::dsb_ld();
                            let phase = rd32_vol(self.control.cpu, self.layout.recovery_phase);
                            let c_ret = rd32_vol(self.fs.comp_pos_cpu[0] as *mut u8, 0);
                            let c_head = rd32_vol(self.fs.comp_pos_cpu[0] as *mut u8, 0x40);
                            let snap_q = self.cursor_gate.lock().snapshot();
                            let ta_ret =
                                rd32_vol(self.fs.ta_pos_cpu[snap_q.ta_head_qi] as *mut u8, 0);
                            let ta_head =
                                rd32_vol(self.fs.ta_pos_cpu[snap_q.ta_head_qi] as *mut u8, 0x40);
                            let fs_qi = snap_q.fs_head_qi;
                            let fs_ret = rd32_vol(self.fs.pos_cpu[fs_qi] as *mut u8, 0);
                            let fs_head = rd32_vol(self.fs.pos_cpu[fs_qi] as *mut u8, 0x40);
                            let mut snap = [(0u32, 0u32); 4];
                            for (i, entry) in snap.iter_mut().enumerate() {
                                let off = self.layout.recovery_snapshot + 8 * i;
                                let flags = rd32_vol(self.control.cpu, off);
                                if (flags & 1) == 0 {
                                    break;
                                }
                                let target = rd32_vol(self.control.cpu, off + 4);
                                *entry = (flags, target);
                            }
                            // SAFETY: `raw_dev` is live.
                            let dev: &kernel::device::Device =
                                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                            dev_err!(
                                dev,
                                "Tier 3 fw event: {:?} phase={} rec={} fender={:?} fault_info={:#x?} fault_addr={:#x?} q=c:{}/{},ta:{}/{},fs:{}/{} snap={:#x?}\n",
                                ev,
                                phase,
                                self.recovery_gen.load(Ordering::Acquire),
                                self.fender_word(),
                                finfo,
                                faddr,
                                c_ret,
                                c_head,
                                ta_ret,
                                ta_head,
                                fs_ret,
                                fs_head,
                                snap,
                            );
                        }
                        need_recovery = true;
                        break;
                    }
                }
            }
            processed += 1;
        }
        Tier3EventPass {
            need_recovery,
            blocked,
            blamed_mask,
            blamed_cursor,
        }
    }

    /// Service incoming RX event records (Stamp, TVB Grow, Fault, Timeout), reap retired
    /// flights, and drain telemetry rings so firmware rings never fill.
    ///
    /// Coordinates event-ring consumption with `drain_event_notifications_hardirq()` via
    /// `event_ring_lock` (always dropped before sleeping calls) and routes every slot
    /// retirement through `retire(comp_stamp, render_stamp)` so `Firmware` updates feed,
    /// `active_slots`, PMP busy state, and `progress_notify()`. A recovery drain gives up once
    /// `live()` is false.
    #[inline(never)]
    pub(crate) fn service_events(
        &self,
        mut retire: impl FnMut([u64; COMP_QUEUES], u64) -> u32,
        live: impl Fn() -> bool,
    ) -> bool {
        let _ev_guard = self.event_lock.lock();
        let st = &self.channels[2 * V27_2_CHAN_EVENT];
        let Tier3EventPass {
            need_recovery,
            mut blocked,
            blamed_mask,
            blamed_cursor,
        } = self.answer_events();
        /* Always consume event ring records and drain telemetry BEFORE answering recovery,
         * matching drm/asahi's consume_event() + drain() ordering. */
        self.drain_telemetry_rings();
        if need_recovery || self.recovery_phase_open() {
            self.answer_recovery_if_open(need_recovery, blamed_mask, &blamed_cursor, live);
            // The drain retried a blocked request. Look again at whatever is left.
            blocked = false;
        }

        // Sampling a cursor can consume the last flight. Always deliver the stamps
        // from that sample before deciding whether to wait or requeue. Advancing
        // the retired cursor alone does not generate another notification.
        let mut delivered = None;
        let mut sample = || {
            let (cs, comp_pending) = self.completed_compute_stamps();
            let (rs, render_pending) = self.completed_render_stamp();
            if delivered != Some((cs, rs)) {
                // An IRQ may have retired these stamps already. Its count
                // cannot tell us whether the next flight is still pending.
                let _ = retire(cs, rs);
                delivered = Some((cs, rs));
            }
            (comp_pending, render_pending)
        };
        let (mut comp_pending, mut render_pending) = sample();
        if comp_pending || render_pending {
            let ep_start = Instant::<Monotonic>::now();
            while self.healthy.load(Ordering::Acquire)
                && ep_start.elapsed() < Delta::from_micros(TIER3_EPILOGUE_WAIT_US)
            {
                let has_event = {
                    let _ring_guard = self.event_ring_lock.lock();
                    shim::dsb_ld();
                    rd32_vol(st.cpu, 0x20) != rd32_vol(st.cpu, 0x00)
                };
                if has_event || self.recovery_phase_open() {
                    break;
                }
                fsleep(Delta::from_micros(20));
                (comp_pending, render_pending) = sample();
                if !comp_pending && !render_pending {
                    break;
                }
            }
        }
        {
            let mut s = self.submit.lock();
            self.reap_retired_locked(&mut s);
        }
        self.drain_retired_ts();
        self.drain_telemetry_rings();
        let ring_more = {
            let _ring_guard = self.event_ring_lock.lock();
            shim::dsb_ld();
            rd32_vol(st.cpu, 0x20) != rd32_vol(st.cpu, 0x00)
        };
        if blocked || ring_more {
            return !blocked;
        }
        // A stopped DM can leave its stamp ahead of its cursor indefinitely.
        // Limit self-requeues to the existing progress window for each queue.
        // New IRQs and the recovery path can still service both queues.
        if !(comp_pending || render_pending) || !self.healthy.load(Ordering::Acquire) {
            return false;
        }
        let timeout_ms = crate::module_parameters::hang_timeout_ms.value().max(1);
        let timeout_ns = u64::from(timeout_ms) * 1_000_000;
        let now = crate::fence::now_ns();
        let recent = |slot: &StampSlot| {
            slot.progress_since()
                .is_some_and(|since| now.saturating_sub(since) < timeout_ns)
        };
        (comp_pending && self.comp_slots.iter().any(|s| recent(s)))
            || (render_pending && recent(&self.render_slot))
    }

    fn read_recovery_gen(&self) -> u64 {
        shim::dsb_ld();
        let lo = rd32_vol(self.control.cpu, self.layout.recovery_generation);
        let hi = rd32_vol(self.control.cpu, self.layout.recovery_generation + 4);
        u64::from(lo) | (u64::from(hi) << 32)
    }

    fn all_dm_queues_drained(&self) -> bool {
        shim::dsb_ld();
        let drained = |pos_cpu: usize| {
            rd32_vol(pos_cpu as *mut u8, 0x00) == rd32_vol(pos_cpu as *mut u8, 0x40)
        };
        self.fs.comp_pos_cpu.iter().all(|&p| drained(p))
            && self.fs.ta_pos_cpu.iter().all(|&p| drained(p))
            && self.fs.pos_cpu.iter().all(|&p| drained(p))
    }

    /// Every DM queue's retired cursor.
    fn retired_cursors(&self) -> [u32; TIER3_DM_QUEUES] {
        shim::dsb_ld();
        core::array::from_fn(|dm| {
            let pos_cpu = if dm >= TIER3_DM_TA {
                self.fs.ta_pos_cpu[dm - TIER3_DM_TA]
            } else if dm >= TIER3_DM_FS {
                self.fs.pos_cpu[dm - TIER3_DM_FS]
            } else {
                self.fs.comp_pos_cpu[dm]
            };
            rd32_vol(pos_cpu as *mut u8, 0x00)
        })
    }

    /// The DM queue whose command a recovery snapshot entry blames for the stop. The snapshot
    /// lists all running work, so most entries name bystanders.
    fn blamed_dm_queue(&self, flags: u32, target: u32) -> Option<usize> {
        let detail = v27_2_abi::snapshot_detail(flags);
        if !detail.attributed {
            return None;
        }
        let dm = tier3_dm_queue_for_slot(detail.stamp_slot)?;
        let fw_stamp_cpu = if dm >= TIER3_DM_TA {
            self.fs.ta_fw_stamp_cpu[dm - TIER3_DM_TA]
        } else if dm >= TIER3_DM_FS {
            self.fs.fw_stamp_cpu[dm - TIER3_DM_FS]
        } else {
            self.fs.comp_user_stamp_cpu[dm]
        };
        // A command that completed after all does not hold its queue.
        let done = rd32_vol(fw_stamp_cpu as *mut u8, 0);
        (!Tier3CursorGate::covers(Self::decode_tier3_stamp(done), u64::from(target >> 8)))
            .then_some(dm)
    }

    /// `blamed_mask`/`blamed_cursor` hold the queues whose `ChannelError` was answered just before.
    #[inline(never)]
    fn answer_recovery_if_open(
        &self,
        mut wait_for_phase1: bool,
        blamed_mask: u32,
        blamed_cursor: &[u32; TIER3_DM_QUEUES],
        live: impl Fn() -> bool,
    ) {
        let began = Instant::<Monotonic>::now();
        let mut watch = Tier3DrainWatch::new(self.soc.compute_kill_ms(), self.retired_cursors());
        let blame_all = |watch: &mut Tier3DrainWatch, mut mask: u32, cursors: &[u32; TIER3_DM_QUEUES]| {
            let now = began.elapsed().as_millis();
            while mask != 0 {
                let dm = mask.trailing_zeros() as usize;
                mask &= mask - 1;
                watch.blame(now, dm, cursors[dm]);
            }
        };
        blame_all(&mut watch, blamed_mask, blamed_cursor);
        let mut answered_any = false;
        let mut gated = false;
        let mut failed = false;
        loop {
            let p1_start = Instant::<Monotonic>::now();
            let mut phase;
            loop {
                self.drain_telemetry_rings();
                shim::dsb_ld();
                phase = rd32_vol(self.control.cpu, self.layout.recovery_phase);
                if phase == 1 {
                    break;
                }
                if !wait_for_phase1 || p1_start.elapsed() >= Delta::from_millis(50) {
                    break;
                }
                fsleep(Delta::from_millis(1));
            }
            if phase != 1 {
                break;
            }
            wait_for_phase1 = false;
            if !gated {
                // Gate concurrent submissions and deferred doorbells under `submit` before
                // inspecting active state, zeroing TPC, or advancing phase 1 -> 2. Publish
                // any queued compute TX entries so firmware can drain them once phase 0 runs.
                let mut s = self.submit.lock();
                self.recovering.store(true, Ordering::Release);
                let _ = self.flush_pending_comp_tx_locked(&mut s, u16::MAX);
                s.render_db_pending = 0;
                gated = true;
            }
            let cursors = self.retired_cursors();
            if !watch.begin_round(cursors) {
                if !self.raw_dev.is_null() {
                    // SAFETY: `raw_dev` is live.
                    let dev: &kernel::device::Device =
                        unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                    dev_err!(
                        dev,
                        "Tier 3 recovery exceeded {} rounds without progress; marking unhealthy\n",
                        TIER3_MAX_RECOVERY_ROUNDS,
                    );
                }
                self.healthy.store(false, Ordering::Release);
                failed = true;
                break;
            }
            let generation = self.read_recovery_gen();
            self.retire_slots_if_ready();
            let mut tpc_zeroed = false;
            for i in 0..v27_2_abi::RECOVERY_SNAPSHOT_ENTRIES {
                let off = self.layout.recovery_snapshot + 8 * i;
                let flags = rd32_vol(self.control.cpu, off);
                if (flags & 1) == 0 {
                    break;
                }
                let target = rd32_vol(self.control.cpu, off + 4);
                if let Some(dm) = self.blamed_dm_queue(flags, target) {
                    watch.blame(began.elapsed().as_millis(), dm, cursors[dm]);
                }
                if v27_2_abi::stopped_tiler(flags) && !tpc_zeroed {
                    let active_vm = self.submit.lock().render.active_render_vm.clone();
                    if let Some(vm) = active_vm {
                        let _ = vm.zero_tier3_render_tpc();
                    }
                    tpc_zeroed = true;
                }
            }
            self.drain_telemetry_rings();
            wr32_vol(self.control.cpu, self.layout.recovery_phase, 2);
            shim::dsb_sy();
            let start = Instant::<Monotonic>::now();
            let mut kicked = false;
            let mut phase3_ok = false;
            loop {
                self.drain_telemetry_rings();
                shim::dsb_ld();
                let cur_phase = rd32_vol(self.control.cpu, self.layout.recovery_phase);
                if cur_phase == 3 && self.read_recovery_gen() == generation {
                    phase3_ok = true;
                    break;
                }
                if !kicked && start.elapsed() >= Delta::from_millis(TIER3_RECOVERY_HANDSHAKE_MS / 2)
                {
                    let _ = self.send_doorbell(V27_2_DEVCTL_KICK);
                    kicked = true;
                }
                if start.elapsed() >= Delta::from_millis(TIER3_RECOVERY_HANDSHAKE_MS) {
                    if !self.raw_dev.is_null() {
                        // SAFETY: `raw_dev` is live.
                        let dev: &kernel::device::Device =
                            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                        dev_err!(
                            dev,
                            "Tier 3 recovery phase 3 timeout (phase={} gen={}/{}); marking unhealthy\n",
                            cur_phase,
                            self.read_recovery_gen(),
                            generation,
                        );
                    }
                    self.healthy.store(false, Ordering::Release);
                    failed = true;
                    break;
                }
                fsleep(Delta::from_millis(1));
            }
            if !phase3_ok {
                break;
            }
            wr32_vol(self.control.cpu, self.layout.recovery_phase, 0);
            shim::dsb_sy();
            answered_any = true;
            if !self.raw_dev.is_null() {
                // SAFETY: `raw_dev` is live.
                let dev: &kernel::device::Device =
                    unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                dev_info!(
                    dev,
                    "Tier 3 recovery gen={} answered in {} ms\n",
                    generation,
                    start.elapsed().as_millis(),
                );
            }
            if !self.all_dm_queues_drained() {
                self.kick_undrained_queues_for_recovery();
            }
            watch.begin_drain(began.elapsed().as_millis());
            let outcome = loop {
                // The firmware may need an answer before a queue can drain.
                let events = self.answer_events();
                blame_all(&mut watch, events.blamed_mask, &events.blamed_cursor);
                // A further stop opens phase 1 shortly after its record.
                wait_for_phase1 |= events.need_recovery;
                self.drain_telemetry_rings();
                let sample = Tier3DrainSample {
                    cursors: self.retired_cursors(),
                    drained: self.all_dm_queues_drained(),
                    reopened: self.recovery_phase_open(),
                    live: live(),
                };
                if let Some(outcome) = watch.step(began.elapsed().as_millis(), &sample) {
                    break outcome;
                }
                fsleep(Delta::from_millis(1));
            };
            match outcome {
                Tier3RecoveryDrainOutcome::Reopened => continue,
                Tier3RecoveryDrainOutcome::Drained if wait_for_phase1 => continue,
                Tier3RecoveryDrainOutcome::Drained => break,
                Tier3RecoveryDrainOutcome::Stopped => {
                    self.healthy.store(false, Ordering::Release);
                    failed = true;
                    break;
                }
                Tier3RecoveryDrainOutcome::TimedOutUnhealthy => {
                    if !self.raw_dev.is_null() {
                        // SAFETY: `raw_dev` is live.
                        let dev: &kernel::device::Device =
                            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                        dev_err!(
                            dev,
                            "Tier 3 recovery drain timeout ({} ms, stopped commands on queues {:#x}) with undrained DM queues; marking unhealthy\n",
                            began.elapsed().as_millis(),
                            watch.blamed_mask(),
                        );
                    }
                    self.healthy.store(false, Ordering::Release);
                    failed = true;
                    break;
                }
            }
        }
        if gated || answered_any || failed {
            self.abort_in_flight(EIO);
        }
    }

    /// Hardirq-safe check for whether any telemetry ring (stats, log, or trace)
    /// has accumulated at least `TIER3_TELEM_DRAIN_THRESHOLD` unread records.
    pub(crate) fn telemetry_rings_need_drain(&self) -> bool {
        shim::dsb_ld();
        let needs = |chan_idx: usize, base: usize, records: u32| {
            let st = &self.channels[2 * chan_idx];
            let prod = rd32_vol(st.cpu, base + 0x20);
            let cons = rd32_vol(st.cpu, base);
            telemetry_ring_needs_drain(prod, cons, records, TIER3_TELEM_DRAIN_THRESHOLD)
        };
        if needs(V27_2_CHAN_STATS, 0, V27_2_RING_RECORDS)
            || needs(V27_2_CHAN_TRACE, 0, V27_2_TRACE_RECORDS)
        {
            return true;
        }
        for thread in 0..V27_2_LOG_THREADS {
            if needs(V27_2_CHAN_LOG, thread * 0x30, V27_2_RING_RECORDS) {
                return true;
            }
        }
        false
    }

    fn drain_telemetry_rings(&self) {
        let consume = |chan_idx: usize, base: usize, records: u32| {
            let st = &self.channels[2 * chan_idx];
            shim::dsb_ld();
            let prod = rd32_vol(st.cpu, base + 0x20);
            let cons = rd32_vol(st.cpu, base);
            if prod < records && cons != prod {
                wr32_vol(st.cpu, base, prod);
                shim::dsb_sy();
            }
        };
        consume(V27_2_CHAN_STATS, 0, V27_2_RING_RECORDS);
        for thread in 0..V27_2_LOG_THREADS {
            consume(V27_2_CHAN_LOG, thread * 0x30, V27_2_RING_RECORDS);
        }
        consume(V27_2_CHAN_TRACE, 0, V27_2_TRACE_RECORDS);
    }

    /// Called after the submission gate closes and the event worker is disabled.
    pub(crate) fn sleep_prepare(&self, crashed: &AtomicI32) -> Result {
        // Only transition an idle policy that firmware acknowledged.
        if !self.has_pwr_controller || !self.idle_off_allowed.load(Ordering::Acquire) {
            return Err(EBUSY);
        }
        self.wait_cond(2000, crashed, || {
            self.retire_slots_if_ready();
            self.comp_slots.iter().all(|s| s.in_flight() == 0)
                && self.render_slot.in_flight() == 0
                && self.all_dm_queues_drained()
        })?;
        let mut submit = self.submit.lock();
        if submit.auto_pm.is_uncertain() {
            return Err(EBUSY);
        }
        self.reap_retired_locked(&mut submit);
        self.wait_cond(500, crashed, || self.gpu_powered_off())?;
        shim::dsb_ld();
        if !self.healthy.load(Ordering::Acquire)
            || self.recovering.load(Ordering::Acquire)
            || crashed.load(Ordering::Acquire) != 0
            || rd32_vol(self.control.cpu, self.layout.recovery_phase) != 0
        {
            return Err(EBUSY);
        }
        let clear = submit
            .auto_pm
            .clear_for_transition(|| shim::set_auto_pm(self.raw_dev, false));
        if let Err(e) = clear {
            // A failed power transition leaves the hardware state uncertain.
            self.healthy.store(false, Ordering::Release);
            return Err(e);
        }
        Ok(())
    }

    /// A refusal before commit only needs the automatic power policy restored.
    pub(crate) fn sleep_complete(&self, restarted: bool, crashed: &AtomicI32) -> Result {
        if !self.healthy.load(Ordering::Acquire) || crashed.load(Ordering::Acquire) != 0 {
            return Err(EIO);
        }
        if restarted {
            self.set_idle_policy(false, crashed)?;
            self.idle_off_allowed.store(false, Ordering::Release);
            self.wait_cond(500, crashed, || self.gpu_powered())?;
            self.set_idle_policy(true, crashed)?;
            self.idle_off_allowed.store(true, Ordering::Release);
        }
        let mut submit = self.submit.lock();
        if submit.auto_pm.is_uncertain() {
            return Err(EIO);
        }
        submit.auto_pm.ensure_enabled(
            self.idle_off_allowed.load(Ordering::Acquire),
            || shim::set_auto_pm(self.raw_dev, true),
        );
        Ok(())
    }

    fn stop_asc_before_drop(
        rtk: *mut bindings::apple_rtkit,
        asc: &IoRegion,
        try_poweroff: bool,
    ) {
        if try_poweroff && !rtk.is_null() {
            // SAFETY: `rtk` is live until `Firmware::shutdown` frees it.
            let _ = unsafe { bindings::apple_rtkit_poweroff(rtk) };
        }
        if !rtk.is_null() {
            // SAFETY: `rtk` is live until `Firmware::shutdown` frees it.
            unsafe { bindings::apple_rtkit_set_recv_enabled(rtk, false) };
        }
        if asc.size >= (regs::ASC_CPU_STATUS + 4) as u64 {
            for _ in 0..50 {
                if (asc.read32(regs::ASC_CPU_STATUS) & regs::ASC_CPU_STATUS_DOWN) != 0 {
                    break;
                }
                fsleep(Delta::from_micros(100));
            }
        }
        if asc.size >= (regs::ASC_CPU_CONTROL + 4) as u64 {
            let v1 = asc.read32(regs::ASC_CPU_CONTROL);
            asc.write32(regs::ASC_CPU_CONTROL, v1 & !regs::ASC_CPU_RUN);
            let v2 = asc.read32(regs::ASC_CPU_CONTROL);
            asc.write32(regs::ASC_CPU_CONTROL, v2 & !regs::ASC_CPU_RUN);
            shim::dsb_sy();
        }
        if asc.size >= (regs::ASC_CPU_STATUS + 4) as u64 {
            for _ in 0..50 {
                if (asc.read32(regs::ASC_CPU_STATUS) & regs::ASC_CPU_STATUS_DOWN) != 0 {
                    break;
                }
                fsleep(Delta::from_micros(100));
            }
        }
    }

    pub(crate) fn abort_for_shutdown(&self) {
        self.healthy.store(false, Ordering::Release);
        self.abort_in_flight(ENODEV);
    }

    pub(crate) fn shutdown(&self, crashed: &AtomicI32) {
        self.abort_for_shutdown();
        let _ = self
            .submit
            .lock()
            .auto_pm
            .clear_for_transition(|| shim::set_auto_pm(self.raw_dev, false));
        if !self.idle_off_allowed.load(Ordering::Acquire) {
            let _ = self.set_idle_policy(true, crashed);
            self.idle_off_allowed.store(true, Ordering::Release);
        }
        let start = Instant::<Monotonic>::now();
        while start.elapsed() < Delta::from_millis(500) {
            shim::dsb_ld();
            if rd32_vol(self.status.cpu, 0x10) == 0 {
                break;
            }
            self.drain_telemetry_rings();
            fsleep(Delta::from_millis(1));
        }
        shim::dsb_ld();
        if rd32_vol(self.status.cpu, 0x10) != 0 {
            // SAFETY: `self.rtk` is live until `Firmware::shutdown` finishes.
            unsafe {
                let _ = bindings::apple_rtkit_poweroff(self.rtk);
            }
        }
    }
}
