// SPDX-License-Identifier: GPL-2.0-only

//! Aurora DRM driver registration, platform probe/unbind, and Device Tree
//! match table (G15S, G16G, G17P, and the T6050's G17S and G17C).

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
use crate::resources::M5Policy;
use crate::shim::{ClpcGuard, IoRegion, PmGuard};
use crate::uat::Uat;

pub(crate) struct AuroraDrmDriver;
pub(crate) type AuroraDrmDevice<Ctx = drm::Normal> = drm::Device<AuroraDrmDriver, Ctx>;

const INFO: drm::driver::DriverInfo = drm::driver::DriverInfo {
    major: 3,
    minor: 1,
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
        (of::DeviceId::new(c"apple,agx-t6030"), 0x6030u32),
        (of::DeviceId::new(c"apple,agx-t8132"), 0x8132u32),
        (of::DeviceId::new(c"apple,agx-t8140"), 0x8140u32),
        /* The M5 (T8142): the J813, J815 and J704 (stock driver.rs:213-216, hw/t8142.rs). */
        (of::DeviceId::new(c"apple,agx-t8142"), 0x8142u32),
        /* The M6 (T8152): the J873 (stock g18/probe.rs:33-37, hw/t8152.rs). */
        (of::DeviceId::new(c"apple,agx-t8152"), 0x8152u32),
        /* Every T6050 GPU node lists one of these (an M5 Max's starts with
         * "apple,agx-g17c"); the ID registers select the board (stock driver.rs:218-224). */
        (of::DeviceId::new(c"apple,agx-t6050"), 0x6050u32),
        (of::DeviceId::new(c"apple,agx-g17s"), 0x6050u32),
    ]
);

/// A PMGR2 PSD service's state (power state in bits 2:0), request and acknowledge words (stock
/// `T8152_PSD_*`, g18/regs.rs:285-293).
const PSD_STATE: usize = 0x80;
const PSD_REQUEST: usize = 0x90;
const PSD_ACK: usize = 0xbc;
/// The state a cold service idles in.
const PSD_IDLE: u32 = 6;

/// The T8152 GPU's PSD services in their native power-on order, sgx (3), gfx1-asc (82) and
/// gfx-asc (81), each with the active state it is brought to (stock `ensure_psd_powered` and
/// `T8152PsdService`, g18/boot/mod.rs:1990-2040, g18/regs.rs:297-339).
const PSD_POWER_ON: [(&CStr, u32, u32); 3] = [
    (c"psd-sgx", 3, 0),
    (c"psd-gfx1-asc", 82, 2),
    (c"psd-gfx-asc", 81, 2),
];

/// Power on the GPU's PSD services still in cold idle, in native order, as stock does at probe:
/// services already active are left alone, and one in neither state refuses the GPU before any
/// write. Each request is complete when its ACK is set; STATE is read only then, since reading it
/// clears ACK, and must be the requested state (stock `wait_psd_state`, g18/boot/mod.rs:1876-1900).
fn power_on_psd(pdev: *mut bindings::platform_device, dev: &kernel::device::Device) -> Result {
    let mut blocks = KVec::with_capacity(PSD_POWER_ON.len(), GFP_KERNEL)?;
    for (name, _, _) in PSD_POWER_ON {
        let block = IoRegion::ioremap(pdev, -1, Some(name)).ok_or(ENODEV)?;
        if block.size < (PSD_ACK + 4) as u64 {
            return Err(EINVAL);
        }
        blocks.push(block, GFP_KERNEL)?;
    }
    let mut states = [0u32; 3];
    for ((block, (_, service, active)), state) in
        blocks.iter().zip(PSD_POWER_ON).zip(states.iter_mut())
    {
        let ack = block.read32(PSD_ACK);
        *state = block.read32(PSD_STATE) & 0x7;
        if *state != active && *state != PSD_IDLE {
            dev_err!(
                dev,
                "Aurora GPU: PSD service {} is neither active nor idle (state {}, ack {:#x})\n",
                service,
                *state,
                ack
            );
            return Err(EBUSY);
        }
    }
    for ((block, (_, service, active)), state) in blocks.iter().zip(PSD_POWER_ON).zip(states) {
        if state == active {
            continue;
        }
        block.write32(PSD_REQUEST, active);
        let mut acked = None;
        for _ in 0..1000 {
            if block.read32(PSD_ACK) & 1 != 0 {
                acked = Some(block.read32(PSD_STATE) & 0x7);
                break;
            }
            kernel::time::delay::fsleep(kernel::time::Delta::from_millis(1));
        }
        match acked {
            Some(reached) if reached == active => {
                dev_info!(dev, "Aurora GPU: PSD service {} powered on\n", service);
            }
            Some(reached) => {
                dev_err!(
                    dev,
                    "Aurora GPU: PSD service {} acknowledged state {}, not {}\n",
                    service,
                    reached,
                    active
                );
                return Err(EIO);
            }
            None => {
                dev_err!(
                    dev,
                    "Aurora GPU: PSD service {} did not acknowledge\n",
                    service
                );
                return Err(ETIMEDOUT);
            }
        }
    }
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
            let mut spec = chip::lookup_by_id(chip_id).ok_or(ENODEV)?;
            if chip_id == 0x8142 {
                spec = chip::select_t8142().ok_or(ENODEV)?;
            }
            let dev = pdev.as_ref();
            /* The T8152's firmware is known only by aura's receipt, which names the build: without
             * a known one, refuse before any MMIO, as stock does (g18/probe.rs:316-342). */
            if chip_id == 0x8152 && crate::abi::g18g_receipt().is_none() {
                dev_err!(
                    dev,
                    "Aurora GPU: no known G18G firmware receipt in /chosen aurora,g18g-gpu-firmware-profile\n"
                );
                return Err(ENODEV);
            }
            /* The common interface has a 26A428 build (macOS 27.0) and a 26B123 one (27.2), and no
             * later one: stock identifies the J813's firmware as one of those two and refuses any
             * other (hw/t8142.rs:89-101, 138-196). */
            if spec.m5.is_some_and(|board| board.common26)
                && crate::abi::select_profile(spec, dev.as_raw()).abi_id
                    == crate::abi::FwAbiId::V27_3
            {
                dev_err!(
                    dev,
                    "Aurora GPU: no {} InitData for a GPU firmware past macOS 27.2\n",
                    spec.name
                );
                return Err(ENODEV);
            }
            let raw_dev = dev.as_raw();
            // SAFETY: `pdev` embeds `struct device` at `bindings::platform_device::dev`.
            let raw_pdev =
                unsafe { kernel::container_of!(raw_dev, bindings::platform_device, dev) };

            /* Acquire optional CLPC GPU demand handle before powering GPU (honors -EPROBE_DEFER) */
            let clpc = ClpcGuard::get(raw_dev)?;

            /* Stage 1: Power domains & runtime PM */
            let family = if chip_id == 0x6050 {
                "Apple T6050, board from the ID registers"
            } else {
                spec.name
            };
            dev_info!(
                dev,
                "Aurora GPU probe [1/5]: powering domains ({})\n",
                family
            );
            let pm = PmGuard::attach(
                raw_dev,
                spec.is_classic(),
                spec.has_flag(crate::chip::CHIP_F_PMP_GPU_PREP),
            )?;

            /* The common interface's GPU (the J813's) runs its firmware with the GFX domain held at
             * its top state and PMGR automatic power management off, so nothing gates the domain
             * under the firmware (stock `asahi_j813_hold_power`, `asahi_j813_power_on_gfx`,
             * g17/pmpdash.c:63-130, g17/mod.rs:2296-2315). The runtime-PM hold above powers the
             * domain through genpd; turn automatic PM off. A domain PMGR leaves to its firmware
             * or to the hardware keeps its own. */
            if spec.m5.is_some_and(|board| board.common26) {
                match crate::shim::set_auto_pm(raw_dev, false) {
                    Ok(()) => {}
                    Err(e) if e == EPERM => {
                        dev_info!(dev, "Aurora GPU: the GFX domain manages its own power\n");
                    }
                    Err(e) => {
                        dev_err!(dev, "Aurora GPU: GFX domain not held on: {:?}\n", e);
                        return Err(e);
                    }
                }
            }

            let mask = DmaMask::new::<42>();
            // SAFETY: DMA mask setup during probe before any DMA allocations.
            unsafe { pdev.dma_set_mask_and_coherent(mask) }?;

            /* A GPU on PSD services cold-boots with them idle, where an SGX read can raise an
             * SError: power them on before the ID registers are read. */
            if spec.has_flag(crate::chip::CHIP_F_PSD_POWER) {
                power_on_psd(raw_pdev, dev)?;
            }

            /* Stage 2: Map MMIO (honoring IORESOURCE_MEM_NONPOSTED + asc 0x4000 clamp) */
            let sgx = IoRegion::ioremap(raw_pdev, 1, Some(c"sgx")).ok_or(ENODEV)?;
            /* The ASC window is the "asc" region, else the first one. A node without an ASC
             * window (the J714s's, the J775D's and the T8152's) has its SGX window first: the
             * GPU then has no ASC window, and only the mailbox provider runs its CPUs, as on
             * stock (regs.rs `CpuControl`, g18/boot/mod.rs:593-604). */
            let asc = IoRegion::ioremap(raw_pdev, 0, Some(c"asc"))
                .filter(|asc| asc.phys != sgx.phys)
                .unwrap_or(IoRegion::NONE);

            let mem_pct = crate::module_parameters::mem_limit_pct.value();
            let sf_param = crate::module_parameters::soft_faults.value();
            let soft_faults = sf_param == 1 || (sf_param == 2 && spec.gpu_gen >= 16);
            let topo = Topology::discover(spec, sgx.base, sgx.size, mem_pct, soft_faults);
            if chip_id == 0x6050 {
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
            /* The queue code's pool geometry and operand layout follow the probed board (stock
             * `pool::select_render_pool`, g17/mod.rs:2330). */
            chip::select_m5_board(spec);
            if let Some(board) = spec.m5 {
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
            let mut opp = OppTable::load(raw_dev, spec.is_classic(), sram_floor_mv);
            if let Some(board) = spec.m5 {
                opp.load_m5_rows(raw_dev, board);
                match opp.m5_rows.map(|r| r.loader) {
                    Some(Ok(changed)) => dev_info!(
                        dev,
                        "Aurora GPU: voltages from the boot loader's ADT tables: {} states differ from board {}'s\n",
                        changed,
                        board.board,
                    ),
                    Some(Err(chip::LoaderOppError::NotFilled)) => dev_info!(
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
                    None => {}
                }
            }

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
            if !fw.is_healthy() {
                fw.set_clpc_ctx(core::ptr::null_mut());
                fw.shutdown();
                return Err(EIO);
            }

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

            fw.set_wedge_target(drm_aref.clone());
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
                dev_info!(
                    dev,
                    "Aurora GPU: DT apple,firmware-version = <{} {} {}>\n",
                    dt_ver[0],
                    dt_ver[1],
                    dt_ver[2],
                );
            }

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
