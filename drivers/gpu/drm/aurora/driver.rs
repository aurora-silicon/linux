// SPDX-License-Identifier: GPL-2.0-only

//! Aurora DRM driver registration, platform probe/unbind, and Device Tree
//! match table (G15S, G16G, G17P, and the T6050's G17S and G17C).

use core::ffi::c_void;
use core::fmt::Write as _;
use core::sync::atomic::AtomicU32;
use kernel::bindings;
use kernel::device::{Core, DeviceContext};
use kernel::dma::{Device as DmaDevice, DmaMask};
use kernel::drm::{self, ioctl};
use kernel::macros::vtable;
use kernel::of;
use kernel::platform;
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::sync::Arc;

use crate::chip::{self, ChipSpec, OppTable, Topology};
use crate::file::AuroraFile;
use crate::fw::Firmware;
use crate::gem::AuroraGemData;
use crate::resources::M5Policy;
use crate::shim::{ClpcGuard, CoolingGuard, IoRegion, PmGuard};
use crate::uat::Uat;

pub(crate) struct AuroraDrmDriver;
pub(crate) type AuroraDrmDevice<Ctx = drm::Normal> = drm::Device<AuroraDrmDriver, Ctx>;

const INFO: drm::driver::DriverInfo = drm::driver::DriverInfo {
    major: 3,
    minor: 3,
    patchlevel: 0,
    name: c"aurora-agx",
    desc: c"Aurora GPU driver for Apple Silicon AGX",
};

#[pin_data]
pub(crate) struct AuroraRegData<'a> {
    pub(crate) raw_dev: *mut bindings::device,
    pub(crate) spec: &'static ChipSpec,
    pub(crate) topo: Topology,
    /// Compute private-memory planner; `Some` exactly where
    /// `DRM_AURORA_FEAT_COMPUTE_RESOURCES` is reported.
    pub(crate) compute_policy: Option<M5Policy>,
    pub(crate) uat: Arc<Uat>,
    pub(crate) fw: Arc<Firmware>,
    /// GPU memory accounting and admission (stock `memacct::LEDGER`), shared with the firmware.
    pub(crate) ledger: Arc<crate::gem::Ledger>,
    pub(crate) idle: crate::file::IdleVms,
    pub(crate) next_vm_id: AtomicU32,
    pub(crate) next_queue_id: AtomicU32,
    /// The device's pools shared between processes.
    pub(crate) quota: Arc<crate::file::FileQuota>,
    _marker: core::marker::PhantomData<&'a ()>,
}

// SAFETY: `raw_dev` is bound for the lifetime of `AuroraRegData<'a>`; all other fields are Send+Sync.
unsafe impl Send for AuroraRegData<'_> {}
// SAFETY: all shared fields are immutable, atomic, or internally synchronized.
unsafe impl Sync for AuroraRegData<'_> {}

#[vtable]
impl drm::driver::Driver for AuroraDrmDriver {
    type Data = ();
    type RegistrationData<'a> = AuroraRegData<'a>;
    type File = AuroraFile;
    type Object = drm::gem::shmem::Object<AuroraGemData>;
    type ParentDevice<Ctx: DeviceContext> = platform::Device<Ctx>;

    const INFO: drm::driver::DriverInfo = INFO;
    const FEAT_RENDER: bool = true;
    const FEAT_SYNCOBJ: bool = true;
    const FEAT_SYNCOBJ_TIMELINE: bool = true;

    kernel::declare_drm_ioctls! {
        (AURORA_GET_INFO,        drm_aurora_device_info,
            ioctl::RENDER_ALLOW, crate::file::AuroraFile::get_info),
        (AURORA_GET_TIME,        drm_aurora_get_time,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::get_time),
        (AURORA_VM_CREATE,       drm_aurora_vm_create,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::vm_create),
        (AURORA_VM_DESTROY,      drm_aurora_vm_destroy,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::vm_destroy),
        (AURORA_VM_BIND,         drm_aurora_vm_bind,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::vm_bind),
        (AURORA_GEM_CREATE,      drm_aurora_gem_create,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::gem_create),
        (AURORA_GEM_USERPTR,     drm_aurora_gem_userptr,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::gem_userptr),
        (AURORA_GEM_MMAP_OFFSET, drm_aurora_gem_mmap_offset,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::gem_mmap_offset),
        (AURORA_QUEUE_CREATE,    drm_aurora_queue_create,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::queue_create),
        (AURORA_QUEUE_DESTROY,   drm_aurora_queue_destroy,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::queue_destroy),
        (AURORA_KICK,            drm_aurora_kick,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::kick),
        (AURORA_GEM_MADVISE,     drm_aurora_gem_madvise,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::gem_madvise),
    }
}

pub(crate) struct AuroraPlatformDriver;

/// Tells the firmware object when a system suspend has ended; unregistered on drop.
struct PostSuspend {
    ptr: *mut core::ffi::c_void,
    _fw: Arc<Firmware>,
}

impl PostSuspend {
    fn new(fw: &Arc<Firmware>) -> Result<Self> {
        let data = Arc::as_ptr(fw).cast_mut().cast();
        // SAFETY: `_fw` keeps the firmware object alive until `drop` has unregistered.
        let ptr = unsafe { crate::shim::pm_post_register(post_suspend, data) }?;
        Ok(Self { ptr, _fw: fw.clone() })
    }
}

impl Drop for PostSuspend {
    fn drop(&mut self) {
        // SAFETY: registered in `new`, unregistered only here.
        unsafe { crate::shim::pm_post_unregister(self.ptr) };
    }
}

/// # Safety
///
/// `data` must be the firmware object `PostSuspend::new` registered.
unsafe extern "C" fn post_suspend(data: *mut core::ffi::c_void) {
    // SAFETY: `PostSuspend` holds a reference while the notifier is registered.
    unsafe { &*data.cast::<Firmware>() }.stage_a_post_suspend();
}

pub(crate) struct AuroraPlatformData<'bound> {
    post_suspend: Option<PostSuspend>,
    _drm_dev: ARef<AuroraDrmDevice>,
    reg: Option<Pin<KBox<drm::Registration<'bound, AuroraDrmDriver>>>>,
    fw: Arc<Firmware>,
    _uat: Arc<Uat>,
    _cooling: Option<CoolingGuard>,
    _clpc: Arc<ClpcGuard>,
    _pm: PmGuard,
}

// SAFETY: driver lifetime resources are torn down strictly in `Drop` order on unbind.
unsafe impl Send for AuroraPlatformData<'_> {}
// SAFETY: platform device data is only dropped on unbind.
unsafe impl Sync for AuroraPlatformData<'_> {}

impl Drop for AuroraPlatformData<'_> {
    fn drop(&mut self) {
        /* Unregister the DRM device first so no new ioctls can enter before firmware shutdown. */
        drop(self.reg.take());
        drop(self.post_suspend.take());
        self.fw.set_cooling_ctx(core::ptr::null_mut());
        self.fw.set_clpc_ctx(None);
        self.fw.shutdown();
    }
}

kernel::of_device_table!(
    OF_TABLE,
    <AuroraPlatformDriver as platform::Driver>::IdInfo,
    [
        /* Tier 3: G13/G14 (M1/M2 families) on firmware 27.2 (`v27_2_rt`). */
        (of::DeviceId::new(c"apple,agx-t8103"), 0x8103u32),
        (of::DeviceId::new(c"apple,agx-t6000"), 0x6000u32),
        (of::DeviceId::new(c"apple,agx-t6001"), 0x6001u32),
        (of::DeviceId::new(c"apple,agx-t6002"), 0x6002u32),
        (of::DeviceId::new(c"apple,agx-t8112"), 0x8112u32),
        (of::DeviceId::new(c"apple,agx-t6020"), 0x6020u32),
        (of::DeviceId::new(c"apple,agx-t6021"), 0x6021u32),
        (of::DeviceId::new(c"apple,agx-t6022"), 0x6022u32),
        (of::DeviceId::new(c"apple,agx-t8122"), 0x8122u32),
        (of::DeviceId::new(c"apple,agx-t6030"), 0x6030u32),
        (of::DeviceId::new(c"apple,agx-t6031"), 0x6031u32),
        (of::DeviceId::new(c"apple,agx-t6032"), 0x6032u32),
        (of::DeviceId::new(c"apple,agx-t6034"), 0x6034u32),
        (of::DeviceId::new(c"apple,agx-t8132"), 0x8132u32),
        (of::DeviceId::new(c"apple,agx-t6040"), 0x6040u32),
        (of::DeviceId::new(c"apple,agx-t6041"), 0x6041u32),
        (of::DeviceId::new(c"apple,agx-t8140"), 0x8140u32),
        (of::DeviceId::new(c"apple,agx-t8142"), 0x8142u32),
        /* Every T6050 GPU node lists one of these (an M5 Max's starts with
         * "apple,agx-g17c"); the ID registers select the board (stock driver.rs:218-224). */
        (of::DeviceId::new(c"gpu,t6050"), 0x6050u32),
        (of::DeviceId::new(c"apple,agx-t6050"), 0x6050u32),
        (of::DeviceId::new(c"apple,agx-g17s"), 0x6050u32),
        (of::DeviceId::new(c"apple,agx-t8152"), 0x8152u32),
    ]
);

/// Whether `drm/aurora` should bind a GPU of generation `gpu_gen`.
///
/// - `param == 0`: explicitly disabled.
/// - `param > 0`: explicitly enabled.
/// - `param < 0` (auto, default): M3+ (`gpu_gen >= 15`) always binds; M1/M2 (`gpu_gen < 15`)
///   yields to `drm/asahi` when `CONFIG_DRM_ASAHI` is enabled, and binds in standalone kernels.
pub(crate) const fn should_bind_generation(
    gpu_gen: u32,
    asahi_enabled: bool,
    g13_g14_param: i32,
    g15_plus_param: i32,
) -> bool {
    if gpu_gen < 15 {
        if g13_g14_param == 0 {
            false
        } else if g13_g14_param > 0 {
            true
        } else {
            !asahi_enabled
        }
    } else {
        g15_plus_param != 0
    }
}

struct SleepOps(bindings::dev_pm_ops);

// SAFETY: `dev_pm_ops` contains only stateless function pointers used by the PM core.
unsafe impl Sync for SleepOps {}

/// Borrow `&Firmware` from a bound platform device during a PM core callback.
///
/// # Safety
///
/// `dev` must be bound to `AuroraPlatformDriver` for the duration of the callback.
unsafe fn bound_fw<'a>(dev: *mut bindings::device) -> Option<&'a Arc<Firmware>> {
    // SAFETY: `platform::Adapter::probe_callback` stored `Pin<KBox<AuroraPlatformData>>`
    // in `dev_set_drvdata`, valid while the device remains bound.
    let ptr = unsafe { bindings::dev_get_drvdata(dev) }.cast::<AuroraPlatformData<'a>>();
    if ptr.is_null() {
        return None;
    }
    // SAFETY: `ptr` points to live `AuroraPlatformData` while bound.
    Some(unsafe { &(*ptr).fw })
}

/// # Safety
///
/// The PM core must keep `dev` bound to `AuroraPlatformDriver` throughout the callback.
unsafe extern "C" fn sleep_prepare(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: called by PM core on a bound `AuroraPlatformDriver` device.
    match unsafe { bound_fw(dev) } {
        Some(fw) => kernel::error::from_result(|| fw.stage_a_prepare().map(|()| 0)),
        None => EBUSY.to_errno(),
    }
}

/// A deep sleep that [`sleep_prepare`] would refuse goes to s2idle instead.
///
/// # Safety
///
/// `dev` must be the bound `AuroraPlatformDriver` device this was registered for.
unsafe extern "C" fn sleep_vetoes_deep(dev: *mut bindings::device) -> bool {
    // SAFETY: the sleep core asks only until the driver unbinds.
    unsafe { bound_fw(dev) }.is_some_and(|fw| fw.stage_a_vetoes_deep())
}

/// # Safety
///
/// The PM core must keep `dev` bound to `AuroraPlatformDriver` throughout the callback.
unsafe extern "C" fn sleep_complete(dev: *mut bindings::device) {
    // SAFETY: called by PM core on a bound `AuroraPlatformDriver` device.
    if let Some(fw) = unsafe { bound_fw(dev) } {
        fw.stage_a_complete();
    }
}

/// # Safety
///
/// The PM core must keep `dev` bound to `AuroraPlatformDriver` throughout the callback.
unsafe extern "C" fn sleep_suspend_noirq(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: called by PM core on a bound `AuroraPlatformDriver` device.
    let hold_fw = unsafe { bound_fw(dev) }.is_some_and(|fw| fw.stage_a_holds_genpd_noirq());
    crate::shim::sleep_pd_suspend_noirq_hold(dev, hold_fw)
}

/// # Safety
///
/// The PM core must keep `dev` bound to `AuroraPlatformDriver` throughout the callback.
unsafe extern "C" fn sleep_resume_noirq(dev: *mut bindings::device) -> core::ffi::c_int {
    crate::shim::sleep_pd_resume_noirq_release(dev)
}

/// # Safety
///
/// The PM core must keep `dev` bound to `AuroraPlatformDriver` throughout the callback.
unsafe extern "C" fn sleep_freeze(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: called by PM core on a bound `AuroraPlatformDriver` device.
    match unsafe { bound_fw(dev) } {
        Some(fw) => kernel::error::from_result(|| fw.hib_freeze().map(|()| 0)),
        None => 0,
    }
}

/// # Safety
///
/// The PM core must keep `dev` bound to `AuroraPlatformDriver` throughout the callback.
unsafe extern "C" fn sleep_freeze_noirq(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: called by PM core on a bound `AuroraPlatformDriver` device.
    let hold_fw = unsafe { bound_fw(dev) }.is_some_and(|fw| fw.hib_holds_genpd_noirq());
    if hold_fw {
        crate::shim::sleep_pd_suspend_noirq_hold(dev, true)
    } else {
        0
    }
}

/// # Safety
///
/// The PM core must keep `dev` bound to `AuroraPlatformDriver` throughout the callback.
unsafe extern "C" fn sleep_thaw_noirq(dev: *mut bindings::device) -> core::ffi::c_int {
    crate::shim::sleep_pd_resume_noirq_release(dev)
}

/// # Safety
///
/// The PM core must keep `dev` bound to `AuroraPlatformDriver` throughout the callback.
unsafe extern "C" fn sleep_thaw(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: called by PM core on a bound `AuroraPlatformDriver` device.
    if let Some(fw) = unsafe { bound_fw(dev) } {
        fw.hib_thaw();
    }
    0
}

/// # Safety
///
/// The PM core must keep `dev` bound to `AuroraPlatformDriver` throughout the callback.
unsafe extern "C" fn sleep_restore_noirq(dev: *mut bindings::device) -> core::ffi::c_int {
    let _ = crate::shim::sleep_pd_resume_noirq_release(dev);
    // SAFETY: Reads global hibernation restore state (`0` = in-place, `!= 0` = cold/unknown).
    let restored_cold = unsafe { bindings::pm_hibernate_restored_cold() };
    // SAFETY: called by PM core on a bound `AuroraPlatformDriver` device.
    if let Some(fw) = unsafe { bound_fw(dev) } {
        fw.hib_restore_noirq(restored_cold);
    }
    0
}

/// # Safety
///
/// The PM core must keep `dev` bound to `AuroraPlatformDriver` throughout the callback.
unsafe extern "C" fn sleep_restore(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: Reads global hibernation restore state (`0` = in-place, `!= 0` = cold/unknown).
    let restored_cold = unsafe { bindings::pm_hibernate_restored_cold() };
    // SAFETY: called by PM core on a bound `AuroraPlatformDriver` device.
    if let Some(fw) = unsafe { bound_fw(dev) } {
        fw.hib_restore(restored_cold);
    }
    0
}

static SLEEP_OPS: SleepOps = SleepOps(bindings::dev_pm_ops {
    prepare: Some(sleep_prepare),
    complete: Some(sleep_complete),
    suspend_noirq: Some(sleep_suspend_noirq),
    resume_noirq: Some(sleep_resume_noirq),
    freeze: Some(sleep_freeze),
    freeze_noirq: Some(sleep_freeze_noirq),
    thaw_noirq: Some(sleep_thaw_noirq),
    thaw: Some(sleep_thaw),
    poweroff: Some(sleep_freeze),
    restore_noirq: Some(sleep_restore_noirq),
    restore: Some(sleep_restore),
    // SAFETY: zero-initializing absent optional callbacks.
    ..unsafe { core::mem::zeroed() }
});

/// # Safety
///
/// `ctx` must point to a live `Firmware` throughout the callback; shutdown unregisters all
/// sysfs attributes and drains their callbacks before `Firmware` drops. Sysfs lends the
/// callback an exclusive output page.
unsafe extern "C" fn memory_sysfs_show(ctx: *mut c_void, buf: *mut u8, cap: usize) -> isize {
    if ctx.is_null() || buf.is_null() || cap == 0 {
        return EINVAL.to_errno() as isize;
    }
    // SAFETY: See the registration and lifetime contract above.
    let fw = unsafe { &*ctx.cast::<Firmware>() };
    // SAFETY: Sysfs supplies the output page and its length.
    let slice = unsafe { core::slice::from_raw_parts_mut(buf, cap) };
    let mut w = BufWriter { buf: slice, pos: 0 };
    let _ = fw.ledger().snapshot(&mut w);
    let _ = fw.pool_arena_stats().write(&mut w);
    w.pos as isize
}

/// # Safety
///
/// `ctx` must point to the registered ledger. Sysfs lends an exclusive output page.
unsafe extern "C" fn limits_sysfs_show(ctx: *mut c_void, buf: *mut u8, cap: usize) -> isize {
    // SAFETY: Firmware owns a ledger reference until sysfs callbacks have drained.
    let ledger = unsafe { &*ctx.cast::<crate::gem::Ledger>() };
    // SAFETY: Sysfs supplies the output page and its length.
    let slice = unsafe { core::slice::from_raw_parts_mut(buf, cap) };
    let mut w = BufWriter { buf: slice, pos: 0 };
    match ledger.commitment_percentages() {
        [0, 0] => writeln!(w, "default"),
        [device, client] => writeln!(w, "{device} {client}"),
    }
    .map_or(EINVAL.to_errno() as isize, |()| w.pos as isize)
}

/// # Safety
///
/// `ctx` must point to the registered ledger and `buf` must be readable for `len` bytes.
unsafe extern "C" fn limits_sysfs_store(ctx: *mut c_void, buf: *const u8, len: usize) -> i32 {
    // SAFETY: As in limits_sysfs_show, sysfs drains writers before teardown.
    let ledger = unsafe { &*ctx.cast::<crate::gem::Ledger>() };
    // SAFETY: The sysfs store buffer is immutable for the duration of the call.
    let input = unsafe { core::slice::from_raw_parts(buf, len) };
    kernel::error::from_result(|| ledger.set_commitment_limits(input).map(|()| 0))
}

/// # Safety
///
/// `ctx` must point to a live `Firmware` throughout the callback.
/// `buf` must be writable for `cap` bytes with exclusive access.
unsafe extern "C" fn stats_sysfs_show(ctx: *mut c_void, buf: *mut u8, cap: usize) -> isize {
    if ctx.is_null() || buf.is_null() || cap == 0 {
        return EINVAL.to_errno() as isize;
    }
    // SAFETY: `ctx` is `Arc::as_ptr(&fw)` and the devm sysfs attr is removed before `fw` drops.
    let fw = unsafe { &*ctx.cast::<Firmware>() };
    // SAFETY: sysfs passes a valid `PAGE_SIZE` writable buffer (`cap`).
    let slice = unsafe { core::slice::from_raw_parts_mut(buf, cap) };
    let mut w = BufWriter { buf: slice, pos: 0 };
    let _ = fw.agx_stats_snapshot().write(&mut w);
    w.pos as isize
}

struct BufWriter<'a> {
    buf: &'a mut [u8],
    pos: usize,
}

impl core::fmt::Write for BufWriter<'_> {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        let bytes = s.as_bytes();
        let avail = self.buf.len().saturating_sub(self.pos);
        let n = bytes.len().min(avail);
        self.buf[self.pos..self.pos + n].copy_from_slice(&bytes[..n]);
        self.pos += n;
        Ok(())
    }
}

/// # Safety
///
/// `ctx` must point to a live `Firmware` throughout the callback.
/// `buf` must be writable for `cap` bytes with exclusive access.
unsafe extern "C" fn stage_a_sysfs_show(ctx: *mut c_void, buf: *mut u8, cap: usize) -> isize {
    if ctx.is_null() || buf.is_null() || cap == 0 {
        return EINVAL.to_errno() as isize;
    }
    // SAFETY: `ctx` is `Arc::as_ptr(&fw)` and the devm sysfs attr is removed before `fw` drops.
    let fw = unsafe { &*ctx.cast::<Firmware>() };
    let (state, restarts, epoch, resumes, q, last) = fw.stage_a_status();
    // SAFETY: sysfs passes a valid `PAGE_SIZE` writable buffer (`cap`).
    let slice = unsafe { core::slice::from_raw_parts_mut(buf, cap) };
    let mut w = BufWriter { buf: slice, pos: 0 };
    let _ = writeln!(
        w,
        "state={} restarts={} epoch={} resumes={} open_files={} live_vms={} quarantined={} leaked_as={} last={}",
        state,
        restarts,
        epoch,
        resumes,
        q.open_files,
        q.live_vms,
        q.quarantined_total(),
        u8::from(q.address_space_leaked),
        last,
    );
    w.pos as isize
}

/// # Safety
///
/// `ctx` must point to a live `Firmware` throughout the callback.
/// `buf` must be readable for `len` bytes and remain immutable.
unsafe extern "C" fn stage_a_sysfs_store(ctx: *mut c_void, buf: *const u8, len: usize) -> i32 {
    if ctx.is_null() || buf.is_null() {
        return EINVAL.to_errno();
    }
    // SAFETY: `ctx` is `Arc::as_ptr(&fw)` and the devm sysfs attr is removed before `fw` drops.
    let fw = unsafe { &*ctx.cast::<Firmware>() };
    // SAFETY: sysfs passes a valid `len`-byte buffer.
    let raw = unsafe { core::slice::from_raw_parts(buf, len) };
    let Ok(text) = core::str::from_utf8(raw) else {
        return EINVAL.to_errno();
    };
    match text.trim() {
        "arm" => kernel::error::from_result(|| fw.stage_a_arm().map(|_| 0)),
        "cancel" | "disarm" => kernel::error::from_result(|| fw.stage_a_cancel().map(|()| 0)),
        _ => EINVAL.to_errno(),
    }
}

impl platform::Driver for AuroraPlatformDriver {
    type IdInfo = u32;
    type Data<'bound> = AuroraPlatformData<'bound>;

    const OF_ID_TABLE: Option<of::IdTable<Self::IdInfo>> = Some(&OF_TABLE);

    /// No manual unbind: once probed, the GPU firmware runs until reboot (see `retain_module`).
    fn suppress_bind_attrs() -> bool {
        true
    }

    fn pm_ops() -> Option<&'static bindings::dev_pm_ops> {
        Some(&SLEEP_OPS.0)
    }

    fn probe<'bound>(
        pdev: &'bound platform::Device<Core<'_>>,
        id_info: Option<&'bound Self::IdInfo>,
    ) -> impl PinInit<Self::Data<'bound>, Error> + 'bound {
        let res: Result<Self::Data<'bound>> = (|| {
            let chip_id = *id_info.ok_or(ENODEV)?;
            let base_spec = chip::lookup_by_id(chip_id).ok_or(ENODEV)?;
            if !should_bind_generation(
                base_spec.gpu_gen,
                cfg!(CONFIG_DRM_ASAHI),
                crate::module_parameters::g13_g14_support.value(),
                crate::module_parameters::g15_plus_support.value(),
            ) {
                dev_dbg!(
                    pdev.as_ref(),
                    "Aurora GPU: skipping {} probe by generation policy\n",
                    base_spec.name,
                );
                return Err(ENODEV);
            }
            /* Do not start GPU firmware in a restore kernel while hibernation resume from disk
             * is pending: the restored kernel expects a cold-staged ASC on cold restore. */
            // SAFETY: Only reads a global hibernation state flag.
            if unsafe { bindings::pm_hibernate_resume_pending() } {
                return Err(EPROBE_DEFER);
            }
            let dev = pdev.as_ref();
            let raw_dev = dev.as_raw();
            #[inline(never)]
            fn select_t8142_spec(dev: &kernel::device::Device) -> Result<&'static chip::ChipSpec> {
                let opp_count = dev
                    .of_node()
                    .and_then(|n| n.parse_phandle(c"operating-points-v2", 0))
                    .map(|tbl| tbl.children().count());
                opp_count
                    .and_then(chip::select_t8142_for_opp_count)
                    .ok_or_else(|| {
                        dev_err!(
                            dev,
                            "Aurora GPU: no T8142 configuration matches operating-points-v2 table ({:?} entries)\n",
                            opp_count,
                        );
                        ENODEV
                    })
            }
            let spec = if chip_id == 0x8142 {
                if crate::fw_compat::needs_m5_backend(dev) {
                    return Err(ENODEV);
                }
                select_t8142_spec(dev)?
            } else {
                base_spec
            };
            #[inline(never)]
            fn select_and_validate_fw(
                dev: &kernel::device::Device,
                spec: &'static chip::ChipSpec,
            ) -> Result<(&'static chip::ChipSpec, &'static crate::abi::AbiProfile)> {
                let version = crate::fw_compat::read_os_fw_version(dev);
                let mut text = [0u8; 64];
                let mut cells = [0u32; 3];
                let reported =
                    crate::shim::of_read_chosen_string(c"aurora,os-fw-version", &mut text) == 0
                        || crate::shim::of_read_chosen_string(c"asahi,os-fw-version", &mut text)
                            == 0
                        || crate::shim::of_read_u32_array(
                            dev.as_raw(),
                            c"apple,firmware-version",
                            &mut cells,
                        ) == 0;
                let Some((spec, prof)) = crate::abi::select_firmware(spec, version, reported)
                else {
                    dev_err!(
                        dev,
                        "Aurora GPU: T{:x}: no layout for boot firmware \"{}\" (version {:?}), GPU not started\n",
                        spec.chip_id,
                        core::str::from_utf8(&text).unwrap_or("").trim_end_matches('\0'),
                        version,
                    );
                    return Err(ENODEV);
                };
                if !reported {
                    dev_warn!(
                        dev,
                        "Aurora GPU: boot loader reported no firmware version, assuming {}.{}.{}\n",
                        prof.major,
                        prof.minor,
                        prof.patch,
                    );
                }
                if let Some(fw_ver) = version {
                    if crate::abi::firmware_predates_profile(spec, prof, fw_ver) {
                        dev_info!(
                            dev,
                            "Aurora GPU: {} needs firmware >= {}.{}.{}, booted {}.{}.{}\n",
                            spec.name,
                            prof.major,
                            prof.minor,
                            prof.patch,
                            fw_ver[0],
                            fw_ver[1],
                            fw_ver[2],
                        );
                        return Err(ENODEV);
                    }
                }
                crate::abi::validate_device_handoff(spec, dev)?;
                Ok((spec, prof))
            }
            let (spec, profile) = select_and_validate_fw(dev, spec)?;
            if let Some(display) = spec.classic.and_then(|layout| layout.display_compatible) {
                crate::shim::display_prepare(raw_dev, display.as_ptr())?;
            }
            // SAFETY: `pdev` embeds `struct device` at `bindings::platform_device::dev`.
            let raw_pdev =
                unsafe { kernel::container_of!(raw_dev, bindings::platform_device, dev) };

            /* Acquire optional CLPC GPU demand handle before powering GPU (honors -EPROBE_DEFER) */
            let clpc = Arc::new(ClpcGuard::get(raw_dev)?, GFP_KERNEL)?;
            crate::shim::sleep_pd_init(raw_dev)?;
            /* Acquire optional thermal cooling / PMP telemetry backstop for Classic GPUs
             * (honors -EPROBE_DEFER when an enabled apple,pmp telemetry provider has not probed). */
            let cooling = if spec.is_classic() {
                Some(CoolingGuard::register(raw_dev)?)
            } else {
                None
            };

            /* Stage 1: Power domains & runtime PM */
            let family = if spec.has_flag(chip::CHIP_F_ID_SELECT) {
                "Apple T6050, board from the ID registers"
            } else {
                spec.name
            };
            dev_dbg!(
                dev,
                "Aurora GPU probe [1/5]: powering domains ({})\n",
                family
            );
            let pm = PmGuard::attach(
                raw_dev,
                spec.has_flag(chip::CHIP_F_CLASSIC_PM) || spec.is_j813_forms(),
                spec.has_flag(chip::CHIP_F_PMP_GPU_PREP),
            )?;
            if spec.has_flag(chip::CHIP_F_PSD_POWER) {
                /* Verify both ASCWrap v8 mailboxes before any PSD power write, then power SGX
                 * before reading the SGX ID registers. */
                crate::shim::mbox_check_lifecycle(raw_dev, 0)?;
                crate::shim::mbox_check_lifecycle(raw_dev, 1)?;
                crate::shim::psd_set(raw_dev, c"psd-sgx", 0)?;
            }

            let mask = if spec.uat_oas_bits <= 40 {
                DmaMask::new::<40>()
            } else {
                DmaMask::new::<42>()
            };
            // SAFETY: DMA mask setup during probe before any DMA allocations.
            unsafe { pdev.dma_set_mask_and_coherent(mask) }?;

            /* Stage 2: Map MMIO (honoring IORESOURCE_MEM_NONPOSTED + asc 0x4000 clamp) */
            let sgx = IoRegion::ioremap(raw_pdev, 1, Some(c"sgx")).ok_or(ENODEV)?;
            /* The ASC window is the "asc" region, else the first one. A node without an ASC
             * window (the J714s's, the J775D's and the T8152's) has its SGX window first: the
             * GPU then has no ASC window, and only the mailbox provider runs its CPUs, as on
             * stock (regs.rs `CpuControl`, g18/boot/mod.rs:593-604). */
            let asc = IoRegion::ioremap(raw_pdev, 0, Some(c"asc"))
                .filter(|asc| asc.phys != sgx.phys)
                .unwrap_or(IoRegion::NONE);

            let sf_param = crate::module_parameters::soft_faults.value();
            let soft_faults =
                sf_param == 1 || (sf_param == 2 && spec.has_flag(chip::CHIP_F_SOFT_FAULTS_DEFAULT));
            let topo = Topology::discover(spec, sgx.base, sgx.size, soft_faults);
            #[inline(never)]
            fn resolve_m5_topology(
                dev: &kernel::device::Device,
                mut spec: &'static chip::ChipSpec,
                topo: &Topology,
            ) -> Result<(&'static chip::ChipSpec, Option<M5Policy>)> {
                if spec.has_flag(chip::CHIP_F_ID_SELECT) {
                    /* Every T6050 board binds the same node; the ID registers name the board (stock
                     * hw/t6050.rs:439). Nothing has reached the firmware yet. */
                    spec = chip::select_t6050(topo.id_version_raw, topo.id_counts_raw).ok_or_else(
                        || {
                            dev_err!(
                                dev,
                                "Aurora GPU: no T6050 board for GPU family {:#x} variant {:#x} with {} dies (id={:#010x} counts={:#010x}); M5 Pro is variant 3 and M5 Max variant 4 on one die, M5 Ultra variant 6 on two\n",
                                (topo.id_version_raw >> 24) & 0xff,
                                (topo.id_version_raw >> 16) & 0xff,
                                topo.num_dies,
                                topo.id_version_raw,
                                topo.id_counts_raw,
                            );
                            ENODEV
                        },
                    )?;
                }
                if let Some(board) = spec.m5 {
                    chip::select_m5_board(spec);
                    dev_info!(
                        dev,
                        "Aurora GPU: {} (board {}, ID variant {}, {} die(s)): {} clusters x {} cores, {} of {} cores enabled, revision {:#x}\n",
                        spec.name,
                        board.board,
                        (topo.id_version_raw >> 16) & 0xff,
                        topo.num_dies,
                        topo.num_clusters_total,
                        topo.num_cores_per_cluster,
                        topo.num_cores_total,
                        board.gpu_cores,
                        topo.gpu_revision,
                    );
                    if topo.num_clusters_total != board.clusters
                        || topo.num_clusters_total * topo.num_cores_per_cluster != board.gpu_cores
                    {
                        dev_warn!(
                            dev,
                            "Aurora GPU: ID registers give {} x {} core slots, board {} has {} x {}\n",
                            topo.num_clusters_total,
                            topo.num_cores_per_cluster,
                            board.board,
                            board.clusters,
                            board.gpu_cores / board.clusters.max(1),
                        );
                    }
                }
                let compute_policy = if spec.has_flag(crate::chip::CHIP_F_M5_COMPUTE_RESOURCES) {
                    let clusters = (topo.num_clusters_total as usize).min(topo.core_masks.len());
                    let board = spec.m5.unwrap_or(&chip::M5_J714);
                    match M5Policy::new(
                        board,
                        &topo.core_masks[..clusters],
                        topo.num_cores_per_cluster,
                    ) {
                        Ok(policy) => Some(policy),
                        Err(e) => {
                            dev_warn!(
                                dev,
                                "Aurora GPU: no compute resource policy for this topology ({:?})\n",
                                e
                            );
                            None
                        }
                    }
                } else {
                    None
                };
                Ok((spec, compute_policy))
            }
            let (spec, compute_policy) = resolve_m5_topology(dev, spec, &topo)?;
            #[inline(never)]
            fn load_opp_and_cal(
                dev: &kernel::device::Device,
                raw_dev: *mut bindings::device,
                spec: &'static chip::ChipSpec,
                topo: &Topology,
            ) -> Result<KBox<OppTable>> {
                let mut min_sram_uv = [0u32; 1];
                let sram_floor_mv = if crate::shim::of_read_u32_array(
                    raw_dev,
                    c"apple,min-sram-microvolt",
                    &mut min_sram_uv,
                ) == 0
                    && min_sram_uv[0] >= 100_000
                {
                    min_sram_uv[0] / 1000
                } else {
                    720
                };
                let mut opp = OppTable::load_for_spec_boxed(raw_dev, spec, sram_floor_mv)?;
                if let Some(board) = spec.m5 {
                    opp.load_m5_rows(raw_dev, board);
                    match opp.m5_rows.as_ref().map(|r| r.loader) {
                        Some(Ok(changed)) => dev_dbg!(
                            dev,
                            "Aurora GPU: voltages from the boot loader's ADT tables: {} states differ from board {}'s\n",
                            changed,
                            board.board,
                        ),
                        Some(Err(why)) if board.loader_required => {
                            dev_err!(
                                dev,
                                "Aurora GPU: refusing to start board {} without valid boot-loader DT operating points ({:?})\n",
                                board.board,
                                why,
                            );
                            return Err(ENODEV);
                        }
                        Some(Err(chip::LoaderOppError::NotFilled)) => dev_dbg!(
                            dev,
                            "Aurora GPU: DT operating points not filled, board {}'s tables\n",
                            board.board,
                        ),
                        Some(Err(why)) => dev_warn!(
                            dev,
                            "Aurora GPU: operating points not used ({:?}), board {}'s tables instead\n",
                            why,
                            board.board,
                        ),
                        None if board.loader_required => {
                            dev_err!(
                                dev,
                                "Aurora GPU: refusing to start board {} without boot-loader DT operating points\n",
                                board.board,
                            );
                            return Err(ENODEV);
                        }
                        None => {}
                    }
                    let mut mcc = [0u32; 1];
                    if crate::shim::of_read_u32_array_exact(
                        raw_dev,
                        c"apple,active-mcc-bit-vector",
                        &mut mcc,
                    ) == 0
                    {
                        opp.m5_mcc_mask = board.loader_mcc_mask(mcc[0]);
                        match opp.m5_mcc_mask {
                            Some(mask) => {
                                dev_info!(dev, "Aurora GPU: memory controllers {:#x}\n", mask)
                            }
                            None => dev_warn!(
                                dev,
                                "Aurora GPU: memory controllers {:#x} not used, board {}'s instead\n",
                                mcc[0],
                                board.board,
                            ),
                        }
                    }
                } else if spec.has_flag(chip::CHIP_F_T6040_CAL) {
                    opp.load_t6040_calibration(raw_dev, topo).inspect_err(|e| {
                        dev_err!(
                            dev,
                            "Aurora GPU: T604x v2 loader calibration missing or invalid ({:?})\n",
                            e
                        );
                    })?;
                    if let Some(ref cal) = opp.t6040_cal {
                        dev_info!(
                            dev,
                            "Aurora GPU: T604x v2 loader calibration loaded (clusters={}, max_power={} mW, core_mask={:#x}, cs={}, afr={})\n",
                            cal.clusters,
                            cal.max_power_mw,
                            cal.core_mask,
                            cal.cs_count,
                            cal.afr_count,
                        );
                    }
                }
                if spec.is_m5_family() && !opp.m5_has_valid_opps() {
                    dev_err!(
                        dev,
                        "Aurora GPU: M5 requires populated DT operating-points-v2 and apple,afr-opp tables (from_live_dt={}, count={}, aux={}); refusing fallback\n",
                        opp.from_live_dt,
                        opp.count,
                        opp.aux_count,
                    );
                    return Err(ENODEV);
                }
                Ok(opp)
            }
            let opp = load_opp_and_cal(dev, raw_dev, spec, &topo)?;

            /* Stage 3: UAT initialization */
            let uat = Uat::new(raw_dev, spec)?;
            dev_dbg!(
                dev,
                "Aurora GPU probe [2/5]: {} id={:#010x} counts={:#010x} clusters={} cores={} opps={}(aux={},l={}) clpc={} dt_uat={}/{}/{}/{}\n",
                spec.name,
                topo.id_version_raw,
                topo.id_counts_raw,
                topo.num_clusters_total,
                topo.num_cores_total,
                opp.count,
                opp.aux_count,
                opp.lanes,
                u32::from(clpc.is_present()),
                uat.dt_uat[0],
                uat.dt_uat[1],
                uat.dt_uat[2],
                uat.dt_uat[3],
            );
            dev_dbg!(dev, "Aurora GPU probe [3/5]: UAT initialized\n");

            /* Stage 4: RTKit firmware boot. The firmware reads the ledger's pressure for the kills it
             * holds (`fw::sksm_kill_now`). */
            dev_dbg!(dev, "Aurora GPU probe [4/5]: starting RTKit firmware\n");
            let ledger = Arc::new(topo.memory_ledger(spec), GFP_KERNEL)?;
            let fw = Firmware::boot(
                raw_dev,
                profile,
                spec,
                &topo,
                &opp,
                uat.clone(),
                ledger.clone(),
                asc,
                sgx,
            )?;
            let idle = match crate::file::IdleVms::new(fw.clone(), ledger.clone()) {
                Ok(idle) => idle,
                Err(e) => {
                    fw.shutdown();
                    return Err(e);
                }
            };
            /* Stopped GPU firmware does not start again on this boot (Classic re-probes time
             * out on the GFX power domain, G17P fails RTKit endpoint discovery), and it calls
             * back into this module: keep the module loaded until reboot. */
            if let Err(e) = crate::shim::retain_module() {
                fw.shutdown();
                return Err(e);
            }
            fw.set_clpc_ctx(Some(clpc.clone()));
            if let Some(ref c) = cooling {
                let (mhz, rows) = fw.cooling_state_mhz();
                if let Err(e) = c.bind_cdev(raw_dev, &mhz[..rows]) {
                    dev_warn!(dev, "Aurora GPU: thermal cooling device not bound: {:?}\n", e);
                }
                fw.set_cooling_ctx(c.raw());
            }
            pm.post_fw_ready();
            if !fw.is_healthy() {
                fw.set_cooling_ctx(core::ptr::null_mut());
                fw.set_clpc_ctx(None);
                fw.shutdown();
                return Err(EIO);
            }

            /* Stage 5: Register DRM device */
            let reg_ledger = ledger.clone();
            let (drm_aref, reg) = match (|| -> Result<(ARef<AuroraDrmDevice>, Pin<KBox<drm::Registration<'bound, AuroraDrmDriver>>>)> {
                let drm_unreg = drm::UnregisteredDevice::<AuroraDrmDriver>::new(pdev, Ok(()))?;
                crate::shim::huge_mnt_create(drm_unreg.as_raw());
                let drm_aref: ARef<AuroraDrmDevice> = (&*drm_unreg).into();
                let uat_reg = uat.clone();
                let fw_reg = fw.clone();
                let quota = crate::file::FileQuota::new(spec)?;
                let reg_init = pin_init!(AuroraRegData {
                    raw_dev,
                    spec,
                    topo,
                    compute_policy,
                    uat: uat_reg,
                    fw: fw_reg,
                    ledger: reg_ledger,
                    idle,
                    next_vm_id: AtomicU32::new(1),
                    next_queue_id: AtomicU32::new(1),
                    quota,
                    _marker: core::marker::PhantomData,
                });
                // SAFETY: `reg` is stored in `AuroraPlatformData<'bound>` and dropped on unbind.
                let reg = unsafe { drm::Registration::new(dev, drm_unreg, reg_init) };
                let reg = KBox::pin_init(reg, GFP_KERNEL)?;
                Ok((drm_aref, reg))
            })() {
                Ok(pair) => pair,
                Err(e) => {
                    fw.set_cooling_ctx(core::ptr::null_mut());
                    fw.set_clpc_ctx(None);
                    fw.shutdown();
                    return Err(e);
                }
            };

            fw.set_wedge_target(drm_aref.clone());
            if ledger.capacity != 0 {
                if let Err(e) = crate::shim::memory_sysfs_register(
                    raw_dev, Arc::as_ptr(&fw).cast::<c_void>().cast_mut(), memory_sysfs_show,
                ) {
                    dev_warn!(dev, "GPU memory accounting unavailable: {:?}\n", e);
                }
                if let Err(e) = crate::shim::memory_limits_sysfs_register(
                    raw_dev,
                    Arc::as_ptr(&ledger).cast::<c_void>().cast_mut(),
                    limits_sysfs_show,
                    limits_sysfs_store,
                ) {
                    dev_warn!(dev, "GPU commitment controls unavailable: {:?}\n", e);
                }
            }
            if let Err(e) = crate::shim::stats_sysfs_register(
                raw_dev,
                Arc::as_ptr(&fw).cast::<c_void>().cast_mut(),
                stats_sysfs_show,
            ) {
                dev_warn!(dev, "GPU telemetry sysfs unavailable: {:?}\n", e);
            }
            if fw.stage_a_available() {
                if let Err(e) = crate::shim::stage_a_sysfs_register(
                    raw_dev,
                    Arc::as_ptr(&fw).cast::<c_void>().cast_mut(),
                    stage_a_sysfs_show,
                    stage_a_sysfs_store,
                ) {
                    dev_warn!(dev, "Stage A controls unavailable: {:?}\n", e);
                }
            }
            if let Err(e) = crate::shim::sleep_deep_veto(raw_dev, sleep_vetoes_deep) {
                dev_warn!(dev, "deep sleep has no s2idle fallback for this GPU: {:?}\n", e);
            }
            let fw_ver = fw.fw_version();
            let mut dt_ver = [0u32; 3];
            let have_dt_ver =
                crate::shim::of_read_u32_array(raw_dev, c"apple,firmware-version", &mut dt_ver)
                    == 0;
            let dt_ver_state = if have_dt_ver { "present" } else { "absent" };
            dev_info!(
                dev,
                "Aurora GPU probe [5/5]: {} ready (tier={}, hal={}, asids={}..={}, firmware profile {}.{}.{}, DT apple,firmware-version {})\n",
                spec.name,
                spec.sched_tier,
                spec.hal_gen,
                spec.first_user_asid,
                spec.last_user_asid,
                fw_ver.0,
                fw_ver.1,
                fw_ver.2,
                dt_ver_state,
            );
            if have_dt_ver {
                dev_dbg!(
                    dev,
                    "Aurora GPU: DT apple,firmware-version = <{} {} {}>\n",
                    dt_ver[0],
                    dt_ver[1],
                    dt_ver[2],
                );
            }

            let post_suspend = PostSuspend::new(&fw)
                .inspect_err(|e| {
                    dev_warn!(
                        dev, "no suspend notifier ({:?}): a failed re-sleep can stop the GPU\n", e
                    )
                })
                .ok();
            Ok(AuroraPlatformData {
                post_suspend,
                _drm_dev: drm_aref,
                reg: Some(reg),
                fw,
                _uat: uat,
                _cooling: cooling,
                _clpc: clpc,
                _pm: pm,
            })
        })();
        res
    }
}
