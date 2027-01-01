// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Top-level GPU manager
//!
//! This module is the root of all GPU firmware management for a given driver instance. It is
//! responsible for initialization, owning the top-level managers (events, UAT, etc.), and
//! communicating with the raw RtKit endpoints to send and receive messages to/from the GPU
//! firmware.
//!
//! It is also the point where diverging driver firmware/GPU variants (using the versions macro)
//! are unified, so that the top level of the driver itself (in `driver`) does not have to concern
//! itself with version dependence.

use core::any::Any;
use core::ops::Range;
use core::slice;
use core::sync::atomic::{
    AtomicBool,
    AtomicPtr,
    AtomicU32,
    AtomicU64,
    Ordering, //
};

use kernel::{
    c_str,
    dma_fence::{self, RawDmaFence},
    drm::gem::shmem,
    error::code::*,
    io::{
        mem::{
            Mem,
            MemFlag, //
        },
        IoBase,
        IoSysMap,
        Region, //
    },
    macros::{
        versions,
        vtable, //
    },
    new_mutex,
    new_spinlock,
    new_work,
    prelude::*,
    soc::apple::rtkit,
    sync::{
        lock::{
            mutex::MutexBackend,
            Guard, //
        },
        Arc,
        LockClassKey,
        Mutex,
        SpinLock,
        UniqueArc, //
    },
    time::{
        delay::fsleep,
        Delta,
        Instant,
        Monotonic, //
    },
    types::ForeignOwnable,
    uapi, //
    workqueue::{HasWork, Work, WorkItem},
};

use crate::alloc::Allocator;
use crate::cooling::{effective_ceiling_pstate, ThermalCooling};
use crate::debug::*;
use crate::driver::{
    AsahiDevRef,
    AsahiDevice,
    AsahiDrmDevice, //
};
use crate::fw::channels::{
    ChannelErrorType,
    PipeType, //
};
use crate::fw::types::{
    U32,
    U64, //
};
use crate::pmgr::{
    clpc_ceiling,
    ClpcCap, //
};
use crate::{
    alloc,
    buffer,
    channel,
    event,
    fw,
    gem,
    hw,
    initdata,
    legacy_rx,
    mem,
    mmu,
    queue,
    regs,
    stats,
    stats_raw,
    workqueue, //
};

const DEBUG_CLASS: DebugFlags = DebugFlags::Gpu;

/// Firmware endpoint for init & incoming notifications.
const EP_FIRMWARE: u8 = 0x20;

/// Doorbell endpoint for work/message submissions.
const EP_DOORBELL: u8 = 0x21;

/// Initialize the GPU firmware.
const MSG_INIT: u64 = 0x81 << 48;
const INIT_DATA_MASK: u64 = (1 << 44) - 1;

/// The firmware-endpoint message that hands the firmware its root at `address`.
pub(crate) const fn init_message(address: u64) -> u64 {
    MSG_INIT | (address & INIT_DATA_MASK)
}

/// The G14 firmware-27.2 root and the records only it uses.
#[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
mod v27_2;
#[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
pub(crate) use v27_2::*;

const RX_WORK_PENDING: u32 = 1 << 0;
const RX_WORK_RUNNING: u32 = 1 << 1;

/// TX channel doorbell.
const MSG_TX_DOORBELL: u64 = 0x83 << 48;
/// Firmware control channel doorbell.
const MSG_FWCTL: u64 = 0x84 << 48;

/// How long a system sleep waits for submitted GPU work to retire before refusing.
const SLEEP_DRAIN_MS: u32 = 1000;
/// ASC_CPU_CONTROL's run bit.
const ASC_RUN: u32 = 0x10;

#[cfg(CONFIG_APPLE_SOC_SLEEP)]
#[allow(improper_ctypes)]
unsafe extern "C" {
    fn apple_sleep_commit_stops_coprocs() -> bool;
    fn apple_sleep_coproc_register_first(
        dev: *mut kernel::bindings::device,
        last_stop: Option<unsafe extern "C" fn(*mut core::ffi::c_void) -> core::ffi::c_int>,
        data: *mut core::ffi::c_void,
    ) -> core::ffi::c_int;
    fn apple_sleep_coproc_set_ready(dev: *mut kernel::bindings::device, ready: bool);
    fn apple_sleep_coproc_stopped(dev: *mut kernel::bindings::device) -> bool;
    fn apple_sleep_coproc_wake_error(dev: *mut kernel::bindings::device) -> core::ffi::c_int;
    fn apple_sleep_coproc_unregister(dev: *mut kernel::bindings::device);
}

/// The legacy firmware's stop, run by the sleep driver's commit once every refusal is behind it.
pub(crate) struct SleepStop {
    rtk: *mut kernel::bindings::apple_rtkit,
    asc_ctl: *mut u8,
    ran: bool,
    idle_ret: core::ffi::c_int,
    idle_us: u32,
}

// SAFETY: Owned by `GpuManager::sleep_stop`; the commit callback touches it with interrupts off
// on the single boot CPU, and nothing else does until `sleep_complete()` unregisters it.
unsafe impl Send for SleepStop {}

#[cfg(CONFIG_APPLE_SOC_SLEEP)]
unsafe extern "C" fn legacy_commit_stop(data: *mut core::ffi::c_void) -> core::ffi::c_int {
    // SAFETY: `data` is the `SleepStop` boxed in `GpuManager::sleep_stop` until
    // `sleep_complete()` unregisters this callback.
    let c = unsafe { &mut *data.cast::<SleepStop>() };
    c.ran = true;
    // SAFETY: `rtk` and `asc_ctl` stay mapped while the device is bound; this runs at the
    // commit with interrupts off.
    unsafe {
        c.idle_ret = kernel::bindings::apple_rtkit_sleep_idle_polled(
            c.rtk,
            c.asc_ctl.cast(),
            &mut c.idle_us,
        );
        if c.idle_ret != 0 {
            return c.idle_ret;
        }
        kernel::bindings::apple_rtkit_mailbox_recv_off(c.rtk);
        let ctl = kernel::bindings::readl(c.asc_ctl.cast());
        kernel::bindings::writel(ctl & !ASC_RUN, c.asc_ctl.cast());
    }
    0
}
// /// Halt the firmware (?).
// const MSG_HALT: u64 = 0x85 << 48;

/// Receive channel doorbell notification.
const MSG_RX_DOORBELL: u64 = 0x42 << 48;

/// Doorbell number for firmware kicks/wakeups.
const DOORBELL_KICKFW: u64 = 0x10;
/// Doorbell number for device control channel kicks.
const DOORBELL_DEVCTRL: u64 = 0x11;

// Upper kernel half VA address ranges.
/// Private (cached) firmware structure VA range base.
const IOVA_KERN_PRIV_RANGE: Range<u64> = 0xffffffa000000000..0xffffffa600000000;
/// The G14 firmware-27.2 timestamp aperture, inside the private range: the private allocator
/// stays below it in that profile.
#[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
const IOVA_G14_V27_2_TIMESTAMP_RANGE: Range<u64> = 0xffffffa181400000..0xffffffa185400000;
/// Private (cached) GPU-RO firmware structure VA range base.
const IOVA_KERN_GPU_RO_RANGE: Range<u64> = 0xffffffa600000000..0xffffffa800000000;
/// Shared (uncached) firmware structure VA range base.
const IOVA_KERN_SHARED_RANGE: Range<u64> = 0xffffffa800000000..0xffffffaa00000000;
/// Shared (uncached) read-only firmware structure VA range base.
const IOVA_KERN_SHARED_RO_RANGE: Range<u64> = 0xffffffaa00000000..0xffffffac00000000;
/// GPU/FW shared structure VA range base.
const IOVA_KERN_GPU_RANGE: Range<u64> = 0xffffffac00000000..0xffffffae00000000;
/// GPU/FW shared structure VA range base.
const IOVA_KERN_RTKIT_RANGE: Range<u64> = 0xffffffae00000000..0xffffffae10000000;
/// Shared (uncached) timestamp region.
pub(crate) const IOVA_KERN_TIMESTAMP_RANGE: Range<u64> = 0xffffffae10000000..0xffffffae14000000;
/// FW MMIO VA range base.
const IOVA_KERN_MMIO_RANGE: Range<u64> = 0xffffffaf00000000..0xffffffb000000000;

/// GPU/FW buffer manager control address (context 0 low)
pub(crate) const IOVA_KERN_GPU_BUFMGR_LOW: u64 = 0x20_0000_0000;
/// GPU/FW buffer manager control address (context 0 high)
pub(crate) const IOVA_KERN_GPU_BUFMGR_HIGH: u64 = 0xffffffaeffff0000;

/// Set once an unconfirmed legacy GPU firmware stop pins this module for the boot.
static LEGACY_MODULE_RETAINED: AtomicBool = AtomicBool::new(false);

/// Timeout for entering the halt state after a fault or request.
const HALT_ENTER_TIMEOUT: Delta = Delta::from_millis(100);

/// The run bit of an ASC's CPU control word.
const SLEEP_ASC_RUN: u32 = 0x10;

/// What parks the firmware at the commit of a firmware-driven sleep.
pub(crate) struct SleepCommit {
    rtk: *mut kernel::bindings::apple_rtkit,
    control: *mut core::ffi::c_void,
    ran: bool,
    ret: core::ffi::c_int,
}

/// Interrupts off, one CPU, every refusal behind it: what `apple_rtkit_sleep_stop()` does,
/// polled. It can't refuse: the sleep goes on whatever it returns.
#[cfg(CONFIG_APPLE_SOC_SLEEP)]
unsafe extern "C" fn sleep_commit_stop(data: *mut core::ffi::c_void) -> core::ffi::c_int {
    // SAFETY: `data` is the `SleepCommit` registered with this callback, allocated until
    // `sleep_commit_unregister()` has returned.
    let c = unsafe { &mut *data.cast::<SleepCommit>() };
    let mut us = 0u32;

    c.ran = true;
    // SAFETY: `rtk` and `control` belong to the bound GPU, which the PM core keeps bound
    // across the sleep.
    unsafe {
        c.ret = kernel::bindings::apple_rtkit_sleep_idle_polled(c.rtk, c.control, &mut us);
        kernel::bindings::apple_rtkit_mailbox_recv_off(c.rtk);
        // Twice, each time from what it reads back.
        for _ in 0..2 {
            let ctl = kernel::bindings::readl(c.control);
            kernel::bindings::writel(ctl & !SLEEP_ASC_RUN, c.control);
        }
    }
    c.ret
}

/// Leaves the firmware's stop to the commit of the sleep under way.
///
/// # Safety
///
/// `dev` must be the bound GPU device, and `data` must stay allocated until
/// [`sleep_commit_unregister`] has returned.
#[cfg(CONFIG_APPLE_SOC_SLEEP)]
unsafe fn sleep_commit_register(
    dev: *mut kernel::bindings::device,
    data: *mut SleepCommit,
) -> core::ffi::c_int {
    // SAFETY: Per the caller.
    let ret =
        unsafe { apple_sleep_coproc_register_first(dev, Some(sleep_commit_stop), data.cast()) };
    if ret == 0 {
        // SAFETY: Registered just above.
        unsafe { apple_sleep_coproc_set_ready(dev, true) };
    }
    ret
}

/// Takes the stop back. Returns whether the commit ran it.
///
/// # Safety
///
/// `dev` must have been registered with [`sleep_commit_register`].
#[cfg(CONFIG_APPLE_SOC_SLEEP)]
unsafe fn sleep_commit_unregister(dev: *mut kernel::bindings::device) -> bool {
    // SAFETY: Per the caller.
    let stopped = unsafe { apple_sleep_coproc_stopped(dev) };
    // SAFETY: Per the caller.
    unsafe { apple_sleep_coproc_unregister(dev) };
    stopped
}

#[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
unsafe fn sleep_commit_register(
    _dev: *mut kernel::bindings::device,
    _data: *mut SleepCommit,
) -> core::ffi::c_int {
    ENODEV.to_errno()
}

#[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
unsafe fn sleep_commit_unregister(_dev: *mut kernel::bindings::device) -> bool {
    false
}

/// How long submissions in flight get to finish before a sleep, and how often they are polled.
const SLEEP_SUSPEND_DRAIN_MS: i64 = 500;
const SLEEP_DRAIN_POLL_MS: i64 = 5;

/// Minimum interval between GPU fault / timeout / channel-error reports.
///
/// Each report is a dozen-odd error lines, and a single misbehaving client can
/// fault thousands of times in a row, so without a limit a bad job buries the
/// kernel log (one soak logged ~14k reports / ~400k journal lines). The fault
/// is always handled and recovered regardless; only the repeated logging is
/// throttled, and the number of coalesced reports is surfaced on the next one.
const FAULT_LOG_INTERVAL: Delta = Delta::from_millis(1000);

/// Maximum amount of firmware-private memory garbage allowed before collection.
/// Collection flushes the FW cache and is expensive, so this needs to be
/// reasonably high.
const MAX_FW_ALLOC_GARBAGE_BYTES: usize = 16 * 1024 * 1024;
/// Maximum count of firmware-private memory garbage objects allowed before collection.
/// This works out to 16K of memory in the garbage list (8 bytes each), which keeps us
/// within the safe range for kmalloc (on 16K page systems).
const MAX_FW_ALLOC_GARBAGE_OBJECTS: usize = 2048;
/// Number of [`GpuManager::alloc`] calls over which the garbage covered by one flush is reclaimed.
///
/// Returning a full garbage list to the range allocator in one go takes milliseconds, all of it on
/// the submission path of whichever client crossed the limit. A fixed number of steps keeps each
/// one short (64 objects for a full list) and bounds the garbage that builds up meanwhile.
const GARBAGE_RECLAIM_STEPS: usize = 32;

/// The garbage of one allocator that a firmware cache flush has covered, so that it is safe to
/// reuse. This is always the oldest part of the garbage list: objects freed after the flush are
/// appended behind it and wait for the next one.
#[derive(Default)]
struct FlushedGarbage {
    remaining: usize,
    step: usize,
}

impl FlushedGarbage {
    /// A flush just covered the oldest `count` garbage objects.
    fn new(count: usize) -> Self {
        Self {
            remaining: count,
            step: count.div_ceil(GARBAGE_RECLAIM_STEPS),
        }
    }

    /// Takes the number of objects to reclaim in the next step.
    fn next_step(&mut self) -> usize {
        let count = self.remaining.min(self.step);
        self.remaining -= count;
        count
    }
}

/// What [`GpuManager::alloc`] does with the freed firmware-private objects it holds.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
enum GarbageAction {
    /// Under the collection limits: keep holding them.
    Keep,
    /// Over a limit: flush the firmware cache, then make them reusable step by step.
    Collect,
    /// Over a limit, but this manager has no device-control channel to flush the firmware
    /// cache with. Reusing the memory could hand the firmware stale cached lines, so it stays
    /// held.
    Hold,
}

/// Decide the garbage action from the (count, bytes) held by the private and GPU read-only
/// allocators and whether this manager owns a device-control channel.
fn garbage_action(
    private: (usize, usize),
    gpu_ro: (usize, usize),
    device_control: bool,
) -> GarbageAction {
    let over = |(count, bytes): (usize, usize)| {
        count > MAX_FW_ALLOC_GARBAGE_OBJECTS || bytes > MAX_FW_ALLOC_GARBAGE_BYTES
    };
    match (over(private) || over(gpu_ro), device_control) {
        (false, _) => GarbageAction::Keep,
        (true, true) => GarbageAction::Collect,
        (true, false) => GarbageAction::Hold,
    }
}

/// Decide whether a retired context belongs to the current firmware boot and must be invalidated.
///
/// Contexts created before a cold hibernation restart belong to a firmware instance that is gone;
/// the freshly booted firmware has no record of them and must not be sent `DestroyContext`.
fn should_invalidate_retired_context(ctx_epoch: u32, current_epoch: u32) -> bool {
    ctx_epoch == current_epoch
}

/// Maximum number of invalidated contexts whose queue structures wait for a firmware PowerOff.
///
/// Under sustained load the firmware may report every PowerOff in the same statistics batch as the
/// following PowerOn, so the release boundary can be minutes away. The contexts invalidated
/// longest ago are released once more than this many wait. Each one costs roughly 60 KiB.
const MAX_POWERED_CONTEXTS: usize = 1024;

/// Releases the contexts invalidated longest ago while more than [`MAX_POWERED_CONTEXTS`] wait
/// for a firmware PowerOff. `powered` is in invalidation order, oldest first.
fn release_oldest_powered<T>(powered: &mut KVec<T>) {
    let excess = powered.len().saturating_sub(MAX_POWERED_CONTEXTS);
    if excess != 0 {
        core::mem::drop(powered.drain(..excess));
    }
}

/// Global allocators used for kernel-half structures.
pub(crate) struct KernelAllocators {
    pub(crate) private: alloc::DefaultAllocator,
    pub(crate) shared: alloc::DefaultAllocator,
    pub(crate) shared_ro: alloc::DefaultAllocator,
    #[allow(dead_code)]
    pub(crate) gpu: alloc::DefaultAllocator,
    pub(crate) gpu_ro: alloc::DefaultAllocator,
    private_flushed: FlushedGarbage,
    gpu_ro_flushed: FlushedGarbage,
}

impl KernelAllocators {
    /// Records a firmware cache flush that covered the oldest `private` and `gpu_ro` garbage
    /// objects of the respective allocators.
    fn garbage_flushed(&mut self, private: usize, gpu_ro: usize) {
        self.private_flushed = FlushedGarbage::new(private);
        self.gpu_ro_flushed = FlushedGarbage::new(gpu_ro);
    }

    /// Reclaims the next step of flushed garbage. Returns `false` if there was none left.
    fn reclaim_flushed_garbage(&mut self) -> bool {
        let private = self.private_flushed.next_step();
        let gpu_ro = self.gpu_ro_flushed.next_step();
        self.private.collect_garbage(private);
        self.gpu_ro.collect_garbage(gpu_ro);
        private != 0 || gpu_ro != 0
    }
}

/// What [`GpuManager::build_graph`] builds the records for.
#[derive(Copy, Clone)]
pub(crate) enum GraphProfile {
    /// The manager's own firmware: map the registers, use the whole private range.
    Native,
    /// The G14 firmware-27.2 root (gpu/v27_2.rs) built on these records: no register
    /// mappings, and the private range ends below that firmware's timestamp aperture.
    #[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
    G14V27_2,
}

/// Receive (GPU->driver) ring buffer channels.
#[versions(AGX)]
#[pin_data]
struct RxChannels {
    event: channel::EventChannel::ver,
    fw_log: channel::FwLogChannel,
    ktrace: channel::KTraceChannel,
    stats: channel::StatsChannel::ver,
}

/// GPU work submission pipe channels (driver->GPU).
#[versions(AGX)]
struct PipeChannels {
    pub(crate) vtx: KVec<Pin<KBox<Mutex<channel::PipeChannel::ver>>>>,
    pub(crate) frag: KVec<Pin<KBox<Mutex<channel::PipeChannel::ver>>>>,
    pub(crate) comp: KVec<Pin<KBox<Mutex<channel::PipeChannel::ver>>>>,
}

/// Misc command transmit (driver->GPU) channels.
#[versions(AGX)]
#[pin_data]
struct TxChannels {
    pub(crate) device_control: channel::DeviceControlChannel::ver,
}

/// Number of work submission pipes per type, one for each priority level.
const NUM_PIPES: usize = 4;

/// A generic monotonically incrementing ID used to uniquely identify object instances within the
/// driver.
pub(crate) struct ID(AtomicU64);

impl ID {
    /// Create a new ID counter with a given value.
    fn new(val: u64) -> ID {
        ID(AtomicU64::new(val))
    }

    /// Fetch the next unique ID.
    pub(crate) fn next(&self) -> u64 {
        self.0.fetch_add(1, Ordering::Relaxed)
    }
}

impl Default for ID {
    /// IDs default to starting at 2, as 0/1 are considered reserved for the system.
    fn default() -> Self {
        Self::new(2)
    }
}

/// A guard representing one active submission on the GPU. When dropped, decrements the active
/// submission count.
pub(crate) struct OpGuard(Arc<dyn GpuManagerPriv>);

impl Drop for OpGuard {
    fn drop(&mut self) {
        self.0.end_op();
    }
}

/// A guard representing one legacy `QueueJob` tracked from `Queue::submit()` until `QueueJob` drop.
///
/// Kept separate from [`OpGuard`] so jobs waiting on external `in_sync` fences or parked behind
/// `SleepGateFence` never kick GPU firmware or hold `pending_submissions` across `s2idle`/`deep`,
/// while hibernation quiesce and cold restart can still require zero live scheduler jobs.
pub(crate) struct QueuedJobGuard {
    mgr: Arc<dyn GpuManagerPriv>,
}

impl Drop for QueuedJobGuard {
    fn drop(&mut self) {
        self.mgr.end_queued_job();
    }
}

/// A guard representing one actively executing legacy GPU job in `apple-pmgr-misc`.
///
/// Acquired in `QueueJob::run()` once dependencies are resolved and before firmware submission.
/// Releases the `apple-pmgr-misc` busy reference before decrementing the manager's active-job
/// count, so sleep draining observing zero guarantees `gpu_busy == 0` in `apple-pmgr-misc`.
pub(crate) struct PmgrBusyGuard {
    busy: Option<crate::pmgr::GpuBusy>,
    mgr: Arc<dyn GpuManagerPriv>,
}

impl Drop for PmgrBusyGuard {
    fn drop(&mut self) {
        core::mem::drop(self.busy.take());
        self.mgr.end_pmgr_busy();
    }
}

/// A guard proving a legacy GPU job was admitted before sleep pause closed the gate.
///
/// Acquired atomically under `sleep_gate` (in `QueueJob::prepare()` for queued jobs or in
/// `Queue::submit()` before inline execution) and released strictly after `PmgrBusyGuard`
/// drops its `apple-pmgr-misc` busy reference. Because `sleep_pause()` drains both
/// `sleep_admitted_jobs` and `pmgr_active_jobs` in `PM_SUSPEND_PREPARE` /
/// `PM_HIBERNATION_PREPARE` (before `apple_pmgr_misc_prepare()`), admitted jobs cannot
/// race `apple_pmgr_gpu.sleeping`.
pub(crate) struct SleepAdmitGuard {
    mgr: Arc<dyn GpuManagerPriv>,
}

impl Drop for SleepAdmitGuard {
    fn drop(&mut self) {
        self.mgr.end_sleep_admit();
    }
}

/// Ownership bundle transferred to `JobFence` at firmware publication commit so
/// `apple-pmgr-misc` busy tracking and sleep admission stay live across post-publication
/// doorbell failures until firmware completion or recovery drops the fence.
///
/// Field drop order is load-bearing: `pmgr_busy` releases `apple_pmgr_gpu_busy_put()` and
/// decrements `pmgr_active_jobs` before `sleep_admit` decrements `sleep_admitted_jobs`.
pub(crate) struct PublishedPmgrGuard {
    _pmgr_busy: PmgrBusyGuard,
    _sleep_admit: Option<SleepAdmitGuard>,
}

impl PublishedPmgrGuard {
    pub(crate) fn new(pmgr_busy: PmgrBusyGuard, sleep_admit: Option<SleepAdmitGuard>) -> Self {
        Self {
            _pmgr_busy: pmgr_busy,
            _sleep_admit: sleep_admit,
        }
    }
}

/// Fence held unsignalled while the legacy GPU pauses new jobs across system sleep.
struct SleepGateFence;

#[vtable]
impl dma_fence::FenceOps for SleepGateFence {
    fn get_driver_name<'a>(self: &'a dma_fence::FenceObject<Self>) -> &'a CStr {
        c_str!("aurora")
    }
    fn get_timeline_name<'a>(self: &'a dma_fence::FenceObject<Self>) -> &'a CStr {
        c_str!("sleep_gate")
    }
}

struct SleepGateState {
    paused: bool,
    fence: Option<dma_fence::UserFence<SleepGateFence>>,
}

static SLEEP_GATE_NAME: &CStr = c_str!("aurora_sleep_gate");
static SLEEP_GATE_CLASS_KEY: Pin<&LockClassKey> = kernel::static_lock_class!();

/// Set of global sequence IDs used in the driver.
#[derive(Default)]
pub(crate) struct SequenceIDs {
    /// `File` instance ID.
    pub(crate) file: ID,
    /// `Vm` instance ID.
    pub(crate) vm: ID,
    /// Submission instance ID.
    pub(crate) submission: ID,
    /// `Queue` instance ID.
    pub(crate) queue: ID,
}

/// Rate-limiter state for the GPU fault / timeout / channel-error reports.
#[derive(Default)]
struct FaultLogState {
    /// When the last report was emitted, or `None` if none has been yet.
    last: Option<Instant<Monotonic>>,
    /// Reports suppressed since the last emitted one.
    suppressed: u32,
}

/// Top-level GPU manager that owns all the global state relevant to the driver instance.
#[versions(AGX)]
#[pin_data]
pub(crate) struct GpuManager {
    dev: AsahiDevRef,
    cfg: &'static hw::HwConfig,
    dyncfg: hw::DynConfig,
    /// The CLPC's GPU cap, told when `pmgr_active_jobs` leaves or reaches zero.
    clpc: Option<ClpcCap>,
    /// Thermal cooling device / power_allocator actor for legacy 12.x/13.x firmware.
    cooling: Option<ThermalCooling>,
    /// Last P-state ceiling written into `initdata.globals.max_pstate_scaled*`.
    last_ceiling_pstate: AtomicU32,
    pub(crate) initdata: fw::types::GpuObject<fw::initdata::InitData::ver>,
    uat: mmu::Uat,
    /// The firmware's timestamp aperture in the kernel VM, where timestamp buffers are bound.
    timestamp_range: Range<u64>,
    crashed: AtomicBool,
    /// Latched when `shutdown()` could not confirm firmware stop and must keep
    /// `GpuManager` (and its kernel DMA allocators and UAT page tables) pinned
    /// until reboot.
    retained_on_shutdown: AtomicBool,
    sleep_parked: AtomicBool,
    /// What the commit of the sleep under way parks the firmware with, null when none.
    sleep_commit: AtomicPtr<SleepCommit>,
    /// Set once the over-limit firmware-private garbage was reported as held.
    garbage_held: AtomicBool,
    #[pin]
    alloc: Mutex<KernelAllocators>,
    io_mappings: KVec<mmu::KernelMapping>,
    next_mmio_iova: u64,
    #[pin]
    rtkit: Mutex<Option<rtkit::RtKit<GpuManager::ver>>>,
    /// The firmware's stop, registered with the sleep driver for the commit of a deep sleep.
    #[pin]
    sleep_stop: Mutex<Option<KBox<SleepStop>>>,
    /// The sleep passed this device's suspend_noirq: nothing may reach the firmware until
    /// `sleep_complete()`.
    sleep_sealed: AtomicBool,
    /// Number of legacy `QueueJob`s currently alive between `Queue::submit()` and `QueueJob` drop.
    queued_jobs: AtomicU32,
    /// Number of legacy jobs currently holding a PMGR busy reference (running on the GPU, not
    /// waiting on `in_sync` fences).
    pmgr_active_jobs: AtomicU32,
    /// Number of legacy jobs admitted past the sleep gate (`prepare()` or inline `submit()`)
    /// whose PMGR busy lifetime has not finished yet.
    sleep_admitted_jobs: AtomicU32,
    /// Serializes sleep pause transitions against job admission (`try_admit_for_sleep`).
    #[pin]
    sleep_gate: SpinLock<SleepGateState>,
    sleep_fence_ctx: dma_fence::FenceContexts,
    /// Set while the legacy GPU is frozen for hibernation (submissions sealed, RTKit RX held).
    hib_frozen: AtomicBool,
    /// Set when `hib_freeze()` called `apple_rtkit_hold_rx()` and expects a matching resume.
    hib_rx_held: AtomicBool,
    /// UAT context table and kernel root saved at `.freeze_noirq` for cold hibernation restart.
    #[pin]
    hib_tables: Mutex<Option<mmu::ReservedCopy>>,
    #[pin]
    rx_channels: Mutex<RxChannels::ver>,
    rx_work_state: AtomicU32,
    rx_pace: legacy_rx::RxPace,
    #[pin]
    rx_work: Work<GpuManager::ver>,
    #[pin]
    tx_channels: Mutex<TxChannels::ver>,
    #[pin]
    fwctl_channel: Mutex<channel::FwCtlChannel>,
    pipes: PipeChannels::ver,
    event_manager: Arc<event::EventManager>,
    stats: Arc<stats::StatsSnapshot>,
    /// Last raw firmware statistics of this device, exported read-only
    /// through `stats_raw`.
    raw_stats: Arc<SpinLock<stats_raw::RawStatsSnapshot>>,
    buffer_mgr: buffer::BufferManager::ver,
    ids: SequenceIDs,
    #[pin]
    garbage_contexts: Mutex<KVec<workqueue::RetiredContext>>,
    /// Queue structures of invalidated contexts that a running data master may still read.
    #[pin]
    powered_contexts: Mutex<KVec<KVec<workqueue::RetainedObject>>>,
    #[pin]
    fault_log: SpinLock<FaultLogState>,
}

#[versions(AGX)]
unsafe impl HasWork<GpuManager::ver> for GpuManager::ver {
    unsafe fn raw_get_work(ptr: *mut Self) -> *mut Work<GpuManager::ver> {
        // SAFETY: The caller supplies a live GpuManager allocation.
        unsafe { core::ptr::addr_of_mut!((*ptr).rx_work) }
    }

    unsafe fn work_container_of(ptr: *mut Work<GpuManager::ver>) -> *mut Self {
        // SAFETY: `ptr` came from `raw_get_work` above.
        unsafe { kernel::container_of!(ptr, Self, rx_work) }
    }
}

/// Runs coalesced RX polling until idle, yielding via `requeue` when a poll hits
/// its per-pass budget with unread ring entries remaining and `can_requeue()` holds.
///
/// Leaves `RX_WORK_RUNNING` set across a successful self-requeue so concurrent
/// doorbells coalesce into `RX_WORK_PENDING` and `hib_quiesce()` never observes a
/// transient idle (`0`) state while continuation work is queued.
fn run_rx_work<T>(
    this: T,
    state: impl Fn(&T) -> &AtomicU32,
    mut poll: impl FnMut(&T) -> bool,
    mut can_requeue: impl FnMut(&T) -> bool,
    requeue: impl FnOnce(T) -> core::result::Result<(), T>,
) {
    loop {
        state(&this).fetch_and(!RX_WORK_PENDING, Ordering::AcqRel);
        let more_work = poll(&this);

        if more_work && can_requeue(&this) {
            if let Err(this) = requeue(this) {
                state(&this).store(0, Ordering::Release);
                drop(this);
            }
            return;
        }

        if state(&this).load(Ordering::Acquire) & RX_WORK_PENDING != 0 {
            continue;
        }
        if state(&this)
            .compare_exchange(RX_WORK_RUNNING, 0, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
        {
            break;
        }
    }
}

#[versions(AGX)]
impl WorkItem for GpuManager::ver {
    type Pointer = Arc<Self>;

    fn run(this: Arc<Self>) {
        let util_min_param = crate::module_parameters::legacy_rx_util_min.value();
        let mut util_min = legacy_rx::UtilMinGuard::new(util_min_param, &this.rx_pace);
        let mut first_pass = true;

        run_rx_work(
            this,
            |mgr| &mgr.rx_work_state,
            |mgr| {
                if !first_pass {
                    util_min.maybe_raise(util_min_param, &mgr.rx_pace);
                }
                first_pass = false;
                mgr.poll_rx_channels()
            },
            |mgr| mgr.can_requeue_rx(),
            |mgr| match legacy_rx::get() {
                Some(queue) => queue.enqueue(mgr),
                None => Err(mgr),
            },
        );
    }
}

/// Operations the DRM driver performs on a GPU, independent of its firmware interface.
pub(crate) trait Gpu: Send + Sync {
    /// Admission bound checked before copying the userspace command stream.
    fn max_cmdbuf_size(&self) -> usize {
        usize::MAX
    }

    /// Admission bound on a submission's input plus output syncs, checked before parsing them.
    fn max_syncs(&self) -> usize {
        usize::MAX
    }

    /// The firmware statistics snapshot of this GPU, if its firmware reports any.
    fn stats_snapshot(&self) -> Option<Arc<stats::StatsSnapshot>>;

    /// The raw firmware statistics snapshot of this GPU, if its firmware reports any.
    fn raw_stats_snapshot(&self) -> Option<Arc<SpinLock<stats_raw::RawStatsSnapshot>>> {
        None
    }

    /// Cast as an Any type.
    fn as_any(&self) -> &dyn Any;
    /// Cast Arc<Self> as an Any type.
    fn arc_as_any(self: Arc<Self>) -> Arc<dyn Any + Sync + Send>;
    /// Return the G13/G14 firmware manager, if this GPU uses that firmware interface.
    fn manager(&self) -> Option<&dyn GpuManager>;
    /// Initialize the GPU.
    fn init(&self) -> Result;
    /// Stop firmware/ASC, drain RX work, and break internal reference cycles on unbind/drop.
    fn shutdown(&self, _asc: Option<&regs::AscControl<'_>>) {}
    /// Return a reference to the global `SequenceIDs` instance.
    fn ids(&self) -> &SequenceIDs;
    /// Check whether the GPU is crashed
    fn is_crashed(&self) -> bool;
    /// Whether the firmware can be parked for a firmware-driven sleep and restarted after it.
    fn sleep_supported(&self) -> bool {
        false
    }
    /// Parks the firmware and stops its CPU, with user space frozen and before the noirq phase.
    /// `asc_cpu_control` is the mapped CPU control word of the GPU's ASC.
    fn sleep_suspend(&self, _asc_cpu_control: *mut core::ffi::c_void) -> Result {
        Err(EBUSY)
    }
    /// Whether [`Gpu::sleep_suspend`] left the firmware running for the sleep's commit to park.
    fn sleep_commit_pending(&self) -> bool {
        false
    }
    /// Restarts a firmware the sleep parked, after a sleep that took its power.
    fn sleep_resume(&self, _asc_cpu_control: *mut core::ffi::c_void) {}
    /// Fill in the hardware description reported to userspace.
    fn get_params(&self, params: &mut uapi::drm_asahi_params_global) -> Result;
    /// Whether unmapped GPU reads return zero (fault_control programmed into the firmware).
    fn supports_soft_faults(&self) -> bool {
        crate::module_parameters::fault_control.value() == 0xb
    }
    /// Whether user VMs retain a sticky error and support a userspace mirror.
    fn supports_vm_status(&self) -> bool {
        false
    }
    /// Whether this GPU takes residency requests (`DRM_IOCTL_ASAHI_GEM_RESIDENCY`).
    fn supports_gem_residency(&self) -> bool {
        false
    }
    /// Whether large user allocations (>= 256 MiB) use bounded reclaim so userspace can evict
    /// its BO cache and retry after ENOMEM instead of swapping out the rest of the system.
    fn supports_bounded_reclaim(&self) -> bool {
        false
    }
    /// Limits for independently executing queues, if supported by this GPU.
    fn queue_limits(&self) -> Option<uapi::drm_asahi_queue_limits> {
        None
    }
    /// GET_PARAMS feature bits that only this backend implements.
    fn backend_feature_flags(&self) -> u64 {
        0
    }
    /// Shared GET_PARAMS additions, using this backend's feature-number assignments.
    fn feature_flags(&self) -> u64 {
        let mut flags = self.backend_feature_flags();
        if self.supports_vm_status() {
            flags |= u64::from(uapi::drm_asahi_feature_DRM_ASAHI_FEATURE_VM_STATUS)
                | u64::from(uapi::drm_asahi_feature_DRM_ASAHI_FEATURE_VM_STATUS_MIRROR);
        }
        if self.queue_limits().is_some() {
            flags |= u64::from(uapi::drm_asahi_feature_DRM_ASAHI_FEATURE_INDEPENDENT_QUEUES);
        }
        if self.soft_faults() && self.supports_soft_faults() {
            flags |= u64::from(uapi::drm_asahi_feature_DRM_ASAHI_FEATURE_SOFT_FAULTS);
        }
        flags
    }
    /// Temporary capacity hint and validity in milliseconds for subsequent syncobj waits.
    fn syncobj_wait_hint(&self) -> Option<(u32, u32)> {
        None
    }
    /// Like [`Gpu::syncobj_wait_hint`], with the arming state kept per client: called once per
    /// successful submission with the submitting client's state (see `crate::wait_hint`).
    fn client_wait_hint(&self, _client: &crate::wait_hint::WaitHint) -> Option<(u32, u32)> {
        None
    }
    /// The VA range that user VMs may use (`vm_start..vm_end` of GET_PARAMS).
    fn user_range(&self) -> Range<u64> {
        self.uat_geometry().user_usable_range()
    }
    /// Whether this GPU uses the tracked submission model of `file.rs` (besides G17, which
    /// `file.rs` recognizes by type): VM_BIND batches are validated as a whole against
    /// driver-reserved ranges before any change, and SUBMIT copies the command buffer before
    /// resolving syncs because the queue installs a fence in every output sync even on failure.
    fn tracked_submission(&self) -> bool {
        false
    }
    /// Whether VM_BIND accepts DRM_ASAHI_BIND_SPARSE_TILE. A GPU that returns true must also
    /// report DRM_ASAHI_FEATURE_SPARSE_TILES.
    fn sparse_tiles(&self) -> bool {
        false
    }
    /// Whether SOFT_FAULTS may be advertised when `fault_control` selects soft faults.
    fn soft_faults(&self) -> bool {
        true
    }
    /// Whether new user objects must be populated, cleaned to the point of coherency and pinned
    /// at creation, before any CPU view exists (GPUs whose device is not DMA-coherent and whose
    /// default CPU mappings are write-combined).
    fn prepare_new_objects(&self) -> bool {
        false
    }
    /// The largest VM_BIND batch, if the GPU's UAPI contract bounds it; with a bound, a batch also
    /// needs at least one operation, a non-null pointer and a stride that is a multiple of 8 and at
    /// most a page (EINVAL otherwise). `None` keeps the shared rules.
    fn bind_batch_limit(&self) -> Option<u32> {
        None
    }
    /// Frequency of the CPU timer that GPU timestamps are derived from.
    fn base_clock_hz(&self) -> u32;
    /// Return the GPU address space geometry.
    fn uat_geometry(&self) -> mmu::UatGeometry;
    /// Admit a client's parameter ABI before creating its VM.
    fn admit_vm(&self, _dev: &kernel::device::Device, _params_size: u64, _flags: u32) -> Result {
        Ok(())
    }
    /// GPU VA of each VM's dummy page, which must match the address the firmware was given.
    fn unknown_page(&self) -> u64 {
        self.uat_geometry().unk_page()
    }
    /// Create a new `Vm` with the given range reserved for kernel-managed objects.
    fn new_vm(&self, kernel_range: Range<u64>) -> Result<mmu::Vm>;
    /// Create a VM charged to a DRM file when the backend bounds retained bindings; kernel
    /// memory the backend sizes by the VM's client is charged to `_memory`.
    fn new_vm_for_file(
        &self,
        kernel_range: Range<u64>,
        _file_id: u64,
        _memory: &Arc<crate::memacct::Client>,
    ) -> Result<mmu::Vm> {
        self.new_vm(kernel_range)
    }
    /// Release the backend's handle owner after closing user mapping admission.
    /// Accepted jobs and firmware resource leases retain their own references.
    fn vm_closed(&self, _vm: &mmu::Vm) {}
    /// Whether this GPU backend schedules `DRM_ASAHI_PRIORITY_HIGH` queues.
    fn supports_high_priority(&self) -> bool {
        false
    }
    /// Create a new user command queue.
    fn new_queue(
        &self,
        vm: mmu::Vm,
        ualloc: Arc<Mutex<alloc::DefaultAllocator>>,
        ualloc_priv: Arc<Mutex<alloc::DefaultAllocator>>,
        priority: u32,
        usc_exec_base: u64,
        usage: Arc<crate::usage::Client>,
    ) -> Result<KBox<dyn queue::Queue>>;
    /// Bind a BO range as a firmware- or CPU-written timestamp buffer. With `WindowPermit::Denied`
    /// the buffer must not be mapped in the firmware timestamp window (the file's share of it is
    /// used up): a backend that can only alias it there fails with ENOSPC, as for a full window.
    fn map_timestamp_buffer(
        &self,
        bo: gem::ObjectRef,
        range: Range<usize>,
        window: crate::timestamp::WindowPermit,
    ) -> Result<crate::timestamp::Buffer>;
    /// Size of the fixed firmware range timestamp buffers are aliased in (0: none).
    fn timestamp_window_size(&self) -> u64 {
        0
    }
    /// Pause new legacy GPU jobs and drain admitted / active PMGR busy jobs before sleep.
    /// When `drain_queued` is set (hibernation), drain all queued scheduler jobs before closing
    /// the sleep gate so no job stays parked with live workqueue/event state across freeze.
    fn sleep_pause(&self, _drain_queued: bool) -> Result {
        Ok(())
    }
    /// Resume legacy GPU jobs deferred across system sleep.
    fn sleep_unpause(&self) {}
    /// Prepare the GPU firmware for a firmware-driven system sleep (S2R). `asc_ctl` is the
    /// mapped ASC_CPU_CONTROL register.
    fn sleep_prepare(&self, _asc_ctl: *mut u8) -> Result {
        Err(EBUSY)
    }
    /// Called at suspend_noirq: refuses a sleep that work reached after the prepare.
    fn sleep_seal(&self) -> Result {
        Ok(())
    }
    /// Whether the firmware runs until the sleep's commit, so its power domain must stay on.
    fn sleep_holds_pd(&self) -> bool {
        false
    }
    /// Restart or wake the GPU firmware after a system sleep.
    fn sleep_complete(&self, _start_cpu: &dyn Fn()) {}
    /// Return hibernation freeze/thaw/restore hooks for this backend, if implemented.
    fn hib_ops(&self) -> Option<&dyn HibRestoreContain> {
        None
    }
}

/// Trait used to abstract the firmware/GPU-dependent variants of the GpuManager.
pub(crate) trait GpuManager: Send + Sync {
    /// Update the GPU globals from global info
    ///
    /// TODO: Unclear what can and cannot be updated like this.
    fn update_globals(&self);
    /// Get a reference to the KernelAllocators.
    fn alloc(&self) -> Guard<'_, KernelAllocators, MutexBackend>;
    /// Bind a `Vm` to an available slot and return the `VmBind`.
    fn bind_vm(&self, vm: &mmu::Vm) -> Result<mmu::VmBind>;
    /// Kick the firmware (wake it up if asleep).
    ///
    /// This should be useful to reduce latency on work submission, so we can ask the firmware to
    /// wake up while we do some preparatory work for the work submission.
    fn kick_firmware(&self) -> Result;
    /// Flush the entire firmware cache.
    ///
    /// TODO: Does this actually work?
    fn flush_fw_cache(&self) -> Result;
    /// Handle a GPU work timeout event.
    fn handle_timeout(&self, counter: u32, event_slot: i32, unk: u32);
    /// Handle a GPU fault event.
    fn handle_fault(&self);
    /// Handle a channel error event.
    fn handle_channel_error(
        &self,
        error_type: ChannelErrorType,
        pipe_type: u32,
        event_slot: u32,
        event_value: u32,
    );
    /// Acknowledge a Buffer grow op.
    fn ack_grow(&self, buffer_slot: u32, vm_slot: u32, counter: u32);
    /// Send a firmware control command (secure cache flush).
    fn fwctl(&self, msg: fw::channels::FwCtlMsg) -> Result;
    /// Get the static GPU configuration for this SoC.
    fn get_cfg(&self) -> &'static hw::HwConfig;
    /// Get the dynamic GPU configuration for this SoC.
    fn get_dyncfg(&self) -> &hw::DynConfig;
    /// Register an unused context, with the objects it retains, for invalidation.
    fn free_context(&self, ctx: workqueue::RetiredContext);
    /// Release the queue structures of invalidated contexts after firmware reports that all data
    /// masters are powered off.
    fn fw_power_off(&self);
    /// Record the latest firmware-reported GPU performance state for thermal cooling.
    fn cooling_note_pstate(&self, pstate: u32);
    /// Record the latest firmware-reported GPU utilization (0..=100) for thermal cooling and
    /// refresh firmware globals if the effective P-state ceiling changed.
    fn cooling_note_util(&self, util: u32);
}

/// Hibernation-restore containment, independent of GPU generation.
///
/// A resume from a hibernation image comes up on a fresh warm boot with the
/// coprocessor reset, so the firmware state captured in the image is gone.
/// Before a backend's runtime touches that dead firmware, the PM core's
/// hibernation `.restore_noirq` gives each present GPU backend a chance to
/// mark itself lost: a failed GPU restore then leaves the GPU unusable until
/// reboot while the system stays alive -- never a mailbox poke, a warm
/// restart or a page-table teardown against stale firmware state.
///
/// The default is a no-op, so a generation that has not opted in keeps its
/// current behaviour. A generation opts in by overriding this hook to mark
/// its device lost.
///
/// A generation that can boot its firmware again on the restored kernel's
/// objects also overrides the other hooks: `.freeze` stops the firmware for
/// the image, `.freeze_noirq` copies the memory the image needs to boot it
/// again, and `.thaw` restarts it with its memory intact. On the restored
/// kernel it boots the firmware cold once every device resumed, so that
/// clients keep their contexts. Its containment then only
/// applies to an image that carries no such copy.
pub(crate) trait HibRestoreContain {
    fn hib_restore_contain(&self) {}
    /// `.freeze`: stop the firmware for the image. An error refuses the
    /// hibernation.
    fn hib_freeze(&self) -> Result {
        Ok(())
    }
    /// `.freeze_noirq`: the last step before the image is taken.
    fn hib_freeze_late(&self) {}
    /// `.thaw`: the image is written or the hibernation failed.
    fn hib_thaw(&self) {}
    /// Whether the GPU power domain must stay held across `freeze_noirq..thaw_noirq`
    /// while the firmware stays live for snapshot/thaw.
    fn holds_pd_across_freeze(&self) -> bool {
        false
    }
    /// `.poweroff`: quiesce the firmware before powering off for hibernation.
    fn hib_poweroff(&self) -> Result {
        Ok(())
    }
    /// `.restore`: resume (same-boot `test_resume`) or cold-restart firmware (cold restore).
    fn hib_restore(&self, _start_cpu: &dyn Fn(), _stop_cpu: &dyn Fn()) {}
}

/// Private generic trait for functions that don't need to escape this module.
trait GpuManagerPriv {
    /// Decrement the pending submission counter.
    fn end_op(&self);
    /// Decrement the queued `QueueJob` counter when a legacy scheduler job drops.
    fn end_queued_job(&self);
    /// Decrement the active PMGR busy-job counter after releasing the PMGR busy reference.
    fn end_pmgr_busy(&self);
    /// Decrement the sleep-admitted job counter after PMGR busy ownership has ended.
    fn end_sleep_admit(&self);
}

pub(crate) struct RtkitObject {
    vmap: shmem::VMapOwned<gem::AsahiObject, 0>,
    mapping: mmu::KernelMapping,
}

impl rtkit::Buffer for RtkitObject {
    fn iova(&self) -> Result<usize> {
        Ok(self.mapping.iova() as usize)
    }
    fn buf(&mut self) -> Result<IoSysMap<'_, Region>> {
        Ok(IoSysMap::from(self.vmap.as_view()))
    }
}

#[versions(AGX)]
#[vtable]
impl rtkit::Operations for GpuManager::ver {
    type Data = Arc<GpuManager::ver>;
    type Buffer = RtkitObject;

    // IOVA_KERN_RTKIT_RANGE is in the upper half of the UAT address space.
    const SIGNED_IOVA: bool = true;

    fn recv_message(data: <Self::Data as ForeignOwnable>::Borrowed<'_>, ep: u8, msg: u64) {
        let dev = &data.dev;
        //dev_info!(dev.as_ref(), "RtKit message: {:#x}:{:#x}\n", ep, msg);

        if ep != EP_FIRMWARE || msg != MSG_RX_DOORBELL {
            dev_err!(dev.as_ref(), "Unknown message: {:#x}:{:#x}\n", ep, msg);
            return;
        }

        if data.poll_rx_channels() && data.can_requeue_rx() {
            let manager = Arc::from(data);
            let _ = manager.queue_rx_work();
        }
    }

    fn recv_message_early(
        data: <Self::Data as ForeignOwnable>::Borrowed<'_>,
        ep: u8,
        msg: u64,
    ) -> bool {
        if crate::module_parameters::legacy_rx_fastpath.value() == 0
            || ep != EP_FIRMWARE
            || msg != MSG_RX_DOORBELL
            || legacy_rx::get().is_none()
        {
            return false;
        }

        let manager = Arc::from(data);
        manager.queue_rx_work()
    }

    fn crashed(data: <Self::Data as ForeignOwnable>::Borrowed<'_>, _crashlog: Option<&[u8]>) {
        let dev = &data.dev;

        data.crashed.store(true, Ordering::Relaxed);

        if debug_enabled(DebugFlags::OopsOnGpuCrash) {
            panic!("GPU firmware crashed");
        } else {
            dev_err!(dev.as_ref(), "GPU firmware crashed, failing all jobs\n");
            data.event_manager.fail_all(workqueue::WorkError::NoDevice);
        }
    }

    fn shmem_alloc(
        data: <Self::Data as ForeignOwnable>::Borrowed<'_>,
        size: usize,
    ) -> Result<Self::Buffer> {
        let dev = &data.dev;
        mod_dev_dbg!(dev, "shmem_alloc() {:#x} bytes\n", size);

        let mut obj = gem::new_kernel_object(dev, size)?;
        let vmap = obj.gem.owned_vmap::<0>()?;
        let mapping = obj.map_into_range(
            data.uat.kernel_vm(),
            IOVA_KERN_RTKIT_RANGE,
            mmu::UAT_PGSZ as u64,
            mmu::PROT_FW_SHARED_RW,
            true,
        )?;
        mod_dev_dbg!(dev, "shmem_alloc() -> VA {:#x}\n", mapping.iova());
        Ok(RtkitObject { vmap, mapping })
    }
}

#[versions(AGX)]
impl GpuManager::ver {
    fn poll_rx_channels(&self) -> bool {
        let mut ch = self.rx_channels.lock();

        let mut more_work = false;
        more_work |= ch.fw_log.poll();
        more_work |= ch.ktrace.poll();
        more_work |= ch.stats.poll();
        more_work |= ch.event.poll();
        more_work
    }

    fn can_requeue_rx(&self) -> bool {
        !self.crashed.load(Ordering::Acquire) && !self.sleep_sealed.load(Ordering::Acquire)
    }

    /// Coalesce doorbells without losing the one arriving as work returns.
    fn queue_rx_work(self: Arc<Self>) -> bool {
        loop {
            let state = self
                .rx_work_state
                .fetch_or(RX_WORK_PENDING, Ordering::AcqRel);
            if state & RX_WORK_RUNNING != 0 {
                return true;
            }
            if self
                .rx_work_state
                .compare_exchange(
                    state | RX_WORK_PENDING,
                    state | RX_WORK_PENDING | RX_WORK_RUNNING,
                    Ordering::AcqRel,
                    Ordering::Acquire,
                )
                .is_err()
            {
                continue;
            }

            let Some(queue) = legacy_rx::get() else {
                self.rx_work_state.store(0, Ordering::Release);
                return false;
            };
            return match queue.enqueue(self) {
                Ok(()) => true,
                Err(manager) => {
                    manager.rx_work_state.store(0, Ordering::Release);
                    false
                }
            };
        }
    }

    /// Create a new GpuManager of this version/GPU combination.
    #[inline(never)]
    pub(crate) fn new(
        dev: &AsahiDrmDevice,
        res: &regs::Resources<'_>,
        cfg: &'static hw::HwConfig,
        clpc: Option<ClpcCap>,
    ) -> Result<Arc<GpuManager::ver>> {
        let uat = Self::make_uat(dev, cfg)?;
        let mgr = Self::build_graph(dev, res, cfg, uat, GraphProfile::Native, clpc)?;
        let rtkit =
            rtkit::RtKit::<GpuManager::ver>::new(dev.as_ref().as_ref(), None, 0, mgr.clone())?;

        *mgr.rtkit.lock() = Some(rtkit);

        {
            let mut rxc = mgr.rx_channels.lock();
            rxc.event.set_manager(mgr.clone());
            rxc.stats.set_manager(mgr.clone());
        }

        Ok(mgr)
    }

    /// Build the manager and its firmware records without attaching RTKit.
    #[inline(never)]
    pub(crate) fn build_graph(
        dev: &AsahiDrmDevice,
        res: &regs::Resources<'_>,
        cfg: &'static hw::HwConfig,
        uat: KBox<mmu::Uat>,
        profile: GraphProfile,
        clpc: Option<ClpcCap>,
    ) -> Result<Arc<GpuManager::ver>> {
        let dyncfg = Self::make_dyncfg(dev, res, cfg, &uat)?;
        let (private_end, timestamp_range, shared_wc) = match profile {
            GraphProfile::Native => (IOVA_KERN_PRIV_RANGE.end, IOVA_KERN_TIMESTAMP_RANGE, false),
            #[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
            GraphProfile::G14V27_2 => (
                IOVA_G14_V27_2_TIMESTAMP_RANGE.start,
                IOVA_G14_V27_2_TIMESTAMP_RANGE,
                true,
            ),
        };

        let mut alloc = KernelAllocators {
            private: alloc::DefaultAllocator::new(
                dev,
                uat.kernel_vm(),
                IOVA_KERN_PRIV_RANGE.start..private_end,
                0x80,
                mmu::PROT_FW_PRIV_RW,
                1024 * 1024,
                true,
                fmt!("Kernel Private"),
                true,
            )?,
            shared: alloc::DefaultAllocator::new(
                dev,
                uat.kernel_vm(),
                IOVA_KERN_SHARED_RANGE,
                0x80,
                mmu::PROT_FW_SHARED_RW,
                1024 * 1024,
                true,
                fmt!("Kernel Shared"),
                false,
            )?
            .with_wc(shared_wc),
            shared_ro: alloc::DefaultAllocator::new(
                dev,
                uat.kernel_vm(),
                IOVA_KERN_SHARED_RO_RANGE,
                0x80,
                mmu::PROT_FW_SHARED_RO,
                64 * 1024,
                true,
                fmt!("Kernel RO Shared"),
                false,
            )?,
            gpu: alloc::DefaultAllocator::new(
                dev,
                uat.kernel_vm(),
                IOVA_KERN_GPU_RANGE,
                0x80,
                mmu::PROT_GPU_FW_SHARED_RW,
                64 * 1024,
                true,
                fmt!("Kernel GPU Shared"),
                false,
            )?
            .with_wc(shared_wc),
            gpu_ro: alloc::DefaultAllocator::new(
                dev,
                uat.kernel_vm(),
                IOVA_KERN_GPU_RO_RANGE,
                0x80,
                mmu::PROT_GPU_RO_FW_PRIV_RW,
                1024 * 1024,
                true,
                fmt!("Kernel GPU RO Shared"),
                true,
            )?,
            private_flushed: FlushedGarbage::default(),
            gpu_ro_flushed: FlushedGarbage::default(),
        };

        let event_manager = Self::make_event_manager(&mut alloc)?;
        let mut initdata = Self::make_initdata(dev, cfg, &dyncfg, &mut alloc)?;

        initdata.runtime_pointers.buffer_mgr_ctl_low_mapping =
            Some(initdata.runtime_pointers.buffer_mgr_ctl.map_at(
                uat.kernel_lower_vm(),
                IOVA_KERN_GPU_BUFMGR_LOW,
                mmu::PROT_GPU_SHARED_RW,
                false,
            )?);
        initdata.runtime_pointers.buffer_mgr_ctl_high_mapping =
            Some(initdata.runtime_pointers.buffer_mgr_ctl.map_at(
                uat.kernel_vm(),
                IOVA_KERN_GPU_BUFMGR_HIGH,
                mmu::PROT_FW_SHARED_RW,
                false,
            )?);

        let cooling = match profile {
            GraphProfile::Native => ThermalCooling::new(dev.as_ref().as_ref(), &dyncfg.pwr),
            #[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
            GraphProfile::G14V27_2 => None,
        };

        let mut mgr = Self::make_mgr(
            dev,
            cfg,
            dyncfg,
            clpc,
            cooling,
            uat,
            alloc,
            event_manager,
            initdata,
            timestamp_range,
        )?;

        {
            let fwctl = mgr.fwctl_channel.lock();
            let p_fwctl = fwctl.to_raw();
            core::mem::drop(fwctl);

            mgr.as_mut()
                .initdata_mut()
                .fw_status
                .with_mut(|raw, _inner| {
                    raw.fwctl_channel = p_fwctl;
                });
        }

        {
            let txc = mgr.tx_channels.lock();
            let p_device_control = txc.device_control.to_raw();
            core::mem::drop(txc);

            let rxc = mgr.rx_channels.lock();
            let p_event = rxc.event.to_raw();
            let p_fw_log = rxc.fw_log.to_raw();
            let p_ktrace = rxc.ktrace.to_raw();
            let p_stats = rxc.stats.to_raw();
            let p_fwlog_buf = rxc.fw_log.get_buf();
            core::mem::drop(rxc);

            mgr.as_mut()
                .initdata_mut()
                .runtime_pointers
                .with_mut(|raw, _inner| {
                    raw.device_control = p_device_control;
                    raw.event = p_event;
                    raw.fw_log = p_fw_log;
                    raw.ktrace = p_ktrace;
                    raw.stats = p_stats;
                    raw.fwlog_buf = Some(p_fwlog_buf);
                });
        }

        let mut p_pipes: KVec<fw::initdata::raw::PipeChannels::ver> = KVec::new();

        for ((v, f), c) in mgr
            .pipes
            .vtx
            .iter()
            .zip(&mgr.pipes.frag)
            .zip(&mgr.pipes.comp)
        {
            let vtx = v.lock().to_raw();
            let frag = f.lock().to_raw();
            let comp = c.lock().to_raw();
            p_pipes.push(
                fw::initdata::raw::PipeChannels::ver { vtx, frag, comp },
                GFP_KERNEL,
            )?;
        }

        mgr.as_mut()
            .initdata_mut()
            .runtime_pointers
            .with_mut(|raw, _inner| {
                for (i, p) in p_pipes.into_iter().enumerate() {
                    raw.pipes[i].vtx = p.vtx;
                    raw.pipes[i].frag = p.frag;
                    raw.pipes[i].comp = p.comp;
                }
            });

        // The 27.2 root publishes its own register table (gpu/v27_2.rs).
        let map_registers = matches!(profile, GraphProfile::Native);
        for (i, map) in cfg.io_mappings.iter().enumerate() {
            if let Some(map) = map.as_ref().filter(|_| map_registers) {
                Self::iomap(&mut mgr, cfg, i, map)?;
            }
        }

        #[ver(V >= V13_0B4)]
        if let Some(base) = cfg.sram_base.filter(|_| map_registers) {
            let size = cfg.sram_size.unwrap();
            let iova = mgr.as_mut().alloc_mmio_iova(size);

            let mapping = mgr.uat.kernel_vm().map_io(
                dev.as_ref().as_ref(),
                iova,
                base,
                size,
                mmu::PROT_FW_SHARED_RW,
            )?;

            mgr.as_mut()
                .initdata_mut()
                .runtime_pointers
                .hwdata_b
                .with_mut(|raw, _| {
                    raw.sgx_sram_ptr = U64(mapping.iova());
                });

            mgr.as_mut().io_mappings_mut().push(mapping, GFP_KERNEL)?;
        }

        Ok(Arc::from(mgr))
    }

    /// Return a mutable reference to the initdata member
    fn initdata_mut(
        self: Pin<&mut Self>,
    ) -> &mut fw::types::GpuObject<fw::initdata::InitData::ver> {
        // SAFETY: initdata does not require structural pinning.
        unsafe { &mut self.get_unchecked_mut().initdata }
    }

    /// Return a mutable reference to the io_mappings member
    fn io_mappings_mut(self: Pin<&mut Self>) -> &mut KVec<mmu::KernelMapping> {
        // SAFETY: io_mappings does not require structural pinning.
        unsafe { &mut self.get_unchecked_mut().io_mappings }
    }

    /// Allocate an MMIO iova range
    fn alloc_mmio_iova(self: Pin<&mut Self>, size: usize) -> u64 {
        // SAFETY: next_mmio_iova does not require structural pinning.
        let next_ref = unsafe { &mut self.get_unchecked_mut().next_mmio_iova };

        let addr = *next_ref;
        let next = addr + (size + mmu::UAT_PGSZ) as u64;

        assert!(next <= IOVA_KERN_MMIO_RANGE.end);

        *next_ref = next;

        addr
    }

    /// Build the entire GPU InitData structure tree and return it as a boxed GpuObject.
    fn make_initdata(
        dev: &AsahiDrmDevice,
        cfg: &'static hw::HwConfig,
        dyncfg: &hw::DynConfig,
        alloc: &mut KernelAllocators,
    ) -> Result<KBox<fw::types::GpuObject<fw::initdata::InitData::ver>>> {
        let mut builder = initdata::InitDataBuilder::ver::new(dev, alloc, cfg, dyncfg);
        builder.build()
    }

    /// Create a fresh boxed Uat instance.
    ///
    /// Force disable inlining to avoid blowing up the stack.
    #[inline(never)]
    fn make_uat(dev: &AsahiDrmDevice, cfg: &'static hw::HwConfig) -> Result<KBox<mmu::Uat>> {
        // G14X has a new thing in the Scene structure that unfortunately requires
        // write access from user contexts. Hopefully it's not security-sensitive.
        #[ver(G >= G14X)]
        let map_kernel_to_user = true;
        #[ver(G < G14X)]
        let map_kernel_to_user = false;

        Ok(KBox::new(
            mmu::Uat::new(
                dev.into(),
                mmu::UatGeometry {
                    ias: cfg.uat_ias,
                    oas: cfg.uat_oas,
                },
                map_kernel_to_user,
                mmu::UatFirmware::Handoff,
                mmu::UatQuirks::DEFAULT,
            )?,
            GFP_KERNEL,
        )?)
    }

    /// Actually create the final GpuManager instance, as a UniqueArc.
    ///
    /// Force disable inlining to avoid blowing up the stack.
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn make_mgr(
        dev: &AsahiDrmDevice,
        cfg: &'static hw::HwConfig,
        dyncfg: KBox<hw::DynConfig>,
        clpc: Option<ClpcCap>,
        cooling: Option<ThermalCooling>,
        uat: KBox<mmu::Uat>,
        mut alloc: KernelAllocators,
        event_manager: Arc<event::EventManager>,
        initdata: KBox<fw::types::GpuObject<fw::initdata::InitData::ver>>,
        timestamp_range: Range<u64>,
    ) -> Result<Pin<UniqueArc<GpuManager::ver>>> {
        let mut pipes = PipeChannels::ver {
            vtx: KVec::new(),
            frag: KVec::new(),
            comp: KVec::new(),
        };

        for _i in 0..=NUM_PIPES - 1 {
            pipes.vtx.push(
                KBox::pin_init(
                    new_mutex!(
                        channel::PipeChannel::ver::new(dev.into(), &mut alloc)?,
                        "pipe_vtx",
                    ),
                    GFP_KERNEL,
                )?,
                GFP_KERNEL,
            )?;
            pipes.frag.push(
                KBox::pin_init(
                    new_mutex!(
                        channel::PipeChannel::ver::new(dev.into(), &mut alloc)?,
                        "pipe_frag",
                    ),
                    GFP_KERNEL,
                )?,
                GFP_KERNEL,
            )?;
            pipes.comp.push(
                KBox::pin_init(
                    new_mutex!(
                        channel::PipeChannel::ver::new(dev.into(), &mut alloc)?,
                        "pipe_comp",
                    ),
                    GFP_KERNEL,
                )?,
                GFP_KERNEL,
            )?;
        }

        let fwctl_channel = channel::FwCtlChannel::new(dev.into(), &mut alloc)?;

        let buffer_mgr = buffer::BufferManager::ver::new()?;
        let event_manager_clone = event_manager.clone();
        let buffer_mgr_clone = buffer_mgr.clone();
        let mut frequencies_hz = KVec::with_capacity(dyncfg.pwr.perf_states.len(), GFP_KERNEL)?;
        for state in &dyncfg.pwr.perf_states {
            frequencies_hz.push(u64::from(state.freq_hz), GFP_KERNEL)?;
        }
        let stats_snap = Arc::new(
            stats::StatsSnapshot {
                frequencies_hz,
                ..Default::default()
            },
            GFP_KERNEL,
        )?;
        let stats_snap_clone = stats_snap.clone();
        // Per-device raw statistics snapshot, shared with the debugfs export.
        let raw_stats_snap = Arc::pin_init(
            new_spinlock!(stats_raw::RawStatsSnapshot::default(), "aurora_stats_raw"),
            GFP_KERNEL,
        )?;
        let raw_stats_snap_clone = raw_stats_snap.clone();
        let alloc_ref = &mut alloc;
        let rx_channels = KBox::init(
            try_init!(RxChannels::ver {
                event: channel::EventChannel::ver::new(
                    dev.into(),
                    alloc_ref,
                    event_manager_clone,
                    buffer_mgr_clone,
                )?,
                fw_log: channel::FwLogChannel::new(dev.into(), alloc_ref)?,
                ktrace: channel::KTraceChannel::new(dev.into(), alloc_ref)?,
                stats: channel::StatsChannel::ver::new(
                    dev.into(),
                    alloc_ref,
                    stats_snap_clone,
                    raw_stats_snap_clone,
                    u64::from(cfg.base_clock_hz),
                )?,
            }),
            GFP_KERNEL,
        )?;

        let alloc_ref = &mut alloc;
        let tx_channels = KBox::init(
            try_init!(TxChannels::ver {
                device_control: channel::DeviceControlChannel::ver::new(dev.into(), alloc_ref)?,
            }),
            GFP_KERNEL,
        )?;

        let sleep_fence_ctx =
            dma_fence::FenceContexts::new(1, SLEEP_GATE_NAME, SLEEP_GATE_CLASS_KEY)?;

        let last_ceiling_pstate = AtomicU32::new(dyncfg.pwr.perf_max_pstate);

        let x = UniqueArc::pin_init(
            try_pin_init!(GpuManager::ver {
                dev: dev.into(),
                cfg,
                dyncfg: KBox::<hw::DynConfig>::into_inner(dyncfg),
                clpc,
                cooling,
                last_ceiling_pstate,
                initdata: KBox::<fw::types::GpuObject<fw::initdata::InitData::ver>>::into_inner(initdata),
                uat: KBox::<mmu::Uat>::into_inner(uat),
                timestamp_range,
                io_mappings: KVec::new(),
                next_mmio_iova: IOVA_KERN_MMIO_RANGE.start,
                rtkit <- new_mutex!(None, "rtkit"),
                sleep_stop <- new_mutex!(None, "sleep_stop"),
                sleep_sealed: AtomicBool::new(false),
                queued_jobs: AtomicU32::new(0),
                pmgr_active_jobs: AtomicU32::new(0),
                sleep_admitted_jobs: AtomicU32::new(0),
                sleep_gate <- new_spinlock!(
                    SleepGateState {
                        paused: false,
                        fence: None,
                    },
                    "sleep_gate"
                ),
                sleep_fence_ctx,
                hib_frozen: AtomicBool::new(false),
                hib_rx_held: AtomicBool::new(false),
                hib_tables <- new_mutex!(None, "hib_tables"),
                crashed: AtomicBool::new(false),
                retained_on_shutdown: AtomicBool::new(false),
                sleep_parked: AtomicBool::new(false),
                sleep_commit: AtomicPtr::new(core::ptr::null_mut()),
                garbage_held: AtomicBool::new(false),
                event_manager,
                stats: stats_snap.clone(),
                raw_stats: raw_stats_snap.clone(),
                alloc <- new_mutex!(alloc, "alloc"),
                fwctl_channel <- new_mutex!(fwctl_channel, "fwctl_channel"),
                rx_channels <- new_mutex!(KBox::<RxChannels::ver>::into_inner(rx_channels), "rx_channels"),
                rx_work_state: AtomicU32::new(0),
                rx_pace: legacy_rx::RxPace::new(),
                rx_work <- new_work!("GpuManager::rx_work"),
                tx_channels <- new_mutex!(KBox::<TxChannels::ver>::into_inner(tx_channels), "tx_channels"),
                pipes,
                buffer_mgr,
                ids: Default::default(),
                garbage_contexts <- new_mutex!(KVec::new(), "garbage_contexts"),
                powered_contexts <- new_mutex!(KVec::new(), "powered_contexts"),
                fault_log <- new_spinlock!(FaultLogState::default(), "fault_log"),
            }),
            GFP_KERNEL,
        )?;

        Ok(x)
    }

    fn load_hwdata_blob(dev: AsahiDevice, name: &CStr, size_name: &CStr) -> Result<KVVec<u8>> {
        let of_node = dev.as_ref().as_ref().of_node().ok_or(EINVAL)?;
        let size: usize = dev
            .as_ref()
            .as_ref()
            .fwnode()
            .ok_or(ENOENT)?
            .property_read::<u32>(size_name)
            .or(0)
            .try_into()?;
        let res = of_node.reserved_mem_region_to_resource_byname(name)?;
        // SAFETY: No dma here, just loading init data.
        let mem = unsafe { Mem::try_new(res, (MemFlag::WB).into())? };
        if size > mem.size() {
            return Err(ENOENT);
        }
        // SAFETY: trusting the bootloader to fill it out correctly
        let blob_sl = unsafe { slice::from_raw_parts(mem.ptr(), size) };
        let mut blob = KVVec::new();
        blob.extend_from_slice(blob_sl, GFP_KERNEL)?;
        Ok(blob)
    }

    /// Fetch and validate the GPU dynamic configuration from the device tree and hardware.
    ///
    /// Force disable inlining to avoid blowing up the stack.
    #[inline(never)]
    fn make_dyncfg(
        dev: &AsahiDrmDevice,
        res: &regs::Resources<'_>,
        cfg: &'static hw::HwConfig,
        uat: &mmu::Uat,
    ) -> Result<KBox<hw::DynConfig>> {
        let gpu_id = res.get_gpu_id()?;

        dev_dbg!(dev.as_ref(), "GPU Information:\n");
        dev_dbg!(
            dev.as_ref(),
            "  Type: {:?}{:?}\n",
            gpu_id.gpu_gen,
            gpu_id.gpu_variant
        );
        dev_dbg!(dev.as_ref(), "  Clusters: {}\n", gpu_id.num_clusters);
        dev_dbg!(
            dev.as_ref(),
            "  Cores: {} ({})\n",
            gpu_id.num_cores,
            gpu_id.num_cores * gpu_id.num_clusters
        );
        dev_dbg!(
            dev.as_ref(),
            "  Frags: {} ({})\n",
            gpu_id.num_frags,
            gpu_id.num_frags * gpu_id.num_clusters
        );
        dev_dbg!(
            dev.as_ref(),
            "  GPs: {} ({})\n",
            gpu_id.num_gps,
            gpu_id.num_gps * gpu_id.num_clusters
        );
        dev_dbg!(dev.as_ref(), "  Core masks: {:#x?}\n", gpu_id.core_masks);
        dev_dbg!(
            dev.as_ref(),
            "  Active cores: {}\n",
            gpu_id.total_active_cores
        );

        dev_dbg!(dev.as_ref(), "Getting configuration from device tree...\n");
        let pwr_cfg = hw::PwrConfig::load(dev.as_ref().as_ref(), cfg)?;
        dev_dbg!(dev.as_ref(), "Dynamic configuration fetched\n");

        if gpu_id.gpu_gen != cfg.gpu_gen || gpu_id.gpu_variant != cfg.gpu_variant {
            dev_err!(
                dev.as_ref(),
                "GPU type mismatch (expected {:?}{:?}, found {:?}{:?})\n",
                cfg.gpu_gen,
                cfg.gpu_variant,
                gpu_id.gpu_gen,
                gpu_id.gpu_variant
            );
            return Err(EIO);
        }
        if gpu_id.num_clusters > cfg.max_num_clusters {
            dev_err!(
                dev.as_ref(),
                "Too many clusters ({} > {})\n",
                gpu_id.num_clusters,
                cfg.max_num_clusters
            );
            return Err(EIO);
        }
        if gpu_id.num_cores > cfg.max_num_cores {
            dev_err!(
                dev.as_ref(),
                "Too many cores ({} > {})\n",
                gpu_id.num_cores,
                cfg.max_num_cores
            );
            return Err(EIO);
        }
        if gpu_id.num_frags > cfg.max_num_frags {
            dev_err!(
                dev.as_ref(),
                "Too many frags ({} > {})\n",
                gpu_id.num_frags,
                cfg.max_num_frags
            );
            return Err(EIO);
        }
        if gpu_id.num_gps > cfg.max_num_gps {
            dev_err!(
                dev.as_ref(),
                "Too many GPs ({} > {})\n",
                gpu_id.num_gps,
                cfg.max_num_gps
            );
            return Err(EIO);
        }

        let fwnode = dev.as_ref().as_ref().fwnode().ok_or(ENOENT)?;

        Ok(KBox::new(
            hw::DynConfig {
                pwr: pwr_cfg,
                uat_ttb_base: uat.ttb_base(),
                id: gpu_id,
                firmware_version: fwnode
                    .property_read_array_vec(c_str!("apple,firmware-version"), 3)?
                    .or(kernel::kvec![0; 3]?),

                hw_data_a: Self::load_hwdata_blob(
                    dev.into(),
                    c_str!("hw-cal-a"),
                    c_str!("debug,hw-cal-a-size"),
                )
                .unwrap_or(KVVec::new()),
                hw_data_b: Self::load_hwdata_blob(
                    dev.into(),
                    c_str!("hw-cal-b"),
                    c_str!("debug,hw-cal-b-size"),
                )
                .unwrap_or(KVVec::new()),
                hw_globals: Self::load_hwdata_blob(
                    dev.into(),
                    c_str!("globals"),
                    c_str!("debug,globals-size"),
                )
                .unwrap_or(KVVec::new()),
            },
            GFP_KERNEL,
        )?)
    }

    /// Create the global GPU event manager, and return an `Arc<>` to it.
    fn make_event_manager(alloc: &mut KernelAllocators) -> Result<Arc<event::EventManager>> {
        Ok(Arc::new(event::EventManager::new(alloc)?, GFP_KERNEL)?)
    }

    /// Create a new MMIO mapping and add it to the mappings list in initdata at the specified
    /// index.
    fn iomap(
        this: &mut Pin<UniqueArc<GpuManager::ver>>,
        cfg: &'static hw::HwConfig,
        index: usize,
        map: &hw::IOMapping,
    ) -> Result {
        let dies = if map.per_die {
            cfg.num_dies as usize
        } else {
            1
        };

        let off = map.base & mmu::UAT_PGMSK;
        let base = map.base - off;
        let end = (map.base + map.size + mmu::UAT_PGMSK) & !mmu::UAT_PGMSK;
        let map_size = end - base;

        // Array mappings must be aligned
        assert!((off == 0 && map_size == map.size) || (map.count == 1 && !map.per_die));
        assert!(map.count > 0);

        let iova = this.as_mut().alloc_mmio_iova(map_size * map.count * dies);
        let mut cur_iova = iova;

        for die in 0..dies {
            for i in 0..map.count {
                let phys_off = die * 0x20_0000_0000 + i * map.stride;

                let mapping = this.uat.kernel_vm().map_io(
                    this.dev.as_ref().as_ref(),
                    cur_iova,
                    base + phys_off,
                    map_size,
                    if map.writable {
                        mmu::PROT_FW_MMIO_RW
                    } else {
                        mmu::PROT_FW_MMIO_RO
                    },
                )?;

                this.as_mut().io_mappings_mut().push(mapping, GFP_KERNEL)?;
                cur_iova += map_size as u64;
            }
        }

        this.as_mut()
            .initdata_mut()
            .runtime_pointers
            .hwdata_b
            .with_mut(|raw, _| {
                raw.io_mappings[index] = fw::initdata::raw::IOMapping {
                    phys_addr: U64(map.base as u64),
                    virt_addr: U64(iova + off as u64),
                    total_size: (map.size * map.count * dies) as u32,
                    element_size: map.size as u32,
                    readwrite: U64(u64::from(map.writable)),
                };
            });

        Ok(())
    }

    /// Mark work associated with currently in-progress event slots as failed, after a fault or
    /// timeout.
    fn mark_pending_events(
        &self,
        culprit_slot: Option<u32>,
        error: workqueue::WorkError,
        log: bool,
    ) {
        if log {
            dev_err!(self.dev.as_ref(), "  Pending events:\n");
        }

        self.initdata.globals.with(|raw, _inner| {
            for (index, i) in raw.pending_stamps.iter().enumerate() {
                let info = i.info.load(Ordering::Relaxed);
                let wait_value = i.wait_value.load(Ordering::Relaxed);

                if info & 1 != 0 {
                    #[ver(V >= V13_5)]
                    let slot = (info >> 4) & 0x7f;
                    #[ver(V < V13_5)]
                    let slot = (info >> 3) & 0x7f;
                    #[ver(V >= V13_5)]
                    let flags = info & 0xf;
                    #[ver(V < V13_5)]
                    let flags = info & 0x7;
                    if log {
                        dev_err!(
                            self.dev.as_ref(),
                            "    [{}:{}] flags={} value={:#x}\n",
                            index,
                            slot,
                            flags,
                            wait_value
                        );
                    }
                    let error = if culprit_slot.is_some() && culprit_slot != Some(slot) {
                        workqueue::WorkError::Killed
                    } else {
                        error
                    };
                    self.event_manager.mark_error(slot, wait_value, error);
                    i.info.store(0, Ordering::Relaxed);
                    i.wait_value.store(0, Ordering::Relaxed);
                }
            }
        });
    }

    /// Rate-limit the GPU fault / timeout / channel-error reports.
    ///
    /// Returns `(log, suppressed)`: when `log` is true the caller should emit the
    /// full report, and `suppressed` is the number of reports dropped since the
    /// last emitted one (so the coalesced count can be surfaced). The fault is
    /// always handled and recovered regardless of whether it is logged.
    pub(crate) fn fault_log_ratelimit(&self) -> (bool, u32) {
        // Anyone debugging the GPU sets VerboseFaults and wants every report, so
        // never throttle in that case; just drain any coalesced count.
        if debug_enabled(DebugFlags::VerboseFaults) {
            let mut state = self.fault_log.lock();
            let suppressed = state.suppressed;
            state.suppressed = 0;
            return (true, suppressed);
        }

        let now = Instant::<Monotonic>::now();
        let mut state = self.fault_log.lock();
        let throttled = match &state.last {
            Some(last) => last.elapsed() < FAULT_LOG_INTERVAL,
            None => false,
        };
        if throttled {
            state.suppressed = state.suppressed.saturating_add(1);
            (false, 0)
        } else {
            let suppressed = state.suppressed;
            state.suppressed = 0;
            state.last = Some(now);
            (true, suppressed)
        }
    }

    /// Fetch the GPU MMU fault information from the hardware registers.
    fn get_fault_info(&self, log: bool) -> Option<regs::FaultInfo> {
        // TODO: handle differently
        let guard = self.dev.registration_guard()?;

        guard.registration_data_with(|reg_data| {
            let res = &reg_data.resources;

            let info = res.get_fault_info(self.cfg);
            if let Some(fault) = &info {
                if log {
                    dev_err!(self.dev.as_ref(), "  Fault info: {:#x?}\n", fault);
                }
            }
            info
        })
    }

    /// Resume the GPU firmware after it halts (due to a timeout, fault, or request).
    fn recover(&self, log: bool) {
        self.initdata.fw_status.with(|raw, _inner| {
            let halt_count = raw.flags.halt_count.load(Ordering::Relaxed);
            let mut halted = raw.flags.halted.load(Ordering::Relaxed);
            if log {
                dev_err!(self.dev.as_ref(), "  Halt count: {}\n", halt_count);
                dev_err!(self.dev.as_ref(), "  Halted: {}\n", halted);
            }

            if halted == 0 {
                let start = Instant::<Monotonic>::now();
                while start.elapsed() < HALT_ENTER_TIMEOUT {
                    halted = raw.flags.halted.load(Ordering::Relaxed);
                    if halted != 0 {
                        break;
                    }
                    mem::sync();
                }
                halted = raw.flags.halted.load(Ordering::Relaxed);
            }

            if debug_enabled(DebugFlags::NoGpuRecovery) {
                dev_crit!(
                    self.dev.as_ref(),
                    "  GPU recovery is disabled, wedging forever!\n"
                );
            } else if halted != 0 {
                if log {
                    dev_err!(self.dev.as_ref(), "  Attempting recovery...\n");
                }
                raw.flags.halted.store(0, Ordering::SeqCst);
                raw.flags.resume.store(1, Ordering::SeqCst);
            } else {
                dev_err!(self.dev.as_ref(), "  Cannot recover.\n");
            }
        });
    }

    /// Return the packed GPU enabled core masks.
    // Only used for some versions
    #[allow(dead_code)]
    pub(crate) fn core_masks_packed(&self) -> &[u32] {
        self.dyncfg.id.core_masks_packed.as_slice()
    }

    /// Kick a submission pipe for a submitted job to tell the firmware to start processing it.
    pub(crate) fn run_job(&self, job: workqueue::JobSubmission::ver<'_>) -> Result {
        mod_dev_dbg!(self.dev, "GPU: run_job\n");

        if self.is_crashed() {
            job.abort_with_error(workqueue::WorkError::NoDevice);
            return Err(ENODEV);
        }

        let pipe_type = job.pipe_type();
        mod_dev_dbg!(self.dev, "GPU: run_job: pipe_type={:?}\n", pipe_type);

        let pipes = match pipe_type {
            PipeType::Vertex => &self.pipes.vtx,
            PipeType::Fragment => &self.pipes.frag,
            PipeType::Compute => &self.pipes.comp,
        };

        let index: usize = job.priority() as usize;
        let Some(pipe) = pipes.get(index) else {
            job.abort_with_error(workqueue::WorkError::Unknown);
            return Err(EIO);
        };
        let mut pipe = pipe.lock();

        mod_dev_dbg!(self.dev, "GPU: run_job: run()\n");
        if let Err(err) = job.run(&mut pipe) {
            self.crashed.store(true, Ordering::Release);
            dev_err!(
                self.dev.as_ref(),
                "GPU: pipe {:?} TX send failed ({:?}), marking GPU crashed\n",
                pipe_type,
                err
            );
            return Err(err);
        }
        mod_dev_dbg!(self.dev, "GPU: run_job: ring doorbell\n");

        self.ring_doorbell(MSG_TX_DOORBELL | pipe_type as u64 | ((index as u64) << 2))?;
        mod_dev_dbg!(self.dev, "GPU: run_job: done\n");

        Ok(())
    }

    /// Fail all active workqueues after the GPU has been marked crashed.
    ///
    /// Callers must not hold any `WorkQueue::inner` lock.
    pub(crate) fn fail_all_workqueues(&self) {
        self.event_manager.fail_all(workqueue::WorkError::NoDevice);
    }

    pub(crate) fn track_queued_job(self: &Arc<GpuManager::ver>) -> Result<QueuedJobGuard> {
        // Check `sleep_gate()` under `self.rtkit` before allocating workqueue
        // events or pushing a `QueueJob` to `drm_sched` so a sealed hibernation
        // quiesce/cold-restart can never race with submission, while keeping
        // `initdata.globals.pending_submissions` and firmware kicks deferred to
        // `QueueJob::run()`.
        let mut rtkit = self.rtkit.lock();
        let rtk = rtkit.as_mut().as_pin_mut().ok_or(ENODEV)?;
        self.sleep_gate(rtk)?;
        self.queued_jobs.fetch_add(1, Ordering::AcqRel);
        Ok(QueuedJobGuard { mgr: self.clone() })
    }

    pub(crate) fn try_admit_for_sleep(
        self: &Arc<GpuManager::ver>,
    ) -> core::result::Result<SleepAdmitGuard, dma_fence::Fence> {
        let gate = self.sleep_gate.lock();
        if gate.paused {
            if let Some(fence) = gate.fence.as_ref() {
                return Err(dma_fence::Fence::from_fence(fence));
            }
        }
        // Increment while holding `sleep_gate` so a concurrent `sleep_pause()`
        // either observes this admitted job or closes the gate before us.
        self.sleep_admitted_jobs.fetch_add(1, Ordering::AcqRel);
        Ok(SleepAdmitGuard { mgr: self.clone() })
    }

    pub(crate) fn acquire_pmgr_busy(self: &Arc<GpuManager::ver>) -> Result<PmgrBusyGuard> {
        if self.is_crashed() {
            return Err(ENODEV);
        }

        // Count the job before confirming PMGR rails so concurrent sleep drain
        // never observes zero while `apple_pmgr_gpu_busy_get()` is in flight.
        if self.pmgr_active_jobs.fetch_add(1, Ordering::AcqRel) == 0 {
            self.report_clpc_activity();
        }
        match crate::pmgr::GpuBusy::acquire() {
            Ok(busy) => Ok(PmgrBusyGuard {
                busy: Some(busy),
                mgr: self.clone(),
            }),
            Err(err) => {
                self.end_pmgr_busy();
                Err(err)
            }
        }
    }

    /// Computes the combined CLPC and thermal-cooling P-state ceiling, or `None` when neither
    /// controller is attached.
    fn desired_ceiling_pstate(&self) -> Option<u32> {
        let pwr = &self.dyncfg.pwr;
        let clpc = self.clpc.as_ref().map(|clpc| {
            let (level, max_level) = clpc.level();
            clpc_ceiling(pwr.perf_max_pstate, level, max_level)
        });
        let cooling = self.cooling.as_ref().map(ThermalCooling::ceiling_pstate);
        effective_ceiling_pstate(pwr.perf_base_pstate, pwr.perf_max_pstate, clpc, cooling)
    }

    /// Tells the CLPC and thermal cooling device whether any job is on the GPU, after
    /// `pmgr_active_jobs` left or reached zero. Edges race on different CPUs, so the count is read
    /// again after each report: whoever reports last reports the current state.
    fn report_clpc_activity(&self) {
        if self.clpc.is_none() && self.cooling.is_none() {
            return;
        }
        loop {
            let active = self.pmgr_active_jobs.load(Ordering::Acquire) != 0;
            if let Some(clpc) = &self.clpc {
                clpc.set_active(active);
            }
            if let Some(cooling) = &self.cooling {
                cooling.set_active(active);
            }
            if (self.pmgr_active_jobs.load(Ordering::Acquire) != 0) == active {
                return;
            }
        }
    }

    pub(crate) fn start_op(self: &Arc<GpuManager::ver>) -> Result<OpGuard> {
        if self.is_crashed() {
            return Err(ENODEV);
        }

        // Check `sleep_gate()` under `self.rtkit` before touching
        // `initdata.globals.pending_submissions` so a sealed hibernation
        // quiesce/cold-restart can never race with a new submission counter.
        let guard = {
            let mut rtkit = self.rtkit.lock();
            let mut rtk = rtkit.as_mut().as_pin_mut().ok_or(ENODEV)?;
            self.sleep_gate(rtk.as_mut())?;

            let val = self
                .initdata
                .globals
                .with(|raw, _inner| raw.pending_submissions.fetch_add(1, Ordering::Acquire));

            mod_dev_dbg!(self.dev, "OP start (pending: {})\n", val + 1);
            // SAFETY: Takes no arguments and does nothing unless pmp_report.agx_vote is set on a
            // T6001. The matching end call is made by OpGuard's Drop, and the guard is created
            // right below, so every path out of here (including a failed send) pairs it.
            unsafe { kernel::bindings::apple_pmp_agx_activity_begin() };
            let guard = OpGuard(self.clone());
            rtk.send_message(EP_DOORBELL, MSG_TX_DOORBELL | DOORBELL_KICKFW)?;
            guard
        };
        Ok(guard)
    }

    fn invalidate_context(
        &self,
        context: &fw::types::GpuObject<fw::workqueue::GpuContextData>,
    ) -> Result {
        mod_dev_dbg!(
            self.dev,
            "Invalidating GPU context @ {:?}\n",
            context.weak_pointer()
        );

        if self.is_crashed() {
            return Err(ENODEV);
        }

        let mut guard = self.alloc.lock();
        let (garbage_count, _) = guard.private.garbage();
        let (garbage_count_gpuro, _) = guard.gpu_ro.garbage();

        let dc = context.with(
            |raw, _inner| fw::channels::DeviceControlMsg::ver::DestroyContext {
                unk_4: 0,
                ctx_23: raw.unk_23,
                #[ver(V < V13_3)]
                __pad0: Default::default(),
                unk_c: U32(0),
                unk_10: U32(0),
                ctx_0: raw.unk_0,
                ctx_1: raw.unk_1,
                ctx_4: raw.unk_4,
                #[ver(V < V13_3)]
                __pad1: Default::default(),
                #[ver(V < V13_3)]
                unk_18: 0,
                gpu_context: Some(context.weak_pointer()),
                __pad2: Default::default(),
            },
        );

        mod_dev_dbg!(self.dev, "Context invalidation command: {:?}\n", &dc);

        let mut txch = self.tx_channels.lock();
        let token = self.send_device_control(&mut txch, &dc)?;
        txch.device_control.wait_for(token)?;

        mod_dev_dbg!(
            self.dev,
            "GPU context invalidated: {:?}\n",
            context.weak_pointer()
        );

        // The invalidation does a cache flush, so it is okay to collect garbage
        guard.garbage_flushed(garbage_count, garbage_count_gpuro);

        Ok(())
    }

    /// Whether this manager drives its firmware over its own RTKit transport and device-control
    /// channel. A manager whose records serve another runtime (the G14 firmware 27.2 graph) has
    /// none: that firmware never reads the legacy channels.
    fn has_device_control(&self) -> bool {
        self.rtkit.lock().is_some()
    }

    /// Called with the RTKit lock held before any message to the firmware: once a deep sleep
    /// is past suspend_noirq or the GPU is contained/crashed, nothing is sent until unsealed.
    fn sleep_gate(&self, _rtk: Pin<&mut rtkit::RtKit<GpuManager::ver>>) -> Result {
        let res = sleep_gate_result(self.is_crashed(), self.sleep_sealed.load(Ordering::Acquire));
        if res == Err(EBUSY) {
            dev_warn!(self.dev.as_ref(), "s2r: GPU message during sleep refused\n");
        }
        res
    }

    /// The GPU's `struct device`, for the sleep driver's coprocessor registration.
    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    fn raw_device(&self) -> *mut kernel::bindings::device {
        let pdev: &kernel::platform::Device = self.dev.as_ref();
        let dev: &kernel::device::Device = pdev.as_ref();
        dev.as_raw()
    }

    /// GPU operations started and not yet finished (the firmware's pending-submission count).
    fn pending_ops(&self) -> u32 {
        self.initdata
            .globals
            .with(|raw, _inner| raw.pending_submissions.load(Ordering::Acquire))
    }

    /// Legacy `QueueJob`s alive between `Queue::submit()` and `QueueJob` drop.
    fn queued_jobs(&self) -> u32 {
        self.queued_jobs.load(Ordering::Acquire)
    }

    /// Ring a doorbell on this manager's RTKit transport, or fail with ENODEV without one.
    fn ring_doorbell(&self, message: u64) -> Result {
        let mut guard = self.rtkit.lock();
        let mut rtk = guard.as_mut().as_pin_mut().ok_or(ENODEV)?;
        self.sleep_gate(rtk.as_mut())?;
        rtk.send_message(EP_DOORBELL, message)
    }

    /// Queue a device-control message and ring its doorbell. Without a transport nothing is
    /// queued, so no caller waits for a firmware that will never answer.
    fn send_device_control(
        &self,
        txch: &mut TxChannels::ver,
        msg: &fw::channels::DeviceControlMsg::ver,
    ) -> Result<u32> {
        let mut guard = self.rtkit.lock();
        let mut rtk = guard.as_mut().as_pin_mut().ok_or(ENODEV)?;
        self.sleep_gate(rtk.as_mut())?;
        let token = txch.device_control.send(msg)?;
        rtk.send_message(EP_DOORBELL, MSG_TX_DOORBELL | DOORBELL_DEVCTRL)?;
        Ok(token)
    }
}

#[versions(AGX)]
impl Gpu for GpuManager::ver {
    /// Render commands may make only their fragment half wait for earlier
    /// renders (DRM_ASAHI_RENDER_FRAGMENT_BARRIERS), and the fragment half
    /// does wait for them (DRM_ASAHI_FEATURE_ORDERED_FRAGMENT_BARRIERS).
    /// Legacy SUBMIT leaves output syncobjs untouched on every refusal, so
    /// userspace can recover from restore ENOMEM without marking the context
    /// or Vulkan device lost.
    fn backend_feature_flags(&self) -> u64 {
        u64::from(uapi::drm_asahi_feature_DRM_ASAHI_FEATURE_FRAGMENT_BARRIERS)
            | uapi::DRM_ASAHI_FEATURE_ORDERED_FRAGMENT_BARRIERS as u64
            | uapi::DRM_ASAHI_FEATURE_SUBMIT_REFUSAL_UNTOUCHED as u64
    }

    fn supports_gem_residency(&self) -> bool {
        true
    }

    fn supports_bounded_reclaim(&self) -> bool {
        true
    }

    /// A light submission completes in tens of microseconds, so its submitter
    /// sleeps briefly between submissions and the CPU scheduler places and
    /// clocks it like idle work: on G13/G14 a single client then spends more
    /// time waking, recording and submitting than the GPU spends executing.
    /// Give the blocking syncobj waits of a client that submits back to back
    /// an expiring capacity hint (see `wait_hint`), armed by that client's own
    /// submissions. The hint changes no task attribute or affinity.
    fn client_wait_hint(&self, client: &crate::wait_hint::WaitHint) -> Option<(u32, u32)> {
        let hint = client.after_submit();
        if hint.is_some() {
            self.rx_pace.extend_until(client.armed_until_ns());
        }
        hint
    }

    fn stats_snapshot(&self) -> Option<Arc<stats::StatsSnapshot>> {
        Some(self.stats.clone())
    }

    fn raw_stats_snapshot(&self) -> Option<Arc<SpinLock<stats_raw::RawStatsSnapshot>>> {
        Some(self.raw_stats.clone())
    }

    fn as_any(&self) -> &dyn Any {
        self
    }

    fn arc_as_any(self: Arc<Self>) -> Arc<dyn Any + Sync + Send> {
        self as Arc<dyn Any + Sync + Send>
    }

    fn manager(&self) -> Option<&dyn GpuManager> {
        Some(self)
    }

    fn init(&self) -> Result {
        self.tx_channels.lock().device_control.send(
            &fw::channels::DeviceControlMsg::ver::Initialize(Default::default()),
        )?;

        let initdata = self.initdata.gpu_va().get();
        let mut guard = self.rtkit.lock();
        let mut rtk = guard.as_mut().as_pin_mut().ok_or(ENODEV)?;

        rtk.as_mut().boot()?;
        rtk.as_mut().start_endpoint(EP_FIRMWARE)?;
        rtk.as_mut().start_endpoint(EP_DOORBELL)?;
        rtk.as_mut()
            .send_message(EP_FIRMWARE, init_message(initdata))?;
        rtk.as_mut()
            .send_message(EP_DOORBELL, MSG_TX_DOORBELL | DOORBELL_DEVCTRL)?;
        core::mem::drop(guard);

        self.kick_firmware()?;
        if let Some(cooling) = &self.cooling {
            if let Err(err) = cooling.register() {
                dev_warn!(
                    self.dev.as_ref(),
                    "thermal cooling registration failed: {:?}\n",
                    err
                );
            }
            self.update_globals();
        }
        Ok(())
    }

    fn shutdown(&self, asc: Option<&regs::AscControl<'_>>) {
        let was_crashed = self.crashed.swap(true, Ordering::AcqRel);
        self.sleep_sealed.store(true, Ordering::Release);
        self.sleep_unpause();
        if let Some(cooling) = &self.cooling {
            cooling.unregister();
        }

        // Fail any active workqueues so waiters do not hang across unbind.
        self.event_manager.fail_all(workqueue::WorkError::NoDevice);

        // Unregister any pending sleep commit callbacks before dropping RTKit.
        let commit_data = self
            .sleep_commit
            .swap(core::ptr::null_mut(), Ordering::AcqRel);
        if !commit_data.is_null() {
            let pdev: &kernel::platform::Device = self.dev.as_ref();
            let dev: &kernel::device::Device = pdev.as_ref();
            // SAFETY: Registered in `sleep_suspend()`; unregistering guarantees the callback
            // cannot run again before `commit_data` is freed.
            unsafe {
                let _ = sleep_commit_unregister(dev.as_raw());
                drop(KBox::from_raw(commit_data));
            }
        }
        #[cfg(CONFIG_APPLE_SOC_SLEEP)]
        if let Some(_stop) = self.sleep_stop.lock().take() {
            let dev = self.raw_device();
            // SAFETY: `dev` stays registered until `apple_sleep_coproc_unregister()` returns;
            // `_stop` remains allocated until after unregister.
            unsafe { apple_sleep_coproc_unregister(dev) };
        }

        let rtk = self.rtkit.lock().take();
        if let Some(mut rtk) = rtk {
            if self.hib_rx_held.swap(false, Ordering::AcqRel) {
                // SAFETY: Balances `apple_rtkit_hold_rx()` from `hib_freeze()`.
                unsafe { kernel::bindings::apple_rtkit_resume_rx(rtk.as_raw()) };
            }

            let already_parked = self.sleep_parked.load(Ordering::Acquire);
            let mut rtkit_stopped = false;
            if !already_parked && !was_crashed && rtk.is_running() {
                // Prefer `idle()` before `shutdown()` because `apple_rtkit_shutdown()` calls
                // `apple_rtkit_reinit()` and frees RTKit buffers before `asc.stop_cpu()` halts
                // the coprocessor.
                match Pin::new(&mut rtk)
                    .idle()
                    .or_else(|_| Pin::new(&mut rtk).shutdown())
                {
                    Ok(()) => {
                        rtkit_stopped = true;
                    }
                    Err(err) => {
                        dev_warn!(
                            self.dev.as_ref(),
                            "legacy GPU RTKit idle/shutdown failed ({:?}); halting ASC\n",
                            err
                        );
                    }
                }
            }

            // Detach mailbox RX and flush RTKit RX work before halting the ASC CPU.
            // SAFETY: `rtk` is exclusively owned here and still live until dropped below.
            unsafe { kernel::bindings::apple_rtkit_mailbox_off(rtk.as_raw()) };

            if let Some(asc) = asc {
                asc.stop_cpu();
            }

            let retain_resources = legacy_shutdown_retains_resources(
                already_parked,
                was_crashed,
                rtkit_stopped,
                asc.is_some(),
            );
            if retain_resources {
                self.retained_on_shutdown.store(true, Ordering::Release);
                rtk.retain_shared_buffers_on_drop();
                match crate::retain::retain_module(&LEGACY_MODULE_RETAINED) {
                    Ok(()) => {
                        dev_warn!(
                            self.dev.as_ref(),
                            "legacy GPU firmware stop unconfirmed; retaining RTKit buffers, GPU manager, and module\n"
                        );
                    }
                    Err(err) => {
                        dev_warn!(
                            self.dev.as_ref(),
                            "legacy GPU firmware stop unconfirmed; retaining RTKit buffers and GPU manager (module pin failed: {:?})\n",
                            err
                        );
                    }
                }
            } else {
                // RTKit is quiesced, the mailbox is off, and the ASC CPU is halted:
                // cached handoff mappings can unmap cleanly without an FwCtl flush,
                // and kernel allocators must stop stashing freed nodes so their
                // backing UAT page tables are released on unbind/removal.
                self.uat.mark_asc_stopped();
                let mut alloc = self.alloc.lock();
                alloc.private.disable_garbage();
                alloc.shared.disable_garbage();
                alloc.shared_ro.disable_garbage();
                alloc.gpu.disable_garbage();
                alloc.gpu_ro.disable_garbage();
            }

            // Drop `rtk` outside `self.rtkit.lock()` to stop RX, release the mailbox,
            // free (or retain) RTKit buffers, and drop RTKit's strong `Arc<Self>` ref.
            drop(rtk);
        } else if let Some(asc) = asc {
            asc.stop_cpu();
        }

        // No new `recv_message_early` callbacks can enqueue `rx_work` once `rtk` is dropped.
        // Flush twice: the first waits for any in-flight run that may have checked
        // `can_requeue_rx()` before `crashed`/`sleep_sealed` were stored and self-requeued
        // once; the second drains that continuation run, which observes the flags and stops.
        // SAFETY: `self.rx_work` is initialized for the lifetime of `self`.
        unsafe {
            kernel::bindings::flush_work(Work::raw_get(&self.rx_work));
            kernel::bindings::flush_work(Work::raw_get(&self.rx_work));
        }

        // Break the remaining `Arc<dyn GpuManager>` self-cycles on the RX channels
        // only when firmware shutdown was confirmed; otherwise keep `GpuManager`
        // (and its kernel DMA allocators and UAT page tables) pinned until reboot.
        if !self.retained_on_shutdown.load(Ordering::Acquire) {
            let mut rxc = self.rx_channels.lock();
            rxc.event.clear_manager();
            rxc.stats.clear_manager();
        }
    }

    fn ids(&self) -> &SequenceIDs {
        &self.ids
    }

    fn is_crashed(&self) -> bool {
        self.crashed.load(Ordering::Relaxed)
    }

    fn sleep_supported(&self) -> bool {
        self.cfg.sleep_restart
    }

    fn sleep_suspend(&self, asc_cpu_control: *mut core::ffi::c_void) -> Result {
        if !self.sleep_supported() || self.is_crashed() || asc_cpu_control.is_null() {
            return Err(EBUSY);
        }

        // Parked for a sleep that was then refused: still down, and this sleep restarts it.
        if self.sleep_parked.load(Ordering::Acquire) {
            return Ok(());
        }

        // User space is frozen, so nothing new is submitted: what the firmware still has in
        // flight gets SLEEP_SUSPEND_DRAIN_MS to finish, then the sleep is refused.
        let mut pending = 0u32;
        let mut active = 0u32;
        let mut admitted = 0u32;
        for _ in 0..SLEEP_SUSPEND_DRAIN_MS / SLEEP_DRAIN_POLL_MS {
            pending = self.pending_ops();
            active = self.pmgr_active_jobs.load(Ordering::Acquire);
            admitted = self.sleep_admitted_jobs.load(Ordering::Acquire);
            if pending == 0 && active == 0 && admitted == 0 {
                break;
            }
            kernel::time::delay::fsleep(Delta::from_millis(SLEEP_DRAIN_POLL_MS));
        }
        if pending != 0 || active != 0 || admitted != 0 {
            dev_warn!(
                self.dev.as_ref(),
                "{} submission(s) ({} active, {} admitted) still pending: refusing the sleep\n",
                pending,
                active,
                admitted
            );
            return Err(EBUSY);
        }

        // The sleep's commit parks the firmware, past the last refusal: parked here, it would
        // stay down after a sleep that is then refused.
        let rtk = {
            let guard = self.rtkit.lock();
            (*guard).as_ref().ok_or(ENODEV)?.as_raw()
        };
        let commit = KBox::new(
            SleepCommit {
                rtk,
                control: asc_cpu_control,
                ran: false,
                ret: 0,
            },
            GFP_KERNEL,
        )?;
        let data = KBox::into_raw(commit);
        let pdev: &kernel::platform::Device = self.dev.as_ref();
        let dev: &kernel::device::Device = pdev.as_ref();
        let dev = dev.as_raw();
        // SAFETY: `dev` is this GPU's bound device; `data` stays allocated until
        // `sleep_resume()` has unregistered the callback.
        let ret = unsafe { sleep_commit_register(dev, data) };
        if ret != 0 {
            // SAFETY: Not registered, so nothing else holds `data`.
            drop(unsafe { KBox::from_raw(data) });
            dev_warn!(
                self.dev.as_ref(),
                "no stop at the sleep's commit ({}): refusing the sleep\n",
                ret
            );
            return Err(Error::from_errno(ret));
        }
        self.sleep_commit.store(data, Ordering::Release);
        if let Some(cooling) = &self.cooling {
            cooling.clear_load();
        }
        Ok(())
    }

    fn sleep_commit_pending(&self) -> bool {
        !self.sleep_commit.load(Ordering::Acquire).is_null()
    }

    fn sleep_resume(&self, asc_cpu_control: *mut core::ffi::c_void) {
        let data = self.sleep_commit.swap(core::ptr::null_mut(), Ordering::AcqRel);
        if !data.is_null() {
            let pdev: &kernel::platform::Device = self.dev.as_ref();
            let dev: &kernel::device::Device = pdev.as_ref();
            let dev = dev.as_raw();
            // SAFETY: Registered in `sleep_suspend()`; the callback can no longer run.
            let stopped = unsafe { sleep_commit_unregister(dev) };
            // SAFETY: Allocated in `sleep_suspend()` and no longer registered.
            let commit = unsafe { KBox::from_raw(data) };
            // SAFETY: Reads a global flag word.
            if !stopped && !commit.ran && !unsafe { kernel::bindings::pm_resume_via_firmware() } {
                dev_info!(
                    self.dev.as_ref(),
                    "sleep refused before the commit: firmware never stopped\n"
                );
                return;
            }
            if commit.ret != 0 {
                dev_warn!(
                    self.dev.as_ref(),
                    "firmware did not idle at the sleep's commit: {}\n",
                    commit.ret
                );
            }
            self.sleep_parked.store(true, Ordering::Release);
        }
        if !self.sleep_parked.load(Ordering::Acquire) || asc_cpu_control.is_null() {
            return;
        }
        // SAFETY: Reads a global flag word.
        if !unsafe { kernel::bindings::pm_resume_via_firmware() } {
            dev_warn!(
                self.dev.as_ref(),
                "the sleep was refused with the firmware parked: it stays down until a sleep that happens\n"
            );
            return;
        }
        self.sleep_parked.store(false, Ordering::Release);

        let ret = {
            let mut guard = self.rtkit.lock();
            match guard.as_mut().as_pin_mut() {
                // SAFETY: As in `sleep_suspend()`.
                Some(rtk) => unsafe { rtk.sleep_return_with_init(asc_cpu_control) },
                None => Err(ENODEV),
            }
        };
        match ret {
            Ok(()) => {
                let _ = self.kick_firmware();
                self.update_globals();
            }
            Err(e) => {
                dev_err!(
                    self.dev.as_ref(),
                    "firmware did not restart after the sleep: {:?}\n",
                    e
                );
                // Nothing answers a job now: fail them as after a firmware crash.
                self.crashed.store(true, Ordering::Relaxed);
            }
        }
    }

    fn get_params(&self, params: &mut uapi::drm_asahi_params_global) -> Result {
        params.gpu_generation = self.dyncfg.id.gpu_gen as u32;
        params.gpu_variant = self.dyncfg.id.gpu_variant as u32;
        params.gpu_revision = self.dyncfg.id.gpu_rev as u32;
        params.chip_id = self.cfg.chip_id;
        params.num_dies = self.cfg.num_dies;
        params.num_clusters_total = self.dyncfg.id.num_clusters;
        params.num_cores_per_cluster = self.dyncfg.id.num_cores;
        params.max_frequency_khz = self.dyncfg.pwr.max_frequency_khz();
        // G13 and G14 share the second shader ISA generation and predate the numbered command
        // stream generations.
        params.usc_generation = 2;
        params.gpu_hal_generation = uapi::drm_asahi_gpu_hal_generation_DRM_ASAHI_GPU_HAL_LEGACY;

        for (i, mask) in self.dyncfg.id.core_masks.iter().enumerate() {
            *(params.core_masks.get_mut(i).ok_or(EIO)?) = (*mask).into();
        }
        params.features |= crate::mmu::idle_vm_reclaim_feature();

        Ok(())
    }

    fn base_clock_hz(&self) -> u32 {
        self.cfg.base_clock_hz
    }

    fn uat_geometry(&self) -> mmu::UatGeometry {
        self.uat.geometry()
    }

    fn new_vm(&self, kernel_range: Range<u64>) -> Result<mmu::Vm> {
        self.uat
            .new_vm(self.ids.vm.next(), kernel_range)?
            .with_idle_reclaim()
    }

    fn new_queue(
        &self,
        vm: mmu::Vm,
        ualloc: Arc<Mutex<alloc::DefaultAllocator>>,
        ualloc_priv: Arc<Mutex<alloc::DefaultAllocator>>,
        priority: u32,
        usc_exec_base: u64,
        usage: Arc<crate::usage::Client>,
    ) -> Result<KBox<dyn queue::Queue>> {
        let mut kalloc = self.alloc();
        let id = self.ids.queue.next();
        Ok(KBox::new(
            queue::Queue::ver::new(
                self.dev.clone(),
                self,
                vm,
                &mut kalloc,
                ualloc,
                ualloc_priv,
                self.event_manager.clone(),
                self.stats.clone(),
                &self.buffer_mgr,
                id,
                priority,
                usc_exec_base,
                usage,
            )?,
            GFP_KERNEL,
        )?)
    }

    fn timestamp_window_size(&self) -> u64 {
        self.timestamp_range.end - self.timestamp_range.start
    }

    fn map_timestamp_buffer(
        &self,
        mut bo: gem::ObjectRef,
        range: Range<usize>,
        window: crate::timestamp::WindowPermit,
    ) -> Result<crate::timestamp::Buffer> {
        if !window.is_allowed() {
            return Err(ENOSPC);
        }
        crate::timestamp::Buffer::firmware(
            bo.map_range_into_range(
                self.uat.kernel_vm(),
                range,
                self.timestamp_range.clone(),
                mmu::UAT_PGSZ as u64,
                mmu::PROT_FW_SHARED_RW,
                false,
            )?,
            window.into_share(),
        )
    }

    fn sleep_pause(&self, drain_queued: bool) -> Result {
        if self.is_crashed() {
            return Ok(());
        }
        if drain_queued {
            // Userspace is already frozen while `apple-pmgr-misc` keeps GPU busy
            // admission open until `.freeze`/`.poweroff`. Let pipelined jobs
            // already in `drm_sched` finish and release their `WorkQueue` event
            // slots before closing `SleepGateFence`.
            for _ in 0..SLEEP_DRAIN_MS / 5 {
                if hib_quiesce_is_idle(
                    self.pending_ops(),
                    self.event_manager.live_slots(),
                    self.queued_jobs(),
                    self.pmgr_active_jobs.load(Ordering::Acquire),
                    self.sleep_admitted_jobs.load(Ordering::Acquire),
                ) {
                    break;
                }
                fsleep(Delta::from_millis(5));
            }
            let pending = self.pending_ops();
            let live_events = self.event_manager.live_slots();
            let queued = self.queued_jobs();
            let active = self.pmgr_active_jobs.load(Ordering::Acquire);
            let admitted = self.sleep_admitted_jobs.load(Ordering::Acquire);
            if !hib_quiesce_is_idle(pending, live_events, queued, active, admitted) {
                dev_warn!(
                    self.dev.as_ref(),
                    "hibernation: prepare refused, {} pending / {} queued / {} live event / {} admitted / {} active GPU job(s) still active\n",
                    pending,
                    queued,
                    live_events,
                    admitted,
                    active
                );
                return Err(EBUSY);
            }
        }
        let fence: dma_fence::UserFence<SleepGateFence> =
            self.sleep_fence_ctx.new_fence(0, SleepGateFence)?.into();
        let prev = {
            let mut gate = self.sleep_gate.lock();
            gate.paused = true;
            gate.fence.replace(fence)
        };
        if let Some(prev) = prev {
            prev.signal();
        }
        // Runs in dpm_prepare() after freeze_processes(): wait for every admitted
        // job to finish and release its PMGR busy and `op_guard` references before
        // apple_pmgr_misc_suspend() marks apple_pmgr_gpu.sleeping = true in
        // dpm_suspend() and before deep-sleep prepare checks `pending_ops()`.
        for _ in 0..SLEEP_DRAIN_MS / 5 {
            if self.sleep_admitted_jobs.load(Ordering::Acquire) == 0
                && self.pmgr_active_jobs.load(Ordering::Acquire) == 0
                && self.pending_ops() == 0
                && (!drain_queued
                    || (self.queued_jobs() == 0 && self.event_manager.live_slots() == 0))
            {
                if let Some(cooling) = &self.cooling {
                    cooling.clear_load();
                }
                return Ok(());
            }
            fsleep(Delta::from_millis(5));
        }
        let admitted = self.sleep_admitted_jobs.load(Ordering::Acquire);
        let active = self.pmgr_active_jobs.load(Ordering::Acquire);
        let pending = self.pending_ops();
        let queued = self.queued_jobs();
        let live_events = self.event_manager.live_slots();
        if admitted != 0
            || active != 0
            || pending != 0
            || (drain_queued && (queued != 0 || live_events != 0))
        {
            self.sleep_unpause();
            dev_warn!(
                self.dev.as_ref(),
                "sleep: refused, {} pending / {} queued / {} live event / {} admitted / {} active GPU job(s) still running\n",
                pending,
                queued,
                live_events,
                admitted,
                active
            );
            return Err(EBUSY);
        }
        if let Some(cooling) = &self.cooling {
            cooling.clear_load();
        }
        Ok(())
    }

    fn sleep_unpause(&self) {
        let fence = {
            let mut gate = self.sleep_gate.lock();
            gate.paused = false;
            gate.fence.take()
        };
        if let Some(fence) = fence {
            fence.signal();
        }
    }

    fn sleep_prepare(&self, asc_ctl: *mut u8) -> Result {
        if self.is_crashed() {
            dev_warn!(
                self.dev.as_ref(),
                "s2r: GPU firmware already crashed before sleep; skipping its stop\n"
            );
            return Ok(());
        }
        #[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
        {
            let _ = asc_ctl;
            Err(EBUSY)
        }
        #[cfg(CONFIG_APPLE_SOC_SLEEP)]
        {
            // SAFETY: Reads the sleep driver's state: true where its commit stops coprocessors.
            if !unsafe { apple_sleep_commit_stops_coprocs() } {
                return Err(EBUSY);
            }
            // User space is frozen by now: let the work already submitted retire.
            for _ in 0..SLEEP_DRAIN_MS / 5 {
                if self.pending_ops() == 0
                    && self.pmgr_active_jobs.load(Ordering::Acquire) == 0
                    && self.sleep_admitted_jobs.load(Ordering::Acquire) == 0
                {
                    break;
                }
                fsleep(Delta::from_millis(5));
            }
            let left = self.pending_ops();
            let active = self.pmgr_active_jobs.load(Ordering::Acquire);
            let admitted = self.sleep_admitted_jobs.load(Ordering::Acquire);
            if left != 0 || active != 0 || admitted != 0 {
                dev_warn!(
                    self.dev.as_ref(),
                    "s2r: sleep refused, {} GPU submissions ({} active, {} admitted) still running\n",
                    left,
                    active,
                    admitted
                );
                return Err(EBUSY);
            }
            let rtk = self.rtkit.lock().as_ref().ok_or(ENODEV)?.as_raw();
            let mut slot = self.sleep_stop.lock();
            *slot = Some(KBox::new(
                SleepStop {
                    rtk,
                    asc_ctl,
                    ran: false,
                    idle_ret: 0,
                    idle_us: 0,
                },
                GFP_KERNEL,
            )?);
            let data = slot.as_deref_mut().map_or(core::ptr::null_mut(), |c| {
                core::ptr::from_mut(c).cast::<core::ffi::c_void>()
            });
            let dev = self.raw_device();
            // SAFETY: `dev` is the bound GPU device; `data` stays at the same address until
            // `sleep_complete()` unregisters it.
            let ret =
                unsafe { apple_sleep_coproc_register_first(dev, Some(legacy_commit_stop), data) };
            if ret != 0 {
                *slot = None;
                return Err(Error::from_errno(ret));
            }
            // SAFETY: `dev` was just registered.
            unsafe { apple_sleep_coproc_set_ready(dev, true) };
            dev_info!(
                self.dev.as_ref(),
                "s2r: GPU firmware stops at the sleep commit\n"
            );
            Ok(())
        }
    }

    fn sleep_seal(&self) -> Result {
        if self.sleep_stop.lock().is_none() {
            return Ok(());
        }
        let _guard = self.rtkit.lock();
        let left = self.pending_ops();
        let active = self.pmgr_active_jobs.load(Ordering::Acquire);
        let admitted = self.sleep_admitted_jobs.load(Ordering::Acquire);
        if left != 0 || active != 0 || admitted != 0 {
            dev_warn!(
                self.dev.as_ref(),
                "s2r: sleep refused, {} GPU submissions ({} active, {} admitted) started after the prepare\n",
                left,
                active,
                admitted
            );
            return Err(EBUSY);
        }
        self.sleep_sealed.store(true, Ordering::Release);
        Ok(())
    }

    fn sleep_holds_pd(&self) -> bool {
        self.sleep_stop.lock().is_some()
    }

    fn sleep_complete(&self, start_cpu: &dyn Fn()) {
        #[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
        let _ = start_cpu;
        #[cfg(CONFIG_APPLE_SOC_SLEEP)]
        {
            let Some(stop) = self.sleep_stop.lock().take() else {
                if sleep_complete_should_unseal(
                    self.is_crashed(),
                    self.hib_frozen.load(Ordering::Acquire),
                ) {
                    self.sleep_sealed.store(false, Ordering::Release);
                }
                return;
            };
            let dev = self.raw_device();
            // SAFETY: `dev` is registered until the unregister below; `stop` outlives it.
            let (stopped, wake_err) = unsafe {
                let stopped = stop.ran || apple_sleep_coproc_stopped(dev);
                let wake_err = apple_sleep_coproc_wake_error(dev);
                apple_sleep_coproc_unregister(dev);
                (stopped, wake_err)
            };
            // SAFETY: Reads a global PM flag word.
            let real = unsafe { kernel::bindings::pm_resume_via_firmware() };
            if !stopped {
                if sleep_complete_should_unseal(
                    self.is_crashed(),
                    self.hib_frozen.load(Ordering::Acquire),
                ) {
                    self.sleep_sealed.store(false, Ordering::Release);
                }
                dev_info!(
                    self.dev.as_ref(),
                    "s2r: sleep refused before the commit; GPU firmware kept running\n"
                );
                return;
            }
            // From here on the firmware is stopped. `sleep_sealed` stays set until it runs
            // again, so nothing is sent to a halted mailbox; on failure it stays set for good.
            if !real {
                // Refused after the commit: the GPU block was not power-cycled, so the idled
                // ASC cannot be restarted warm.
                self.sleep_failed(format_args!(
                    "s2r: sleep refused after the commit; GPU firmware stays stopped until reboot\n"
                ));
                return;
            }
            if stop.idle_ret != 0 || wake_err != 0 {
                self.sleep_failed(format_args!(
                    "s2r: GPU firmware stop failed at the commit (idle {} wake {})\n",
                    stop.idle_ret, wake_err
                ));
                return;
            }
            // Restart without `self.rtkit` held: `apple_rtkit_warm_restart()` flushes the RTKit
            // workqueue and `apple_rtkit_boot()` waits on messages handled there, and the receive
            // callbacks take that lock to send. While `sleep_sealed` is set they fail fast.
            // SAFETY: `stop.rtk` is the RTKit instance installed at probe; it lives as long as the
            // bound device, and the PM core keeps the device bound across this callback.
            let res = kernel::error::to_result(unsafe {
                kernel::bindings::apple_rtkit_warm_restart(stop.rtk)
            })
            .and_then(|()| {
                start_cpu();
                // SAFETY: As above.
                kernel::error::to_result(unsafe { kernel::bindings::apple_rtkit_boot(stop.rtk) })
            });
            if let Err(e) = res {
                self.sleep_failed(format_args!(
                    "s2r: GPU firmware warm restart failed: {:?}\n",
                    e
                ));
                return;
            }
            self.sleep_sealed.store(false, Ordering::Release);
            let kick = self.kick_firmware();
            self.update_globals();
            dev_info!(
                self.dev.as_ref(),
                "s2r: GPU firmware restarted warm (real {}, idle {} us, kick {:?})\n",
                real,
                stop.idle_us,
                kick
            );
        }
    }

    fn hib_ops(&self) -> Option<&dyn HibRestoreContain> {
        Some(self)
    }
}

#[versions(AGX)]
impl GpuManager::ver {
    fn hib_quiesce(&self, save_tables: bool) -> Result {
        if self.is_crashed() || self.hib_frozen.load(Ordering::Acquire) {
            return Ok(());
        }

        let tables = if save_tables {
            Some(self.uat.reserved_copy()?)
        } else {
            None
        };

        for _ in 0..SLEEP_DRAIN_MS / 5 {
            if hib_quiesce_is_idle(
                self.pending_ops(),
                self.event_manager.live_slots(),
                self.queued_jobs(),
                self.pmgr_active_jobs.load(Ordering::Acquire),
                self.sleep_admitted_jobs.load(Ordering::Acquire),
            ) {
                break;
            }
            fsleep(Delta::from_millis(5));
        }
        let left_ops = self.pending_ops();
        let left_events = self.event_manager.live_slots();
        let left_queued = self.queued_jobs();
        let left_active = self.pmgr_active_jobs.load(Ordering::Acquire);
        let left_admitted = self.sleep_admitted_jobs.load(Ordering::Acquire);
        if !hib_quiesce_is_idle(left_ops, left_events, left_queued, left_active, left_admitted) {
            dev_warn!(
                self.dev.as_ref(),
                "hibernation: freeze refused, {} GPU submissions / {} queued / {} live event slots / {} active / {} admitted still active\n",
                left_ops,
                left_queued,
                left_events,
                left_active,
                left_admitted
            );
            return Err(EBUSY);
        }

        let raw_rtk = {
            let guard = self.rtkit.lock();
            let left_ops = self.pending_ops();
            let left_events = self.event_manager.live_slots();
            let left_queued = self.queued_jobs();
            let left_active = self.pmgr_active_jobs.load(Ordering::Acquire);
            let left_admitted = self.sleep_admitted_jobs.load(Ordering::Acquire);
            if !hib_quiesce_is_idle(
                left_ops,
                left_events,
                left_queued,
                left_active,
                left_admitted,
            ) {
                dev_warn!(
                    self.dev.as_ref(),
                    "hibernation: freeze refused, {} GPU submissions / {} queued / {} live event slots / {} active / {} admitted started during drain\n",
                    left_ops,
                    left_queued,
                    left_events,
                    left_active,
                    left_admitted
                );
                return Err(EBUSY);
            }
            self.sleep_sealed.store(true, Ordering::Release);
            guard.as_ref().map(|rtk| rtk.as_raw())
        };

        if let Some(rtk) = raw_rtk {
            // SAFETY: `rtk` belongs to `self.rtkit` for the lifetime of this bound device, and
            // `self.rtkit` is dropped before flushing so receive callbacks cannot deadlock.
            unsafe {
                kernel::bindings::apple_rtkit_hold_rx(rtk);
                kernel::bindings::apple_rtkit_flush_rx(rtk);
            }
            self.hib_rx_held.store(true, Ordering::Release);
        }

        for _ in 0..100 {
            if self.rx_work_state.load(Ordering::Acquire) == 0 {
                break;
            }
            fsleep(Delta::from_millis(1));
        }
        if self.rx_work_state.load(Ordering::Acquire) != 0 {
            dev_warn!(
                self.dev.as_ref(),
                "hibernation: freeze refused, RTKit RX work did not drain in 100 ms\n"
            );
            if self.hib_rx_held.swap(false, Ordering::AcqRel) {
                if let Some(rtk) = raw_rtk {
                    // SAFETY: Balances `apple_rtkit_hold_rx()` above.
                    unsafe { kernel::bindings::apple_rtkit_resume_rx(rtk) };
                }
            }
            if !self.is_crashed() {
                self.sleep_sealed.store(false, Ordering::Release);
            }
            return Err(EBUSY);
        }

        if let Some(tables) = tables {
            *self.hib_tables.lock() = Some(tables);
        }
        if let Some(cooling) = &self.cooling {
            cooling.clear_load();
        }
        self.hib_frozen.store(true, Ordering::Release);
        Ok(())
    }

    fn hib_contain(&self, msg: core::fmt::Arguments<'_>) {
        self.hib_frozen.store(false, Ordering::Release);
        self.sleep_sealed.store(true, Ordering::Release);
        self.crashed.store(true, Ordering::Release);
        dev_err!(self.dev.as_ref(), "{}", msg);
        self.event_manager.fail_all(workqueue::WorkError::NoDevice);
    }

    fn hib_cold_restart(
        &self,
        tables: mmu::ReservedCopy,
        start_cpu: &dyn Fn(),
        stop_cpu: &dyn Fn(),
    ) -> Result {
        let raw_rtk = self.rtkit.lock().as_ref().ok_or(ENODEV)?.as_raw();
        let live_events = self.event_manager.live_slots();
        let left_queued = self.queued_jobs();
        let left_active = self.pmgr_active_jobs.load(Ordering::Acquire);
        let left_admitted = self.sleep_admitted_jobs.load(Ordering::Acquire);
        if !hib_quiesce_is_idle(0, live_events, left_queued, left_active, left_admitted) {
            dev_err!(
                self.dev.as_ref(),
                "hibernation: refusing cold restart with {} queued / {} live event slots / {} active / {} admitted\n",
                left_queued,
                live_events,
                left_active,
                left_admitted
            );
            return Err(EBUSY);
        }

        // Reset firmware-mutated InitData, EventManager, and channels while the ASC CPU is
        // still halted and submissions are sealed (`sleep_sealed`).
        // SAFETY: The GPU firmware is halted (`CPU_CONTROL.RUN == 0`) on cold restore and
        // submissions are sealed, so neither the firmware nor any CPU thread accesses `initdata`.
        unsafe {
            initdata::InitDataBuilder::ver::reset_for_cold_restart(
                &self.dev,
                self.cfg,
                &self.dyncfg,
                &self.initdata,
            )?;
        }
        self.event_manager.reset_for_cold_restart();
        self.fwctl_channel.lock().reset();
        for pipe in &self.pipes.vtx {
            pipe.lock().reset();
        }
        for pipe in &self.pipes.frag {
            pipe.lock().reset();
        }
        for pipe in &self.pipes.comp {
            pipe.lock().reset();
        }
        {
            let mut rxch = self.rx_channels.lock();
            rxch.event.reset();
            rxch.fw_log.reset();
            rxch.ktrace.reset();
            rxch.stats.reset();
        }
        // Advance the UAT client-context firmware epoch *before* clearing `garbage_contexts`
        // so any concurrent `free_context()` dropping an old-epoch `GpuContext` observes the
        // new epoch under `garbage_contexts.lock()` and cannot enqueue stale invalidations.
        self.uat.outlive_client_contexts();
        self.garbage_contexts.lock().clear();
        self.powered_contexts.lock().clear();

        let init_token = {
            let mut txch = self.tx_channels.lock();
            txch.device_control.reset();
            txch.device_control.send(
                &fw::channels::DeviceControlMsg::ver::Initialize(Default::default()),
            )?
        };
        mem::sync();

        // Reset the RTKit session and re-enable mailbox hardware without holding `self.rtkit`,
        // keeping RX masked (`hib_rx_held`) until UAT tables are restored. Retain the existing
        // RTKit shared buffers: `restore_reserved()` must run after `start_cpu()` (the handoff
        // waits for firmware magic), so freeing buffers here would unmap them against zeroed
        // cold-boot `kernel_root` L1 entries, releasing their VA nodes while leaving stale L3
        // leaf PTEs that `restore_reserved()` later re-exposes.
        // SAFETY: `raw_rtk` lives in `self.rtkit` for the lifetime of this bound device.
        kernel::error::to_result(unsafe {
            kernel::bindings::apple_rtkit_reinit_cold_retaining_buffers(raw_rtk)
        })?;

        // Boot the ASC CPU cold so firmware publishes its half of the UAT handoff while its
        // initial RTKit HELLO waits in the masked mailbox FIFO. If any step after `start_cpu()`
        // fails, stop the ASC CPU and detach mailbox RX so containment never leaves the ASC
        // running on a half-restored UAT.
        start_cpu();

        let post_start = (|| -> Result {
            self.uat.restore_reserved(&tables)?;

            if self.hib_rx_held.swap(false, Ordering::AcqRel) {
                // SAFETY: Balances `apple_rtkit_hold_rx()` from `hib_freeze()`.
                unsafe { kernel::bindings::apple_rtkit_resume_rx(raw_rtk) };
            }

            // Boot RTKit without holding `self.rtkit` so receive callbacks cannot deadlock.
            // SAFETY: `raw_rtk` lives in `self.rtkit` for the lifetime of this bound device.
            kernel::error::to_result(unsafe { kernel::bindings::apple_rtkit_boot(raw_rtk) })?;
            if self.is_crashed() {
                return Err(ENODEV);
            }

            let initdata = self.initdata.gpu_va().get();
            {
                let mut guard = self.rtkit.lock();
                let mut rtk = guard.as_mut().as_pin_mut().ok_or(ENODEV)?;
                rtk.as_mut().start_endpoint(EP_FIRMWARE)?;
                rtk.as_mut().start_endpoint(EP_DOORBELL)?;
                rtk.as_mut()
                    .send_message(EP_FIRMWARE, init_message(initdata))?;
                rtk.as_mut()
                    .send_message(EP_DOORBELL, MSG_TX_DOORBELL | DOORBELL_DEVCTRL)?;
            }

            self.tx_channels
                .lock()
                .device_control
                .wait_for(init_token)?;
            if self.is_crashed() {
                return Err(ENODEV);
            }
            Ok(())
        })();

        if let Err(err) = post_start {
            // SAFETY: `raw_rtk` lives in `self.rtkit`; detach RX and halt ASC on failure.
            unsafe { kernel::bindings::apple_rtkit_mailbox_off(raw_rtk) };
            stop_cpu();
            return Err(err);
        }

        self.sleep_sealed.store(false, Ordering::Release);
        self.kick_firmware()?;
        self.update_globals();
        Ok(())
    }
}

#[versions(AGX)]
impl HibRestoreContain for GpuManager::ver {
    fn hib_freeze(&self) -> Result {
        self.hib_quiesce(true)
    }

    fn hib_freeze_late(&self) {
        if let Some(ref mut tables) = *self.hib_tables.lock() {
            self.uat.save_reserved(tables);
        }
    }

    fn holds_pd_across_freeze(&self) -> bool {
        true
    }

    fn hib_poweroff(&self) -> Result {
        self.hib_quiesce(false)
    }

    fn hib_thaw(&self) {
        let _ = self.hib_tables.lock().take();
        if !self.hib_frozen.swap(false, Ordering::AcqRel) {
            return;
        }
        if self.hib_rx_held.swap(false, Ordering::AcqRel) {
            let raw_rtk = self.rtkit.lock().as_ref().map(|rtk| rtk.as_raw());
            if let Some(rtk) = raw_rtk {
                // SAFETY: Balances `apple_rtkit_hold_rx()` from `hib_freeze()`.
                unsafe { kernel::bindings::apple_rtkit_resume_rx(rtk) };
            }
        }
        if !self.is_crashed() {
            self.sleep_sealed.store(false, Ordering::Release);
            let _ = self.kick_firmware();
            self.update_globals();
        }
    }

    fn hib_restore_contain(&self) {
        // SAFETY: Reads a global PM state variable.
        let cold = hib_restore_is_cold(unsafe { kernel::bindings::pm_hibernate_restored_cold() });
        if cold {
            self.sleep_sealed.store(true, Ordering::Release);
            if self.hib_tables.lock().is_none() {
                self.crashed.store(true, Ordering::Release);
            }
        }
    }

    fn hib_restore(&self, start_cpu: &dyn Fn(), stop_cpu: &dyn Fn()) {
        // SAFETY: Reads a global PM state variable.
        let cold = hib_restore_is_cold(unsafe { kernel::bindings::pm_hibernate_restored_cold() });
        if !cold {
            self.hib_thaw();
            return;
        }

        self.hib_frozen.store(false, Ordering::Release);
        let tables = self.hib_tables.lock().take();
        if self.is_crashed() {
            self.hib_contain(format_args!(
                "hibernation: legacy GPU already lost before cold restore; containment active\n"
            ));
            return;
        }
        let Some(tables) = tables else {
            self.hib_contain(format_args!(
                "hibernation: no saved UAT tables for legacy GPU cold restore; containment active\n"
            ));
            return;
        };
        match self.hib_cold_restart(tables, start_cpu, stop_cpu) {
            Ok(()) => {
                dev_info!(
                    self.dev.as_ref(),
                    "hibernation: legacy GPU firmware cold-restarted\n"
                );
            }
            Err(err) => {
                self.hib_contain(format_args!(
                    "hibernation: legacy GPU cold restart failed ({:?}); containment active\n",
                    err
                ));
            }
        }
    }
}

#[versions(AGX)]
impl GpuManager::ver {
    /// The firmware was stopped at the sleep commit and will not run again: keep the sleep gate
    /// closed, mark the GPU crashed and fail all pending work.
    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    fn sleep_failed(&self, msg: core::fmt::Arguments<'_>) {
        self.crashed.store(true, Ordering::Relaxed);
        dev_err!(self.dev.as_ref(), "{}", msg);
        self.event_manager.fail_all(workqueue::WorkError::NoDevice);
    }
}

#[versions(AGX)]
impl GpuManager for GpuManager::ver {
    fn update_globals(&self) {
        let mut timeout: u32 = 2;
        if debug_enabled(DebugFlags::WaitForPowerOff) {
            timeout = 0;
        } else if debug_enabled(DebugFlags::KeepGpuPowered) {
            timeout = 5000;
        }

        // Combine CLPC and thermal-cooling ceilings, taking the stricter limit
        // clamped to [perf_base_pstate, perf_max_pstate].
        let ceiling_pstate = self.desired_ceiling_pstate();
        if let Some(pstate) = ceiling_pstate {
            self.last_ceiling_pstate.store(pstate, Ordering::Relaxed);
        }
        let ceiling = ceiling_pstate.map(|pstate| 100 * pstate);

        self.initdata.globals.with(|raw, _inner| {
            raw.idle_off_delay_ms.store(timeout, Ordering::Relaxed);
            if let Some(ceiling) = ceiling {
                raw.max_pstate_scaled.store(ceiling, Ordering::Relaxed);
                raw.max_pstate_scaled_2.store(ceiling, Ordering::Relaxed);
                raw.max_pstate_scaled_3.store(ceiling, Ordering::Relaxed);
            }
        });
    }

    fn alloc(&self) -> Guard<'_, KernelAllocators, MutexBackend> {
        /* Clean up idle contexts */
        let mut garbage_ctx = KVec::new();
        core::mem::swap(&mut *self.garbage_contexts.lock(), &mut garbage_ctx);

        for ctx in garbage_ctx {
            if self.invalidate_context(&ctx.data).is_err() {
                dev_err!(
                    self.dev.as_ref(),
                    "GpuContext: Failed to invalidate GPU context!\n"
                );
                if debug_enabled(DebugFlags::OopsOnGpuCrash) {
                    panic!("GPU firmware timed out");
                }
                // The invalidation did not complete, so firmware may still use every object in
                // the context. Leaking it is the only safe recovery from this fatal condition.
                core::mem::forget(ctx);
                continue;
            }

            // Only the queue structures can still be read after the invalidation. The context data,
            // with the TVB buffer it holds, goes now, so a retired context costs only its queues.
            let workqueue::RetiredContext { data, retained, .. } = ctx;
            core::mem::drop(data);

            // Device-control completion and statistics use separate receive rings. Drain the
            // latter under its lock before publishing this context, so a PowerOff that was
            // already pending before invalidation cannot release it. A concurrent later
            // PowerOff cannot be handled until after the context has been queued here.
            let mut rxc = self.rx_channels.lock();
            let _ = rxc.stats.poll();

            let mut powered = self.powered_contexts.lock();
            if powered.reserve(1, GFP_KERNEL).is_err() {
                dev_err!(
                    self.dev.as_ref(),
                    "Failed to reserve invalidated context, leaking it for safety.\n"
                );
                core::mem::forget(retained);
                continue;
            }
            // This cannot fail after the successful reservation. Preserve the object even if
            // the vector implementation ever violates that contract.
            if let Err(err) = powered.push_within_capacity(retained) {
                core::mem::forget(err.0);
            }

            // Bound the memory held when no PowerOff boundary arrives, oldest first.
            release_oldest_powered(&mut powered);
        }

        let mut guard = self.alloc.lock();
        // Use up what the last flush covered before considering another one.
        if guard.reclaim_flushed_garbage() {
            return guard;
        }

        let (garbage_count, garbage_bytes) = guard.private.garbage();
        let (ro_garbage_count, ro_garbage_bytes) = guard.gpu_ro.garbage();

        match garbage_action(
            (garbage_count, garbage_bytes),
            (ro_garbage_count, ro_garbage_bytes),
            self.has_device_control(),
        ) {
            GarbageAction::Keep => {}
            GarbageAction::Hold => {
                if !self.garbage_held.swap(true, Ordering::Relaxed) {
                    dev_warn!(
                        self.dev.as_ref(),
                        "No firmware cache flush on this firmware: holding freed firmware memory (private: {} objects, {} bytes, gpuro: {} objects, {} bytes)\n",
                        garbage_count,
                        garbage_bytes,
                        ro_garbage_count,
                        ro_garbage_bytes
                    );
                }
            }
            GarbageAction::Collect => {
                mod_dev_dbg!(
                    self.dev,
                    "Collecting kalloc garbage (private: {} objects, {} bytes, gpuro: {} objects, {} bytes)\n",
                    garbage_count,
                    garbage_bytes,
                    ro_garbage_count,
                    ro_garbage_bytes
                );
                if self.flush_fw_cache().is_err() {
                    dev_err!(self.dev.as_ref(), "Failed to flush FW cache\n");
                } else {
                    guard.garbage_flushed(garbage_count, ro_garbage_count);
                }
            }
        }

        guard
    }

    fn bind_vm(&self, vm: &mmu::Vm) -> Result<mmu::VmBind> {
        self.uat.bind(vm)
    }

    fn kick_firmware(&self) -> Result {
        if self.is_crashed() {
            return Err(ENODEV);
        }

        self.ring_doorbell(MSG_TX_DOORBELL | DOORBELL_KICKFW)
    }

    fn flush_fw_cache(&self) -> Result {
        mod_dev_dbg!(self.dev, "Flushing coprocessor data cache\n");

        if self.is_crashed() {
            return Err(ENODEV);
        }

        // ctx_0 == 0xff or ctx_1 == 0xff cause no effect on context,
        // but this command does a full cache flush too, so abuse it
        // for that.

        let dc = fw::channels::DeviceControlMsg::ver::DestroyContext {
            unk_4: 0,

            ctx_23: 0,
            #[ver(V < V13_3)]
            __pad0: Default::default(),
            unk_c: U32(0),
            unk_10: U32(0),
            ctx_0: 0xff,
            ctx_1: 0xff,
            ctx_4: 0,
            #[ver(V < V13_3)]
            __pad1: Default::default(),
            #[ver(V < V13_3)]
            unk_18: 0,
            gpu_context: None,
            __pad2: Default::default(),
        };

        let mut txch = self.tx_channels.lock();
        let token = self.send_device_control(&mut txch, &dc)?;
        txch.device_control.wait_for(token)?;
        Ok(())
    }

    fn handle_timeout(&self, counter: u32, event_slot: i32, unk: u32) {
        let (log, suppressed) = self.fault_log_ratelimit();
        if log {
            if suppressed > 0 {
                dev_err!(
                    self.dev.as_ref(),
                    "(+{} suppressed GPU fault/timeout reports)\n",
                    suppressed
                );
            }
            dev_err!(self.dev.as_ref(), " (\\________/) \n");
            dev_err!(self.dev.as_ref(), "  |        |  \n");
            dev_err!(self.dev.as_ref(), "'.| \\  , / |.'\n");
            dev_err!(self.dev.as_ref(), "--| / (( \\ |--\n");
            dev_err!(self.dev.as_ref(), ".'|  _-_-  |'.\n");
            dev_err!(self.dev.as_ref(), "  |________|  \n");
            dev_err!(self.dev.as_ref(), "** GPU timeout nya~!!!!! **\n");
            dev_err!(self.dev.as_ref(), "  Event slot: {}\n", event_slot);
            dev_err!(self.dev.as_ref(), "  Timeout count: {}\n", counter);
            dev_err!(self.dev.as_ref(), "  Unk: {}\n", unk);
        }

        // If we have fault info, consider it a fault.
        let error = match self.get_fault_info(log) {
            Some(info) => workqueue::WorkError::Fault(info),
            None => workqueue::WorkError::Timeout,
        };
        self.mark_pending_events(event_slot.try_into().ok(), error, log);
        self.recover(log);
    }

    fn handle_fault(&self) {
        let (log, suppressed) = self.fault_log_ratelimit();
        if log {
            if suppressed > 0 {
                dev_err!(
                    self.dev.as_ref(),
                    "(+{} suppressed GPU fault/timeout reports)\n",
                    suppressed
                );
            }
            dev_err!(self.dev.as_ref(), " (\\________/) \n");
            dev_err!(self.dev.as_ref(), "  |        |  \n");
            dev_err!(self.dev.as_ref(), "'.| \\  , / |.'\n");
            dev_err!(self.dev.as_ref(), "--| / (( \\ |--\n");
            dev_err!(self.dev.as_ref(), ".'|  _-_-  |'.\n");
            dev_err!(self.dev.as_ref(), "  |________|  \n");
            dev_err!(self.dev.as_ref(), "GPU fault nya~!!!!!\n");
        }
        let error = match self.get_fault_info(log) {
            Some(info) => workqueue::WorkError::Fault(info),
            None => workqueue::WorkError::Unknown,
        };
        self.mark_pending_events(None, error, log);
        self.recover(log);
    }

    fn handle_channel_error(
        &self,
        error_type: ChannelErrorType,
        pipe_type: u32,
        event_slot: u32,
        event_value: u32,
    ) {
        let (log, suppressed) = self.fault_log_ratelimit();
        if log {
            if suppressed > 0 {
                dev_err!(
                    self.dev.as_ref(),
                    "(+{} suppressed GPU fault/timeout reports)\n",
                    suppressed
                );
            }
            dev_err!(self.dev.as_ref(), " (\\________/) \n");
            dev_err!(self.dev.as_ref(), "  |        |  \n");
            dev_err!(self.dev.as_ref(), "'.| \\  , / |.'\n");
            dev_err!(self.dev.as_ref(), "--| / (( \\ |--\n");
            dev_err!(self.dev.as_ref(), ".'|  _-_-  |'.\n");
            dev_err!(self.dev.as_ref(), "  |________|  \n");
            dev_err!(self.dev.as_ref(), "GPU channel error nya~!!!!!\n");
            dev_err!(self.dev.as_ref(), "  Error type: {:?}\n", error_type);
            dev_err!(self.dev.as_ref(), "  Pipe type: {}\n", pipe_type);
            dev_err!(self.dev.as_ref(), "  Event slot: {}\n", event_slot);
            dev_err!(self.dev.as_ref(), "  Event value: {:#x?}\n", event_value);
        }

        self.event_manager.mark_error(
            event_slot,
            event_value,
            workqueue::WorkError::ChannelError(error_type),
        );

        let wq = match self.event_manager.get_owner(event_slot) {
            Some(wq) => wq,
            None => {
                dev_err!(
                    self.dev.as_ref(),
                    "Workqueue not found for this event slot!\n"
                );
                return;
            }
        };

        let wq = match wq.as_any().downcast_ref::<workqueue::WorkQueue::ver>() {
            Some(wq) => wq,
            None => {
                dev_crit!(self.dev.as_ref(), "GpuManager mismatched with WorkQueue!\n");
                return;
            }
        };

        if debug_enabled(DebugFlags::VerboseFaults) {
            wq.dump_info();
        }

        let dc = fw::channels::DeviceControlMsg::ver::RecoverChannel {
            pipe_type,
            work_queue: wq.info_pointer(),
            event_value,
            __pad: Default::default(),
        };

        mod_dev_dbg!(self.dev, "Recover Channel command: {:?}\n", &dc);
        let mut txch = self.tx_channels.lock();

        match self.send_device_control(&mut txch, &dc) {
            Err(_) => dev_err!(
                self.dev.as_ref(),
                "Failed to send Recover Channel command\n"
            ),
            Ok(token) if txch.device_control.wait_for(token).is_err() => dev_err!(
                self.dev.as_ref(),
                "Timed out waiting for Recover Channel command\n"
            ),
            Ok(_) => {}
        }

        if debug_enabled(DebugFlags::VerboseFaults) {
            wq.dump_info();
        }
    }

    fn ack_grow(&self, buffer_slot: u32, vm_slot: u32, counter: u32) {
        let halt_count = self
            .initdata
            .fw_status
            .with(|raw, _inner| raw.flags.halt_count.load(Ordering::Relaxed));

        let dc = fw::channels::DeviceControlMsg::ver::GrowTVBAck {
            unk_4: 1,
            buffer_slot,
            vm_slot,
            counter,
            subpipe: 0, // TODO
            halt_count: U64(halt_count),
            __pad: Default::default(),
        };

        mod_dev_dbg!(self.dev, "TVB Grow Ack command: {:?}\n", &dc);

        let mut txch = self.tx_channels.lock();

        if self.send_device_control(&mut txch, &dc).is_err() {
            dev_err!(self.dev.as_ref(), "Failed to send TVB Grow Ack command\n");
        }
    }

    fn fwctl(&self, msg: fw::channels::FwCtlMsg) -> Result {
        if self.is_crashed() {
            return Err(ENODEV);
        }

        let mut fwctl = self.fwctl_channel.lock();
        let token = {
            let mut guard = self.rtkit.lock();
            let mut rtk = guard.as_mut().as_pin_mut().ok_or(ENODEV)?;
            self.sleep_gate(rtk.as_mut())?;
            let token = fwctl.send(&msg)?;
            rtk.send_message(EP_DOORBELL, MSG_FWCTL)?;
            token
        };
        fwctl.wait_for(token)?;
        Ok(())
    }

    fn get_cfg(&self) -> &'static hw::HwConfig {
        self.cfg
    }

    fn get_dyncfg(&self) -> &hw::DynConfig {
        &self.dyncfg
    }

    fn free_context(&self, ctx: workqueue::RetiredContext) {
        let mut garbage = self.garbage_contexts.lock();
        if !should_invalidate_retired_context(ctx.fw_epoch, self.uat.firmware_epoch()) {
            return;
        }

        if garbage.reserve(1, GFP_KERNEL).is_err() {
            dev_err!(
                self.dev.as_ref(),
                "Failed to reserve freed context, leaking it for safety.\n"
            );
            core::mem::forget(ctx);
            return;
        }
        if let Err(err) = garbage.push_within_capacity(ctx) {
            core::mem::forget(err.0);
        }
    }

    fn fw_power_off(&self) {
        let mut released = KVec::new();
        core::mem::swap(&mut *self.powered_contexts.lock(), &mut released);
        mod_dev_dbg!(
            self.dev,
            "Releasing {} invalidated GPU contexts after firmware PowerOff\n",
            released.len()
        );
        core::mem::drop(released);
    }

    fn cooling_note_pstate(&self, pstate: u32) {
        if let Some(cooling) = &self.cooling {
            cooling.set_pstate(pstate);
        }
    }

    fn cooling_note_util(&self, util: u32) {
        let Some(cooling) = &self.cooling else {
            return;
        };
        cooling.set_util(util);
        if let Some(pstate) = self.desired_ceiling_pstate() {
            if self.last_ceiling_pstate.load(Ordering::Relaxed) != pstate {
                self.update_globals();
            }
        }
    }
}

#[versions(AGX)]
impl GpuManagerPriv for GpuManager::ver {
    fn end_op(&self) {
        let val = self
            .initdata
            .globals
            .with(|raw, _inner| raw.pending_submissions.fetch_sub(1, Ordering::Release));

        mod_dev_dbg!(self.dev, "OP end (pending: {})\n", val - 1);
        // SAFETY: Pairs with the begin call in start_op(); callable from any context.
        unsafe { kernel::bindings::apple_pmp_agx_activity_end() };
    }

    fn end_queued_job(&self) {
        self.queued_jobs.fetch_sub(1, Ordering::Release);
    }

    fn end_pmgr_busy(&self) {
        if self.pmgr_active_jobs.fetch_sub(1, Ordering::AcqRel) == 1 {
            self.report_clpc_activity();
        }
    }

    fn end_sleep_admit(&self) {
        self.sleep_admitted_jobs.fetch_sub(1, Ordering::Release);
    }
}

/// Whether `pm_hibernate_restored_cold()` indicates a cold restore.
/// Both `1` (same-PA record) and negative errors such as `-ENODATA` (e.g. EFI
/// physical KASLR relocation) fail safe as cold restores; only `0` is same-boot.
pub(crate) fn hib_restore_is_cold(restored_cold: core::ffi::c_int) -> bool {
    restored_cold != 0
}

/// Gate check for any RTKit message when the GPU is crashed or sealed for sleep/hibernation.
fn sleep_gate_result(crashed: bool, sleep_sealed: bool) -> Result {
    if crashed {
        return Err(ENODEV);
    }
    if sleep_sealed {
        return Err(EBUSY);
    }
    Ok(())
}

/// Whether `sleep_complete()` may clear `sleep_sealed` when no S2R commit-stop is active.
#[cfg(any(CONFIG_APPLE_SOC_SLEEP, CONFIG_KUNIT))]
fn sleep_complete_should_unseal(crashed: bool, hib_frozen: bool) -> bool {
    !crashed && !hib_frozen
}

/// Whether all GPU submissions, queued jobs, workqueue event slots, and PMGR/sleep-admit
/// tracking have drained for hibernation quiesce.
fn hib_quiesce_is_idle(
    pending_ops: u32,
    live_events: usize,
    queued_jobs: u32,
    pmgr_active: u32,
    sleep_admitted: u32,
) -> bool {
    pending_ops == 0
        && live_events == 0
        && queued_jobs == 0
        && pmgr_active == 0
        && sleep_admitted == 0
}

/// Whether legacy GPU shutdown must fail closed by retaining RTKit shared buffers
/// and pinning the module until reboot.
fn legacy_shutdown_retains_resources(
    already_parked: bool,
    was_crashed: bool,
    rtkit_stopped: bool,
    has_asc: bool,
) -> bool {
    !has_asc || was_crashed || (!already_parked && !rtkit_stopped)
}

#[kunit_tests(asahi_gpu_garbage)]
mod tests {
    use super::*;

    /// Invalidated contexts in invalidation order, numbered from 0.
    fn invalidated(count: usize) -> KVec<usize> {
        let mut powered = KVec::with_capacity(count, GFP_KERNEL).unwrap();
        for context in 0..count {
            powered.push(context, GFP_KERNEL).unwrap();
            release_oldest_powered(&mut powered);
        }
        powered
    }

    #[test]
    fn contexts_up_to_the_bound_all_wait_for_poweroff() {
        let powered = invalidated(MAX_POWERED_CONTEXTS);
        assert_eq!(powered.len(), MAX_POWERED_CONTEXTS);
        assert_eq!(powered[0], 0);
    }

    #[test]
    fn churn_without_poweroff_holds_only_the_newest_contexts() {
        // Four times the bound without a PowerOff: without the bound all would be held.
        let churned = 4 * MAX_POWERED_CONTEXTS;
        let powered = invalidated(churned);
        assert_eq!(powered.len(), MAX_POWERED_CONTEXTS);
        // The ones invalidated longest ago went first, and the order is kept.
        assert_eq!(powered[0], churned - MAX_POWERED_CONTEXTS);
        assert!(powered.windows(2).all(|pair| pair[1] == pair[0] + 1));
        assert_eq!(powered[MAX_POWERED_CONTEXTS - 1], churned - 1);
    }

    const UNDER: (usize, usize) = (MAX_FW_ALLOC_GARBAGE_OBJECTS, MAX_FW_ALLOC_GARBAGE_BYTES);
    const OVER_COUNT: (usize, usize) = (MAX_FW_ALLOC_GARBAGE_OBJECTS + 1, 0);
    const OVER_BYTES: (usize, usize) = (1, MAX_FW_ALLOC_GARBAGE_BYTES + 1);

    #[test]
    fn under_the_limits_keeps_holding() {
        assert_eq!(garbage_action(UNDER, UNDER, true), GarbageAction::Keep);
        assert_eq!(garbage_action(UNDER, UNDER, false), GarbageAction::Keep);
    }

    #[test]
    fn over_a_limit_collects_with_device_control() {
        assert_eq!(
            garbage_action(OVER_COUNT, UNDER, true),
            GarbageAction::Collect
        );
        assert_eq!(
            garbage_action(UNDER, OVER_BYTES, true),
            GarbageAction::Collect
        );
    }

    /// The G14 firmware 27.2 graph has no device-control channel. Its scene allocations used
    /// to reach the legacy cache flush here and panic on the missing RTKit transport.
    #[test]
    fn over_a_limit_holds_without_device_control() {
        assert_eq!(
            garbage_action(OVER_COUNT, UNDER, false),
            GarbageAction::Hold
        );
        assert_eq!(
            garbage_action(UNDER, OVER_BYTES, false),
            GarbageAction::Hold
        );
        assert_eq!(
            garbage_action(OVER_BYTES, OVER_COUNT, false),
            GarbageAction::Hold
        );
    }

    #[test]
    fn flushed_garbage_is_reclaimed_in_bounded_steps() {
        assert_eq!(FlushedGarbage::default().next_step(), 0);

        for count in [0, 1, 100, MAX_FW_ALLOC_GARBAGE_OBJECTS + 1, 100_000] {
            let mut flushed = FlushedGarbage::new(count);
            let mut reclaimed = 0;
            for _ in 0..GARBAGE_RECLAIM_STEPS {
                let step = flushed.next_step();
                assert!(step <= count.div_ceil(GARBAGE_RECLAIM_STEPS));
                reclaimed += step;
            }
            // Everything the flush covered, and nothing freed after it.
            assert_eq!(reclaimed, count);
            assert_eq!(flushed.next_step(), 0);
        }
    }

    #[test]
    fn retired_context_only_invalidates_in_matching_firmware_epoch() {
        assert!(should_invalidate_retired_context(0, 0));
        assert!(should_invalidate_retired_context(2, 2));
        assert!(!should_invalidate_retired_context(0, 1));
        assert!(!should_invalidate_retired_context(1, 2));
    }

    #[test]
    fn hib_restore_treats_enodata_as_cold_restore() {
        assert!(hib_restore_is_cold(1));
        assert!(hib_restore_is_cold(-61)); // -ENODATA
        assert!(!hib_restore_is_cold(0));
    }

    #[test]
    fn sleep_complete_and_gate_preserve_containment_seal() {
        assert!(sleep_complete_should_unseal(false, false));
        assert!(!sleep_complete_should_unseal(true, false));
        assert!(!sleep_complete_should_unseal(false, true));
        assert!(!sleep_complete_should_unseal(true, true));
        assert_eq!(sleep_gate_result(false, false), Ok(()));
        assert_eq!(sleep_gate_result(false, true), Err(EBUSY));
        assert_eq!(sleep_gate_result(true, false), Err(ENODEV));
        assert_eq!(sleep_gate_result(true, true), Err(ENODEV));
    }

    #[test]
    fn rx_work_requeues_on_more_work_until_drained_and_stops_when_sealed() {
        let state = AtomicU32::new(RX_WORK_PENDING | RX_WORK_RUNNING);
        let mut polls = 0usize;
        let mut requeues = 0usize;

        // First two passes hit the RX poll budget (`more_work = true`) and requeue
        // without transiently clearing `RX_WORK_RUNNING`; third pass drains cleanly.
        let mut queued = true;
        while queued {
            queued = false;
            run_rx_work(
                &state,
                |s| s,
                |s| {
                    polls += 1;
                    if polls == 1 {
                        // Simulate a concurrent doorbell arriving mid-poll.
                        s.fetch_or(RX_WORK_PENDING, Ordering::AcqRel);
                    }
                    polls < 3
                },
                |_| true,
                |_| {
                    requeues += 1;
                    queued = true;
                    Ok(())
                },
            );
            if queued {
                assert_ne!(state.load(Ordering::Acquire) & RX_WORK_RUNNING, 0);
            }
        }
        assert_eq!(polls, 3);
        assert_eq!(requeues, 2);
        assert_eq!(state.load(Ordering::Acquire), 0);

        // Once crashed or sealed for sleep/hibernation, `more_work` does not requeue.
        state.store(RX_WORK_PENDING | RX_WORK_RUNNING, Ordering::Release);
        let mut sealed_requeues = 0usize;
        run_rx_work(
            &state,
            |s| s,
            |_| true,
            |_| false,
            |_| {
                sealed_requeues += 1;
                Ok(())
            },
        );
        assert_eq!(sealed_requeues, 0);
        assert_eq!(state.load(Ordering::Acquire), 0);

        // A failed requeue (queue torn down) clears `rx_work_state` cleanly.
        state.store(RX_WORK_PENDING | RX_WORK_RUNNING, Ordering::Release);
        run_rx_work(&state, |s| s, |_| true, |_| true, Err);
        assert_eq!(state.load(Ordering::Acquire), 0);
    }

    #[test]
    fn hib_quiesce_requires_zero_ops_and_zero_event_slots() {
        assert!(hib_quiesce_is_idle(0, 0, 0, 0, 0));
        assert!(!hib_quiesce_is_idle(1, 0, 0, 0, 0));
        assert!(!hib_quiesce_is_idle(0, 1, 0, 0, 0));
        assert!(!hib_quiesce_is_idle(0, 0, 1, 0, 0));
        assert!(!hib_quiesce_is_idle(0, 0, 0, 1, 0));
        assert!(!hib_quiesce_is_idle(0, 0, 0, 0, 1));
        assert!(!hib_quiesce_is_idle(1, 1, 1, 1, 1));
    }

    #[test]
    fn legacy_shutdown_retention_policy_fails_closed() {
        // Confirmed RTKit stop + ASC halt releases buffers and allows module unload.
        assert!(!legacy_shutdown_retains_resources(false, false, true, true));
        // Already parked (not crashed) + ASC halt also releases cleanly.
        assert!(!legacy_shutdown_retains_resources(true, false, false, true));
        // Crashed firmware always retains, even if marked parked.
        assert!(legacy_shutdown_retains_resources(true, true, false, true));
        assert!(legacy_shutdown_retains_resources(true, true, true, true));

        // Missing ASC control always retains.
        assert!(legacy_shutdown_retains_resources(false, false, true, false));
        assert!(legacy_shutdown_retains_resources(true, false, true, false));

        // Failed RTKit stop or crashed unparked firmware retains buffers + module.
        assert!(legacy_shutdown_retains_resources(false, false, false, true));
        assert!(legacy_shutdown_retains_resources(false, true, true, true));
        assert!(legacy_shutdown_retains_resources(false, true, false, true));
    }

    #[test]
    fn legacy_shutdown_breaks_three_arc_cycles_and_drops() {
        #[pin_data(PinnedDrop)]
        struct CycleNode {
            dropped: Arc<AtomicBool>,
            #[pin]
            rtkit_ref: Mutex<Option<Arc<CycleNode>>>,
            #[pin]
            event_ref: Mutex<Option<Arc<CycleNode>>>,
            #[pin]
            stats_ref: Mutex<Option<Arc<CycleNode>>>,
        }

        #[pinned_drop]
        impl PinnedDrop for CycleNode {
            fn drop(self: Pin<&mut Self>) {
                self.dropped.store(true, Ordering::Release);
            }
        }

        impl CycleNode {
            fn shutdown(&self) {
                let rtk = self.rtkit_ref.lock().take();
                drop(rtk);
                let ev = self.event_ref.lock().take();
                drop(ev);
                let st = self.stats_ref.lock().take();
                drop(st);
            }
        }

        let dropped = Arc::new(AtomicBool::new(false), GFP_KERNEL).unwrap();
        let node_dropped = dropped.clone();
        let node = Arc::pin_init(
            pin_init!(CycleNode {
                dropped: node_dropped,
                rtkit_ref <- new_mutex!(None),
                event_ref <- new_mutex!(None),
                stats_ref <- new_mutex!(None),
            }),
            GFP_KERNEL,
        )
        .unwrap();

        *node.rtkit_ref.lock() = Some(node.clone());
        *node.event_ref.lock() = Some(node.clone());
        *node.stats_ref.lock() = Some(node.clone());

        // Shutdown must be idempotent and drop all three internal references.
        node.shutdown();
        node.shutdown();

        // Only the caller's `Arc` remains; `into_unique_or_drop` succeeds iff count == 1.
        let unique = Arc::into_unique_or_drop(node);
        assert!(unique.is_some());
        assert!(!dropped.load(Ordering::Acquire));

        drop(unique);
        assert!(dropped.load(Ordering::Acquire));
    }

    #[test]
    fn legacy_shutdown_retained_preserves_manager_cycles_across_calls() {
        #[pin_data(PinnedDrop)]
        struct RetainedCycleNode {
            dropped: Arc<AtomicBool>,
            retained_on_shutdown: AtomicBool,
            #[pin]
            rtkit_ref: Mutex<Option<Arc<RetainedCycleNode>>>,
            #[pin]
            event_ref: Mutex<Option<Arc<RetainedCycleNode>>>,
            #[pin]
            stats_ref: Mutex<Option<Arc<RetainedCycleNode>>>,
        }

        #[pinned_drop]
        impl PinnedDrop for RetainedCycleNode {
            fn drop(self: Pin<&mut Self>) {
                self.dropped.store(true, Ordering::Release);
            }
        }

        impl RetainedCycleNode {
            fn shutdown(&self, retain_resources: bool) {
                if let Some(rtk) = self.rtkit_ref.lock().take() {
                    if retain_resources {
                        self.retained_on_shutdown.store(true, Ordering::Release);
                    }
                    drop(rtk);
                }
                if !self.retained_on_shutdown.load(Ordering::Acquire) {
                    let ev = self.event_ref.lock().take();
                    drop(ev);
                    let st = self.stats_ref.lock().take();
                    drop(st);
                }
            }

            fn release_test_cycles(&self) {
                let ev = self.event_ref.lock().take();
                drop(ev);
                let st = self.stats_ref.lock().take();
                drop(st);
            }
        }

        let dropped = Arc::new(AtomicBool::new(false), GFP_KERNEL).unwrap();
        let node_dropped = dropped.clone();
        let node = Arc::pin_init(
            pin_init!(RetainedCycleNode {
                dropped: node_dropped,
                retained_on_shutdown: AtomicBool::new(false),
                rtkit_ref <- new_mutex!(None),
                event_ref <- new_mutex!(None),
                stats_ref <- new_mutex!(None),
            }),
            GFP_KERNEL,
        )
        .unwrap();

        *node.rtkit_ref.lock() = Some(node.clone());
        *node.event_ref.lock() = Some(node.clone());
        *node.stats_ref.lock() = Some(node.clone());

        // First call (unbind) latches retained_on_shutdown and drops rtkit only;
        // second call (Drop) must still preserve RX channel manager backlinks so
        // kernel DMA allocators and UAT mappings remain pinned until reboot.
        node.shutdown(true);
        node.shutdown(false);

        assert!(node.retained_on_shutdown.load(Ordering::Acquire));
        assert!(node.rtkit_ref.lock().is_none());
        assert!(node.event_ref.lock().is_some());
        assert!(node.stats_ref.lock().is_some());
        assert!(!dropped.load(Ordering::Acquire));

        // Break the cycle explicitly so KUnit exits without leaking memory.
        node.release_test_cycles();
        let unique = Arc::into_unique_or_drop(node);
        assert!(unique.is_some());
        drop(unique);
        assert!(dropped.load(Ordering::Acquire));
    }
}
