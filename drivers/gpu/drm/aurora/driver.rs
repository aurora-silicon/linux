// SPDX-License-Identifier: GPL-2.0-only

//! Aurora DRM driver registration, platform probe/unbind, and Device Tree
//! match table restricted to hardware-verified AGX families (G15S, G16G,
//! G17P, and G17S).

use core::sync::atomic::{AtomicI64, AtomicU32};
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
use crate::resources::ComputePolicy;
use crate::shim::{ClpcGuard, IoRegion, PmGuard};
use crate::uat::Uat;

pub(crate) struct AuroraDrmDriver;
pub(crate) type AuroraDrmDevice<Ctx = drm::Normal> = drm::Device<AuroraDrmDriver, Ctx>;

const INFO: drm::driver::DriverInfo = drm::driver::DriverInfo {
    major: 2,
    minor: 0,
    patchlevel: 0,
    name: c"aurora",
    desc: c"Aurora GPU driver for Apple Silicon AGX",
};

#[pin_data]
pub(crate) struct AuroraRegData<'a> {
    pub(crate) raw_dev: *mut bindings::device,
    pub(crate) spec: &'static ChipSpec,
    pub(crate) topo: Topology,
    /// Compute private-memory planner; `Some` exactly where
    /// `DRM_AURORA_FEAT_COMPUTE_RESOURCES` is reported.
    pub(crate) compute_policy: Option<ComputePolicy>,
    pub(crate) uat: Arc<Uat>,
    pub(crate) fw: Arc<Firmware>,
    pub(crate) mem_bytes: AtomicI64,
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
        (AURORA_GEM_CONTROL,     drm_aurora_gem_control,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::gem_control),
        (AURORA_QUEUE_CREATE,    drm_aurora_queue_create,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::queue_create),
        (AURORA_QUEUE_DESTROY,   drm_aurora_queue_destroy,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::queue_destroy),
        (AURORA_KICK,            drm_aurora_kick,
            ioctl::AUTH | ioctl::RENDER_ALLOW, crate::file::AuroraFile::kick),
    }
}

pub(crate) struct AuroraPlatformDriver;

pub(crate) struct AuroraPlatformData<'bound> {
    _drm_dev: ARef<AuroraDrmDevice>,
    _reg: drm::Registration<'bound, AuroraDrmDriver>,
    fw: Arc<Firmware>,
    _uat: Arc<Uat>,
    _sgx: IoRegion,
    _asc: IoRegion,
    _clpc: ClpcGuard,
    _pm: PmGuard,
}

// SAFETY: driver lifetime resources are torn down strictly in `Drop` order on unbind.
unsafe impl Send for AuroraPlatformData<'_> {}
// SAFETY: platform device data is only dropped on unbind.
unsafe impl Sync for AuroraPlatformData<'_> {}

impl Drop for AuroraPlatformData<'_> {
    fn drop(&mut self) {
        self.fw.set_clpc_ctx(core::ptr::null_mut());
        self.fw.shutdown();
    }
}

kernel::of_device_table!(
    OF_TABLE,
    <AuroraPlatformDriver as platform::Driver>::IdInfo,
    [
        /* Verified on live silicon: M3 Pro (G15S), M4 (G16G), A18 Pro (G17P), M5 Pro (G17S). */
        (of::DeviceId::new(c"apple,agx-t6030"), 0x6030u32),
        (of::DeviceId::new(c"apple,agx-t8132"), 0x8132u32),
        (of::DeviceId::new(c"apple,agx-t8140"), 0x8140u32),
        (of::DeviceId::new(c"apple,agx-t6050"), 0x6050u32),
        (of::DeviceId::new(c"apple,agx-g17s"), 0x6050u32),
    ]
);

/// Refuse fallback matches from unverified boards (e.g. G17C/G17D nodes whose
/// compatible lists start with `"apple,agx-g17c"` / `"apple,agx-g17d"` and
/// fall back to `"apple,agx-g17s"` / `"apple,agx-t6050"`).
fn check_verified_primary_compat(raw_dev: *mut bindings::device) -> Result {
    #[cfg(CONFIG_OF)]
    {
        // SAFETY: `raw_dev` is the probed platform device; `of_node` is valid for its lifetime.
        let np = unsafe { (*raw_dev).of_node };
        if np.is_null() {
            return Err(ENODEV);
        }
        let mut primary: *const kernel::ffi::c_char = core::ptr::null();
        // SAFETY: `np` is non-null; reading 1 string at index 0 writes a DT-owned
        // NUL-terminated pointer into `primary` and returns 1 on success.
        let rc = unsafe {
            bindings::of_property_read_string_helper(
                np,
                c"compatible".as_char_ptr(),
                &mut primary,
                1,
                0,
            )
        };
        if rc != 1 || primary.is_null() {
            return Err(ENODEV);
        }
        // SAFETY: `primary` is a valid NUL-terminated DT string property owned by `np`.
        let compat = unsafe { CStr::from_char_ptr(primary) };
        let verified = matches!(
            compat.to_bytes(),
            b"apple,agx-t6030"
                | b"apple,agx-t8132"
                | b"apple,agx-t8140"
                | b"apple,agx-t6050"
                | b"apple,agx-g17s"
        );
        if !verified {
            return Err(ENODEV);
        }
    }
    #[cfg(not(CONFIG_OF))]
    let _ = raw_dev;
    Ok(())
}

impl platform::Driver for AuroraPlatformDriver {
    type IdInfo = u32;
    type Data<'bound> = AuroraPlatformData<'bound>;

    const OF_ID_TABLE: Option<of::IdTable<Self::IdInfo>> = Some(&OF_TABLE);

    /// No manual unbind: once probed, the GPU firmware runs until reboot (see `retain_module`).
    fn suppress_bind_attrs() -> bool {
        true
    }

    fn probe<'bound>(
        pdev: &'bound platform::Device<Core<'_>>,
        id_info: Option<&'bound Self::IdInfo>,
    ) -> impl PinInit<Self::Data<'bound>, Error> + 'bound {
        let res: Result<Self::Data<'bound>> = (|| {
            let chip_id = *id_info.ok_or(ENODEV)?;
            let spec = chip::lookup_by_id(chip_id).ok_or(ENODEV)?;
            let dev = pdev.as_ref();
            let raw_dev = dev.as_raw();
            check_verified_primary_compat(raw_dev)?;
            // SAFETY: `pdev` embeds `struct device` at `bindings::platform_device::dev`.
            let raw_pdev =
                unsafe { kernel::container_of!(raw_dev, bindings::platform_device, dev) };

            /* Acquire optional CLPC GPU demand handle before powering GPU (honors -EPROBE_DEFER) */
            let clpc = ClpcGuard::get(raw_dev)?;

            /* Stage 1: Power domains & runtime PM */
            dev_info!(
                dev,
                "Aurora GPU probe [1/5]: powering domains ({})\n",
                spec.name
            );
            let pm = PmGuard::attach(
                raw_dev,
                spec.is_classic(),
                spec.has_flag(crate::chip::CHIP_F_PMP_GPU_PREP),
            )?;

            let mask = DmaMask::new::<42>();
            // SAFETY: DMA mask setup during probe before any DMA allocations.
            unsafe { pdev.dma_set_mask_and_coherent(mask) }?;

            /* Stage 2: Map MMIO (honoring IORESOURCE_MEM_NONPOSTED + asc 0x4000 clamp) */
            let asc = IoRegion::ioremap(raw_pdev, 0, Some(c"asc")).ok_or(ENODEV)?;
            let sgx = IoRegion::ioremap(raw_pdev, 1, Some(c"sgx")).ok_or(ENODEV)?;

            let mem_pct = crate::module_parameters::mem_limit_pct.value();
            let sf_param = crate::module_parameters::soft_faults.value();
            let soft_faults = sf_param == 1 || (sf_param == 2 && spec.gpu_gen >= 16);
            let topo = Topology::discover(spec, sgx.base, sgx.size, mem_pct, soft_faults);
            let compute_policy = if spec.has_flag(crate::chip::CHIP_F_M5_COMPUTE_RESOURCES) {
                let clusters = (topo.num_clusters_total as usize).min(topo.core_masks.len());
                match ComputePolicy::new(&topo.core_masks[..clusters], topo.num_cores_per_cluster) {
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
            let opp = OppTable::load(raw_dev, spec.is_classic(), sram_floor_mv);

            /* Stage 3: UAT initialization */
            let uat = Uat::new(raw_dev, spec)?;
            dev_info!(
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
            dev_info!(dev, "Aurora GPU probe [3/5]: UAT initialized\n");

            /* Stage 4: RTKit firmware boot */
            dev_info!(dev, "Aurora GPU probe [4/5]: starting RTKit firmware\n");
            let fw = Firmware::boot(
                raw_dev,
                raw_pdev,
                spec,
                &topo,
                &opp,
                uat.clone(),
                &asc,
                &sgx,
            )?;
            /* Stopped GPU firmware does not start again on this boot (Classic re-probes time
             * out on the GFX power domain, G17P fails RTKit endpoint discovery), and it calls
             * back into this module: keep the module loaded until reboot. */
            if let Err(e) = crate::shim::retain_module() {
                fw.shutdown();
                return Err(e);
            }
            fw.set_clpc_ctx(clpc.raw());
            pm.post_fw_ready();

            /* Stage 5: Register DRM device */
            let (drm_aref, reg) = match (|| -> Result<(ARef<AuroraDrmDevice>, drm::Registration<'bound, AuroraDrmDriver>)> {
                let drm_unreg = drm::UnregisteredDevice::<AuroraDrmDriver>::new(pdev, Ok(()))?;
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
                    mem_bytes: AtomicI64::new(0),
                    next_vm_id: AtomicU32::new(1),
                    next_queue_id: AtomicU32::new(1),
                    quota,
                    _marker: core::marker::PhantomData,
                });
                // SAFETY: `reg` is stored in `AuroraPlatformData<'bound>` and dropped on unbind.
                let reg = unsafe { drm::Registration::new(dev, drm_unreg, reg_init, 0) }?;
                Ok((drm_aref, reg))
            })() {
                Ok(pair) => pair,
                Err(e) => {
                    fw.set_clpc_ctx(core::ptr::null_mut());
                    fw.shutdown();
                    return Err(e);
                }
            };

            dev_info!(
                dev,
                "Aurora GPU probe [5/5]: {} ready (tier={}, hal={}, asids={}..={})\n",
                spec.name,
                spec.sched_tier,
                spec.hal_gen,
                spec.first_user_asid,
                spec.last_user_asid,
            );

            Ok(AuroraPlatformData {
                _drm_dev: drm_aref,
                _reg: reg,
                fw,
                _uat: uat,
                _sgx: sgx,
                _asc: asc,
                _clpc: clpc,
                _pm: pm,
            })
        })();
        res
    }
}
