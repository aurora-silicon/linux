// SPDX-License-Identifier: GPL-2.0-only

//! Chip specifications for the GPUs the driver probes (M3, M3 Pro, M3 Max, M4, A18 Pro, M5,
//! M5 Pro, M5 Max, M5 Ultra), live SGX MMIO topology discovery, DT OPP loading, and lockless GPU
//! clock.

use crate::regs;
use crate::shim;
use crate::t6040_v26b123 as v;
use core::sync::atomic::{AtomicUsize, Ordering};
use kernel::alloc::flags::GFP_KERNEL;
use kernel::alloc::KBox;
use kernel::bindings;
use kernel::error::code::{EINVAL, ENODEV};
use kernel::init::InPlaceInit;
use kernel::prelude::{init, CStr};
use kernel::uapi;

pub(crate) const PAGE_SHIFT: u32 = 14;
pub(crate) const PAGE_SIZE: usize = 1 << PAGE_SHIFT;
pub(crate) const PAGE_MASK: u64 = !((PAGE_SIZE as u64) - 1);

pub(crate) const MAX_ASIDS: usize = 64;
pub(crate) const MAX_QIDS: u32 = 128;
pub(crate) const MAX_CLUSTERS: usize = 64;
pub(crate) const MAX_DIES: u32 = 4;
/// Every queue holds one compute QID (a Classic compute pipe or an SKSM compute graph slot)
/// for its lifetime: the device's queue pool is the smaller of those pools.
pub(crate) const MAX_QUEUE_POOL: u32 =
    if crate::fw::CLASSIC_COMP_MAX_PIPES < crate::fw::SKSM_COMP_GRAPH_SLOTS {
        crate::fw::CLASSIC_COMP_MAX_PIPES
    } else {
        crate::fw::SKSM_COMP_GRAPH_SLOTS
    } as u32;
/// Tier 3 (G13/G14 firmware 27.2) multiplexes all open queues over shared firmware rings
/// rather than holding a per-queue hardware compute QID, so it is bounded by host ring memory
/// rather than `MAX_QUEUE_POOL`.
pub(crate) const TIER3_QUEUE_LIMIT: u32 = 256;
pub(crate) const MAX_IN_FLIGHT: u32 = 64;
pub(crate) const MIN_RING_BYTES: u32 = 16384;
pub(crate) const MAX_RING_BYTES: u32 = 4 * 1024 * 1024;
pub(crate) const DEFAULT_RING_BYTES: u32 = 65536;
pub(crate) const MAX_OPPS: usize = 32;
/// Classic: compute pipes one VM may have compute in flight on at once at most, stock's
/// `MAX_VM_COMPUTE_PIPES` (g16/hw.rs); a chip may allow fewer (`ChipSpec::vm_compute_pipes`).
pub(crate) const CLASSIC_VM_COMPUTE_PIPES: usize = 2;

const VM_START_DEFAULT: u64 = 0x0000_0000_0000_4000;
const VM_END_42BIT: u64 = 0x0000_02ff_fff8_0000;
const VM_END_39BIT: u64 = 0x0000_006f_ffff_8000;
const VM_KERNEL_MIN_DEFAULT: u64 = 0x0000_0002_0000_0000;
const TTB1_BASE_42BIT: u64 = 0xffff_fc00_0000_0000;
const TTB1_BASE_39BIT: u64 = 0xffff_ff80_0000_0000;
const HOST_VA_42BIT: u64 = 0xffff_fc20_0000_0000;
const HOST_VA_39BIT: u64 = 0xffff_ffa0_0000_0000;
const SPARSE_RO_OFFSET_G17: u64 = 0x0000_0040_0000_0000;

/* Chip behavior flags (architectural capabilities & firmware protocols) */
pub(crate) const CHIP_F_DUAL_ASC: u32 = 1 << 0;
pub(crate) const CHIP_F_RAY_TRAVERSAL: u32 = 1 << 1;
pub(crate) const CHIP_F_CLEAN_TABLES: u32 = 1 << 2;
pub(crate) const CHIP_F_FABRIC_BRIDGE: u32 = 1 << 3;
pub(crate) const CHIP_F_M5_FW_PREP: u32 = 1 << 4;
pub(crate) const CHIP_F_AXI2AF: u32 = 1 << 5;
pub(crate) const CHIP_F_PMP_GPU_PREP: u32 = 1 << 6;
pub(crate) const CHIP_F_SKSM_AWAIT_ACK: u32 = 1 << 7;
/// M5 compute packets plan their private-memory pool and resource words from the listed
/// dispatch storage (`DRM_AURORA_FEAT_COMPUTE_RESOURCES`). Set where the compute pool's
/// block size and address inventory (`SKSM_M5_RENDER_BLOCK_BYTES`,
/// `SKSM_M5_RENDER_DIR_ENTRIES`) are this part's (stock J714 `render_pool`).
pub(crate) const CHIP_F_M5_COMPUTE_RESOURCES: u32 = 1 << 8;
/// The Classic boot power policy lets the firmware power the GPU off while idle: GLOBALS `0x30`
/// and `DEVCTL_IDLE_POWER_OFF` allow it, the idle-off delays are set, and PMGR automatic PM is
/// turned on once the firmware is ready (stock g16/hw.rs `FwLayout::idle_power_off`). How the
/// host then reads GPU registers safely is [`ChipSpec::powered_access`].
pub(crate) const CHIP_F_IDLE_POWER_OFF: u32 = 1 << 9;
/// Invalidate UAT ranges one page at a time (`tlbi vae1os`, stock `UatQuirks::page_tlbi`).
pub(crate) const CHIP_F_PAGE_TLBI: u32 = 1 << 10;
/// Store GPU-only client/lower-table leaves as AP 0 with PXN=read / UXN=write (stock
/// `UatQuirks::native_gpu_permissions`).
pub(crate) const CHIP_F_NATIVE_GPU_PERMS: u32 = 1 << 11;
/// Single-ASC SKSM 26B123 merged-root protocol with V25F84 compute and V25G83 render.
pub(crate) const CHIP_F_SKSM_V26B123: u32 = 1 << 12;
/// Multiple boards share `chip_id` and are refined from SGX ID registers (`select_t6050`).
pub(crate) const CHIP_F_ID_SELECT: u32 = 1 << 13;
/// Firmware reports separate tiling-stage GPU time ticks (`fdinfo` `tiling` engine).
pub(crate) const CHIP_F_TA_TICKS: u32 = 1 << 14;
/// Renders accept compressed multisample depth/stencil (`DRM_AURORA_FEAT_MSAA_ZLS_COMPRESSION`).
pub(crate) const CHIP_F_MSAA_ZLS_COMP: u32 = 1 << 15;
/// Renders accept 8x MSAA (`samples == 8`).
pub(crate) const CHIP_F_SAMPLES8: u32 = 1 << 16;
/// Renders accept attachment lists (`DRM_AURORA_FEAT_RENDER_ATTACHMENTS`).
pub(crate) const CHIP_F_RENDER_ATTACHMENTS: u32 = 1 << 17;
/// Compute packets accept MCache attachment lists (`DRM_AURORA_FEAT_COMPUTE_ATTACHMENTS`).
pub(crate) const CHIP_F_COMPUTE_MCACHE: u32 = 1 << 18;
/// Classic pre-G16 vertex-clustering disable render flag (`NO_VERTEX_CLUSTERING`).
pub(crate) const CHIP_F_NO_VERTEX_CLUSTERING: u32 = 1 << 19;
/// Merged kernel/lower UAT roots: preserve bootloader L1 entries past index 3.
pub(crate) const CHIP_F_UAT_MERGED_ROOTS: u32 = 1 << 20;
/// PPL handoff v3 magic default (AGX gen 15+).
pub(crate) const CHIP_F_PPL_MAGIC_V3: u32 = 1 << 21;
/// ASID reuse generation is carried in context tokens and wraps 255 -> 1 (never 0).
pub(crate) const CHIP_F_NONZERO_ASID_GEN: u32 = 1 << 22;
/// Classic G16 per-binding UAT root incarnation bump on VM rebind.
pub(crate) const CHIP_F_INC_PER_BINDING: u32 = 1 << 23;
/// Classic power-domain / PMP runtime PM attachment policy.
pub(crate) const CHIP_F_CLASSIC_PM: u32 = 1 << 24;
/// Enable GPU soft faults by default (`soft_faults=2`).
pub(crate) const CHIP_F_SOFT_FAULTS_DEFAULT: u32 = 1 << 25;
/// Prefer preserved bootloader ADT `/arm-io/sgx` OPP table.
pub(crate) const CHIP_F_ADT_OPPS: u32 = 1 << 26;
/// Load T6040 v2 bootloader calibration table.
pub(crate) const CHIP_F_T6040_CAL: u32 = 1 << 27;
/// Allow depth-only ZLS control bit 0 (`DRM_AURORA_FEAT_ZLS_DEPTH_ONLY`).
pub(crate) const CHIP_F_ZLS_DEPTH_ONLY: u32 = 1 << 28;
/// Renders participate in cross-queue firmware waits (`T6041` and M5).
pub(crate) const CHIP_F_RENDER_CROSS_WAITS: u32 = 1 << 29;
/// Power GPU blocks via PMGR2 PSD MMIO services (`psd-sgx`, `psd-gfx1-asc`, `psd-gfx-asc`).
pub(crate) const CHIP_F_PSD_POWER: u32 = 1 << 30;
/// Enable Classic multi-cluster vertex clustering (mode 1: 32x32 1x utiles) by default when
/// `classic_vertex_clustering` is `-1` (per-GPU default; G15S 2-cluster only).
pub(crate) const CHIP_F_DEFAULT_VERTEX_CLUSTERING: u32 = 1 << 31;

/// Where the G16G Classic 27.2 firmware records on the PPL handoff page whether the GPU is
/// powered, under the handoff lock (stock g16/hw.rs:1155-1159).
pub(crate) const CLASSIC_HANDOFF_POWERED: usize = 0x648;

/// How the host keeps the GPU powered across an access to a register that takes an SError
/// while the GPU is powered off.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum PoweredAccess {
    /// The firmware keeps the GPU powered while it runs: access directly.
    Direct,
    /// The firmware changes GPU power only under the PPL handoff lock and records it in the
    /// handoff byte at this offset: access under the lock while the byte is non-zero.
    HandoffByte(usize),
    /// The firmware gates the GPU through PMGR automatic PM and publishes no handoff byte:
    /// access only while the always-on pstate word is non-zero, with automatic PM held off
    /// across a second look at it and the access (stock g16/boot.rs `while_powered`).
    AutoPmHold,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum UatMode {
    PplHandoff,
    PublishedRoots,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum CmdAbi {
    Classic,
    SksmHal200,
    SksmHal300,
    SksmHal400,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum ClassicWireAbi {
    None,
    G15,
    G16,
    Tier3,
}

/// SGX SRAM slice saved before stopping firmware and partially restored on wake.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct SleepSram {
    pub(crate) offset: usize,
    pub(crate) save_len: usize,
    pub(crate) restore_len: usize,
}

impl SleepSram {
    /// True when the offset and lengths are 8-byte aligned and fit inside `sgx_size`.
    pub(crate) const fn is_valid(&self, sgx_size: u64) -> bool {
        if self.save_len == 0 || self.restore_len == 0 || self.restore_len > self.save_len {
            return false;
        }
        if ((self.offset | self.save_len | self.restore_len) & 7) != 0 {
            return false;
        }
        match (self.offset as u64).checked_add(self.save_len as u64) {
            Some(end) => end <= sgx_size,
            None => false,
        }
    }
}

/// Phase in which deep-sleep firmware stop runs.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum SleepStop {
    /// Stop firmware atomically at sleep commit (G16G / G17P).
    Commit,
    /// Stop firmware during `.prepare()` before display sleep (G15S / T6030).
    Prepare,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum HostBlockMode {
    None,
    Standard13,
    MultiCluster3,
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct MmioWin {
    pub(crate) slot: u8,
    pub(crate) instances: u8,
    pub(crate) rw: bool,
    pub(crate) sgx_rel: bool,
    pub(crate) phys_or_off: u64,
    pub(crate) elem_size: u32,
    pub(crate) stride: u32,
    pub(crate) tag: u32,
    /// Each instance's address (SGX offset where `sgx_rel`), where the instances are not
    /// `stride` apart: on two dies, or unevenly placed (stock `M5RegisterWindowSpec::instances`,
    /// g17/fw/m5/initdata.rs:3747). Empty for `instances` at `stride`.
    pub(crate) insts: &'static [u64],
}

impl MmioWin {
    /// Instances of the window.
    pub(crate) const fn count(&self) -> usize {
        if self.insts.is_empty() {
            self.instances as usize
        } else {
            self.insts.len()
        }
    }

    /// Address (SGX offset where `sgx_rel`) of instance `i`.
    pub(crate) const fn instance(&self, i: usize) -> u64 {
        if self.insts.is_empty() {
            self.phys_or_off + i as u64 * self.stride as u64
        } else {
            self.insts[i]
        }
    }
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct MmioProfile {
    pub(crate) windows: &'static [MmioWin],
    pub(crate) max_slots: u8,
    pub(crate) force_rw_pte: bool,
    pub(crate) empty_rw_mask: u64,
}

pub(crate) const MAX_CLASSIC_CLUSTERS: usize = 8;

/// Boot-loader handoff contract for Classic 27.2 parts whose DT compatible
/// can also appear under older macOS stub firmware (e.g. 14.x / 26.6.2).
#[derive(Copy, Clone, Debug)]
pub(crate) struct ClassicHandoff {
    pub(crate) property: &'static CStr,
    pub(crate) version: u32,
    pub(crate) compat: Option<[u32; 2]>,
    pub(crate) seg_flags: [u32; 3],
}

/// Data-driven Classic 27.2 (`26B123`) InitData and command-stream layout parameters.
/// Every per-part difference (root version word, cluster voltage lanes, CS/AFR tables,
/// GLOBALS/POWER_PERFORMANCE sensor-table growth, and compute/FS scaling words) lives here.
#[derive(Copy, Clone, Debug)]
pub(crate) struct ClassicLayout {
    pub(crate) root_version: u64,
    pub(crate) handoff: Option<ClassicHandoff>,
    /// Native display supplier, if described by this family of device trees.
    pub(crate) display_compatible: Option<&'static CStr>,
    /// Where on the PPL handoff page a firmware that powers the GPU off while idle records
    /// whether it is powered; `None` where it publishes no such byte (stock g16/hw.rs
    /// `FwLayout::powered`).
    pub(crate) handoff_powered: Option<usize>,
    /// Whether Classic TX channels use the 8-byte inline ring-header layout (`TxLayout::RingHeader`:
    /// completion at +0x08, 8-byte submit ring header, `RTKIT_DB_DEVCTL_27_2`/`RTKIT_DB_G15S_RECV`).
    /// Single-cluster Classic GPUs (`T8122` G15G and `T8132` G16G) use `TxLayout::StateBlock`.
    pub(crate) tx_ring_header: bool,
    /// Physical core slots written at MAIN `c27_main_off(0x0fc0)`; `None` writes `opp.count`.
    pub(crate) main_core_slots: Option<u32>,
    /// Voltage lanes the firmware reads per MAIN performance row (1..=8).
    pub(crate) voltage_lanes: u8,
    /// Number of dies carried by each CS/AFR auxiliary clock table (1 or 2).
    pub(crate) aux_dies: u8,
    /// Unremapped MAIN offsets of the CS and AFR auxiliary clock-domain tables (`0x148` B each).
    pub(crate) aux_tables: Option<[usize; 2]>,
    /// Unremapped MAIN offset of the power-up topology (`u32 enabled_cores`, `u64 mcc_mask`).
    pub(crate) power_up_topology: Option<usize>,
    /// Additional shift applied to GLOBALS tail (`off >= 0xe28`) and `globals_policy` (`0xe31`).
    pub(crate) globals_tail_shift: usize,
    /// Additional shift applied to POWER_PERFORMANCE sensor-mask window (`0x2270..0x2310`).
    pub(crate) power_sensor_mask_shift: usize,
    /// Additional shift applied to POWER_PERFORMANCE controllers (`off >= 0x2868`) and sampling.
    pub(crate) power_ctrl_shift: usize,
    /// Additional shift applied to POWER_PERFORMANCE temperature pointer (`0x3b50`).
    pub(crate) power_temp_shift: usize,
    /// Page-aligned allocation size for POWER_PERFORMANCE (`hwdata_b`).
    pub(crate) power_alloc_bytes: usize,
    /// Skip the `0x279e` ceiling slot that lies inside G15C's wider sensor tables.
    pub(crate) power_skip_tail_ceiling: bool,
    /// Require machine ADT power-sampling parameters (`gpu-pwr-sample-period-aic-clks` and
    /// `cpu-avg-limiter-input-tc`) instead of fallback constants before firmware start.
    pub(crate) require_power_sampling: bool,
    /// Advertised mesh workgroups bound (`0` when unmeasured so spilling mesh shaders are refused).
    pub(crate) max_mesh_workgroups: u32,
    /// Whether render-stage ray-query scratch (SCS) is supported on this Classic family.
    pub(crate) supports_render_scs: bool,
    /// Base compute UMA pool seeds (`8192` = 32 MiB on 1/2 clusters, `32768` = 128 MiB on G15C).
    pub(crate) compute_seeds: u32,
    /// Base render UMA pool seeds (`8192` = 32 MiB on 1/2 clusters, `32768` = 128 MiB on G15C/D).
    pub(crate) render_seeds: u32,
    /// Preemption buffer saved-state tail offset (`0xd80 + 0x700 * clusters`).
    pub(crate) compute_preempt_tail: u64,
    /// Compute preemption buffer size (`0x4000` for <=4 clusters, `0x8000` for 8 clusters).
    pub(crate) compute_preempt_bytes: usize,
    /// Four sub-offsets inside the compute context store buffer.
    pub(crate) compute_ctx_offs: [u64; 4],
    /// Compute context store size (`0x40000` <=2 clusters, `0x80000` 4, `0x100000` 8).
    pub(crate) compute_ctx_bytes: usize,
    /// Pool threshold words at compute work `+0x873` and `+0x87b`.
    pub(crate) compute_pool_words: [u64; 2],
    /// Packed compute UMA page-table cache (PTC) policy word (`0x0a599`).
    pub(crate) compute_uma_ptc: u64,
    /// Packed compute DUPM resource-control word (`0x0d411`).
    pub(crate) compute_dupm: u64,
    /// Packed fragment UMA page-table cache (PTC) policy word (`0x0a5a9`).
    pub(crate) fs_uma_ptc: u64,
}

const G16_HANDOFF: ClassicHandoff = ClassicHandoff {
    property: c"apple,g16-handoff-version",
    version: 2,
    compat: Some([27, 2]),
    seg_flags: [0x1, 0x10, 0x0],
};

pub(crate) static CLASSIC_LAYOUT_G16G: ClassicLayout = ClassicLayout {
    root_version: crate::abi::ROOT_VER_CLASSIC_G16G_27_2,
    // Aura's M4 loader publishes the segment layout without apple,firmware-compat.
    handoff: Some(ClassicHandoff {
        compat: None,
        ..G16_HANDOFF
    }),
    display_compatible: Some(c"apple,t8132-display-subsystem"),
    handoff_powered: Some(CLASSIC_HANDOFF_POWERED),
    tx_ring_header: false,
    main_core_slots: None,
    voltage_lanes: 1,
    aux_dies: 1,
    aux_tables: None,
    power_up_topology: None,
    globals_tail_shift: 0,
    power_sensor_mask_shift: 0,
    power_ctrl_shift: 0,
    power_temp_shift: 0,
    power_alloc_bytes: 0x8000,
    power_skip_tail_ceiling: false,
    require_power_sampling: false,
    max_mesh_workgroups: 1024,
    supports_render_scs: true,
    compute_seeds: 8192,
    render_seeds: 8192,
    compute_preempt_tail: 0x1480,
    compute_preempt_bytes: 0x4000,
    compute_ctx_offs: [0, 0xf400, 0x1e800, 0x1f000],
    compute_ctx_bytes: 0x40000,
    compute_pool_words: [0x1588000, 0xef8000],
    compute_uma_ptc: 0x132_0040_0020,
    compute_dupm: 0x2_0000_0001,
    fs_uma_ptc: 0x60_0040_0020,
};

/// G15G (T8122 / M3, single cluster) 27.2 (`26B123`) Classic layout: G15 wire ABI
/// (`V26B123G15S`) with single-cluster `StateBlock` TX transport (`tx_ring_header = false`),
/// `apple,m3-handoff-version` v2 handoff validation (`g16/hw.rs::t8122`), single-cluster MAIN
/// core-slots (`None`), and J613-measured mesh workgroup bound (128). The firmware gates the GPU
/// through PMGR automatic PM while idle, but its 16 KiB handoff page holds no powered byte: it
/// reads the same with the GPU on and off (linux#4065).
pub(crate) static CLASSIC_LAYOUT_G15G: ClassicLayout = ClassicLayout {
    root_version: crate::abi::ROOT_VER_CLASSIC_G15_27_2,
    handoff: Some(ClassicHandoff {
        property: c"apple,m3-handoff-version",
        ..G16_HANDOFF
    }),
    display_compatible: Some(c"apple,t8122-display-subsystem"),
    handoff_powered: None,
    tx_ring_header: false,
    main_core_slots: None,
    voltage_lanes: 1,
    aux_dies: 1,
    aux_tables: None,
    power_up_topology: None,
    globals_tail_shift: 0,
    power_sensor_mask_shift: 0,
    power_ctrl_shift: 0,
    power_temp_shift: 0,
    power_alloc_bytes: 0x8000,
    power_skip_tail_ceiling: false,
    require_power_sampling: false,
    max_mesh_workgroups: 128,
    supports_render_scs: true,
    compute_seeds: 8192,
    render_seeds: 8192,
    compute_preempt_tail: 0x1b80,
    compute_preempt_bytes: 0x4000,
    compute_ctx_offs: [0, 0x1e400, 0x3c800, 0x3d800],
    compute_ctx_bytes: 0x40000,
    compute_pool_words: [0x31cc000, 0x2308000],
    compute_uma_ptc: 0x132_0040_0020,
    compute_dupm: 0x2_0000_0001,
    fs_uma_ptc: 0x9f_0040_0020,
};

pub(crate) static CLASSIC_LAYOUT_G15S: ClassicLayout = ClassicLayout {
    root_version: crate::abi::ROOT_VER_CLASSIC_G15_27_2,
    handoff: Some(G16_HANDOFF),
    display_compatible: Some(c"apple,t6030-display-subsystem"),
    handoff_powered: None,
    tx_ring_header: true,
    main_core_slots: Some(20),
    voltage_lanes: 1,
    aux_dies: 1,
    aux_tables: None,
    power_up_topology: None,
    globals_tail_shift: 0,
    power_sensor_mask_shift: 0,
    power_ctrl_shift: 0,
    power_temp_shift: 0,
    power_alloc_bytes: 0x8000,
    power_skip_tail_ceiling: false,
    require_power_sampling: false,
    max_mesh_workgroups: 1024,
    supports_render_scs: true,
    compute_seeds: 8192,
    render_seeds: 8192,
    compute_preempt_tail: 0x1b80,
    compute_preempt_bytes: 0x4000,
    compute_ctx_offs: [0, 0x1e400, 0x3c800, 0x3d800],
    compute_ctx_bytes: 0x40000,
    compute_pool_words: [0x31cc000, 0x2308000],
    compute_uma_ptc: 0x132_0040_0020,
    compute_dupm: 0x2_0000_0001,
    fs_uma_ptc: 0x9f_0040_0020,
};

/// G15C (T6031 / T6034 / M3 Max, 40 physical core slots) 27.2 (`26B123`) Classic layout:
/// four clusters' voltage lanes, CS/AFR auxiliary clock tables, power-up topology (`0xf88`),
/// +0x408 sensor-table growth in GLOBALS and POWER_PERFORMANCE (+0x1018 temperature pointer,
/// +0x3020 total power object size), and four-cluster compute/FS scaling words.
pub(crate) static CLASSIC_LAYOUT_G15C: ClassicLayout = ClassicLayout {
    root_version: crate::abi::ROOT_VER_CLASSIC_G15C_27_2,
    handoff: Some(G16_HANDOFF),
    display_compatible: Some(c"apple,t6031-display-subsystem"),
    handoff_powered: None,
    tx_ring_header: true,
    main_core_slots: Some(40),
    voltage_lanes: 4,
    aux_dies: 1,
    aux_tables: Some([0x1a48, 0x1b90]),
    power_up_topology: Some(0x0f88),
    globals_tail_shift: 0x408,
    power_sensor_mask_shift: 0x8,
    power_ctrl_shift: 0x408,
    power_temp_shift: 0x1018,
    power_alloc_bytes: 0xc000,
    power_skip_tail_ceiling: true,
    require_power_sampling: true,
    max_mesh_workgroups: 0,
    supports_render_scs: false,
    compute_seeds: 32768,
    render_seeds: 32768,
    compute_preempt_tail: 0x2980,
    compute_preempt_bytes: 0x4000,
    compute_ctx_offs: [0, 0x3c400, 0x78800, 0x7a800],
    compute_ctx_bytes: 0x80000,
    compute_pool_words: [0x31cc000, 0x2308000],
    compute_uma_ptc: 0x60_0040_0020,
    compute_dupm: 0x3c0_0000_0140,
    fs_uma_ptc: 0x60_0040_0020,
};

/// G15D (T6032 / M3 Ultra, two dies, 8 clusters, 80 physical core slots) 27.2 (`26B123`)
/// Classic layout: inherits the G15C handoff contract, root version and object offsets.
/// Eight cluster voltage lanes, two-die CS/AFR tables, 8-cluster preemption tail
/// (0xd80 + 8 * 0x700 = 0x4580, 32 KiB buffer) and 1 MiB compute context store.
pub(crate) static CLASSIC_LAYOUT_G15D: ClassicLayout = ClassicLayout {
    display_compatible: None,
    main_core_slots: Some(80),
    voltage_lanes: 8,
    aux_dies: 2,
    compute_preempt_tail: 0x4580,
    compute_preempt_bytes: 0x8000,
    compute_ctx_offs: [0, 0x78400, 0xf0800, 0xf4800],
    compute_ctx_bytes: 0x10_0000,
    ..CLASSIC_LAYOUT_G15C
};

#[derive(Copy, Clone, Debug)]
pub(crate) struct ChipSpec {
    pub(crate) name: &'static str,
    pub(crate) chip_id: u32,
    pub(crate) gpu_gen: u32,
    pub(crate) gpu_variant: u32,
    pub(crate) hal_gen: u32,
    pub(crate) sched_tier: u32,
    pub(crate) uat_mode: UatMode,
    pub(crate) cmd_abi: CmdAbi,
    pub(crate) rt_tier: crate::rt::Tier,
    pub(crate) classic_abi: ClassicWireAbi,
    pub(crate) host_block: HostBlockMode,
    pub(crate) sleep_stop: SleepStop,
    pub(crate) sleep_sram: Option<SleepSram>,
    pub(crate) flags: u32,
    /// CPU cluster `FREQ_QOS_MIN` floor percent during refill-bound streams (100 on Classic,
    /// T6040 and M5; 50 on G17P).
    pub(crate) feed_floor_pct: u8,
    /// Optional RTKit RX `uclamp_min` cap applied while GPU-bound (`Some(256)` on G17P only).
    pub(crate) gpu_bound_rx_util_min: Option<i32>,
    /// Kernel-lower L2 page-table indices preallocated before firmware boot.
    pub(crate) klpt_prealloc_l2: &'static [usize],
    /// Initial `UatHandoff.cur_slot` and `UatHandoff.unk2` for `PublishedRoots` handoff init.
    pub(crate) handoff_init_slot: u32,
    pub(crate) handoff_init_unk2: u8,
    pub(crate) first_user_asid: u32,
    pub(crate) last_user_asid: u32,
    pub(crate) max_tile_buffer_bytes: u32,
    pub(crate) max_mesh_workgroups: u32,
    /// Classic: compute pipes one VM may have compute in flight on at once, stock's
    /// `Config::vm_compute_pipes` (g16/hw.rs, d1091dda497e): 1 on multi-cluster Classic G15
    /// GPUs (T6030/T6031/T6032/T6034), where a VM's compute on two pipes at once stalls one of
    /// them and firmware recovers the GPU about half a second later (linux#5416); stock's
    /// `MAX_VM_COMPUTE_PIPES`, 2, on single-cluster Classic GPUs (T8122, T8132). 0 for SKSM.
    pub(crate) vm_compute_pipes: u8,
    /// Whether a render can overlap a long compute dispatch in the same VM.
    /// Matches the Classic scheduler policy in drm/asahi/g16/hw.rs.
    pub(crate) render_beside_long_compute: bool,
    /// Hardware MMU fault banks scanned on Classic fault events (0 on SKSM).
    pub(crate) fault_banks: u8,
    pub(crate) max_power_budget: u32,
    pub(crate) vm_start: u64,
    pub(crate) vm_end: u64,
    pub(crate) vm_kernel_min_size: u64,
    pub(crate) uat_ias_bits: u32,
    pub(crate) uat_oas_bits: u32,
    pub(crate) ttb1_base: u64,
    pub(crate) fw_host_va_base: u64,
    pub(crate) sparse_ro_offset: u64,
    pub(crate) secondary_root_offset: u64,
    pub(crate) default_sgx_phys: u64,
    pub(crate) mmio: &'static MmioProfile,
    pub(crate) aon_ptd_records: &'static [[u32; 3]],
    /// Classic 27.2 (`26B123`) wire layout parameters (`None` for SKSM specs).
    pub(crate) classic: Option<&'static ClassicLayout>,
    /// The T6050 board of an M5 HAL300 spec.
    pub(crate) m5: Option<&'static M5Board>,
}

/// A compute queue's operand-state buffer on one T6050 board (stock drm/asahi
/// `g17/fw/compute.rs` `OperandState`): one preemption bank of 0x1800 bytes per core slot, the
/// offset of the per-cluster tails, and the buffer's size.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct M5Operand {
    pub(crate) bank: u64,
    pub(crate) tail: u64,
    pub(crate) size: u64,
}

/// A main-domain performance state: MHz, then core and SRAM mV of each voltage table (stock
/// `g17/fw/m5/initdata.rs` `M5PerfState`); a board with fewer tables leaves the rest 0.
pub(crate) type M5PerfState = (u32, [u32; M5_PERF_TABLES], [u32; M5_PERF_TABLES]);
/// An auxiliary-domain (CS/AFR) performance state: MHz, then core and SRAM mV of each of its two
/// voltage lanes; a one-lane board leaves the second lane 0 (stock initdata.rs:1633-1635
/// `M5AuxPerfState`).
pub(crate) type M5AuxPerfState = (u32, [u32; 2], [u32; 2]);

/// The voltage lanes of a CS/AFR table: two where any state has a second, else one (stock
/// `M5PerfRows::with_loader_voltages`, initdata.rs:1772).
pub(crate) fn aux_lanes(table: &[M5AuxPerfState; 14]) -> usize {
    if table.iter().any(|state| state.1[1] != 0) {
        2
    } else {
        1
    }
}

/// The SRAM mV of a CS/AFR lane at `core` mV in the boards' tables: max(775, core).
const fn aux_sram(core: u32) -> u32 {
    if core > 775 {
        core
    } else {
        775
    }
}

/// A one-lane CS/AFR table from its MHz, core mV and SRAM mV (stock initdata.rs:1649-1658
/// `one_lane`).
const fn one_lane(states: [(u32, u32, u32); 14]) -> [M5AuxPerfState; 14] {
    let mut out = [(0, [0; 2], [0; 2]); 14];
    let mut state = 0;
    while state < 14 {
        let (mhz, core, sram) = states[state];
        out[state] = (mhz, [core, 0], [sram, 0]);
        state += 1;
    }
    out
}
/// Voltage tables an [`M5PerfState`] holds: the M5 Ultra has one per cluster (stock
/// initdata.rs:3624 `M5_PERF_LANES`).
pub(crate) const M5_PERF_TABLES: usize = 8;

/// Single-table states, the other tables 0 (stock initdata.rs `one_table`).
const fn one_table(states: [(u32, u32, u32); 14]) -> [M5PerfState; 14] {
    let mut out = [(0, [0; M5_PERF_TABLES], [0; M5_PERF_TABLES]); 14];
    let mut state = 0;
    while state < 14 {
        let (frequency, core, sram) = states[state];
        out[state].0 = frequency;
        out[state].1[0] = core;
        out[state].2[0] = sram;
        state += 1;
    }
    out
}

/// Four-table states, the other tables 0 (stock initdata.rs:3686 `four_tables`).
const fn four_tables(states: [(u32, [u32; 4], [u32; 4]); 14]) -> [M5PerfState; 14] {
    let mut out = [(0, [0; M5_PERF_TABLES], [0; M5_PERF_TABLES]); 14];
    let mut state = 0;
    while state < 14 {
        let (frequency, core, sram) = states[state];
        out[state].0 = frequency;
        let mut table = 0;
        while table < 4 {
            out[state].1[table] = core[table];
            out[state].2[table] = sram[table];
            table += 1;
        }
        state += 1;
    }
    out
}

/// What the M5 HAL300 InitData and command encoders take per T6050 board. Every value is stock
/// drm/asahi's for that board: `hw/t6050.rs` (`CONFIG`, `CONFIG_MAX`) and
/// `g17/fw/m5/initdata.rs` (`J714`, `J716C`), at the lines cited.
#[derive(Debug)]
pub(crate) struct M5Board {
    /// The board stock names the values after.
    pub(crate) board: &'static str,
    /// GPU variant field of the SGX ID version register (bits 23:16) and dies (ID counts
    /// bits 19:16) that select the board (stock `hw/t6050.rs` `config`).
    pub(crate) id_variant: u32,
    pub(crate) num_dies: u32,
    /// GPU clusters and core slots (all clusters' cores, fused-off ones included).
    pub(crate) clusters: u32,
    pub(crate) gpu_cores: u32,
    /// The core type and firmware revision the HW data names.
    pub(crate) core_revision: (u32, u32),
    /// Active performance states after off (`gpu-num-perf-states`: 12 on J813, 13 on J704/T6050).
    pub(crate) perf_state_count: u32,
    /// Voltage tables of the main GPU domain's operating points.
    pub(crate) perf_tables: usize,
    /// The board's main-domain states, which take the boot loader's voltages where it filled
    /// the DT operating points (stock `M5PerfRows::with_loader_voltages`). `None` keeps the
    /// two-lane DT reading the M5 Pro has always run with.
    pub(crate) perf_states: Option<&'static [M5PerfState; 14]>,
    /// The board's auxiliary-domain (CS/AFR) states, which take the loader's voltages with its
    /// main ones (stock `Board::aux_perf_states`). `None` keeps the DT reading, as for the main
    /// states.
    pub(crate) aux_perf_states: Option<&'static [M5AuxPerfState; 14]>,
    /// The smallest parameter buffer, bytes.
    pub(crate) min_parameter_buffer: u32,
    /// Render block size and private-memory address inventory of the board's pools, bytes.
    pub(crate) render_pool: (usize, u64),
    /// Region C's idle standby timer, us.
    pub(crate) idle_standby_us: u32,
    /// Active memory cache controller mask where it differs from the template's 0xf.
    pub(crate) mcc_mask: Option<u64>,
    /// The two topology words (HW data +0x100c, +0x1048) where the board sets them.
    pub(crate) topology_words: Option<(u32, u32)>,
    /// The compute operand-state layout.
    pub(crate) operand: M5Operand,
    /// Whether the UAT invalidates a range one page at a time (`tlbi vae1os`) instead of with
    /// range operations (stock `UatQuirks::page_tlbi`).
    pub(crate) page_tlbi: bool,
    /// The calibrated maximum power as an IEEE single (policy +0x9f4 and +0x45e0); the integer
    /// maximum is `ChipSpec::max_power_budget`.
    pub(crate) max_power_f32: u32,
    /// The board's power-policy controller words over the J714 defaults, at their 26A428
    /// policy offsets.
    pub(crate) controller_words: &'static [(usize, u32)],
    /// The relative-frequency curve of the board's states (IEEE singles), based at the lowest
    /// state its performance controllers run the GPU at (stock `Board::relative_frequency`).
    pub(crate) rel_freq: [u32; 16],
    /// Whether a kick waits in firmware for other queues' kicks of its VM (`FwWaits`) rather
    /// than on the host, for compute ones only where they declare a visible completion (stock
    /// `Board::firmware_cross_waits`, g17/fw/m5/initdata.rs:3970-3982: J714, J716C and J813,
    /// not J775D).
    pub(crate) firmware_cross_waits: bool,
    /// Whether the host encodings are the G17D ones measured on the M5 Ultra where they differ
    /// from J714's (stock `Board::g17d_forms`, g17/fw/m5/initdata.rs:3941).
    pub(crate) g17d_forms: bool,
    /// Whether the board runs the common 26A428/26B123 single-cluster interface (T8142 J813/J704
    /// and T8140 J700 26B123): mailbox-only work rings, common26 InitData/tail layout, and J813
    /// pool/command forms.
    pub(crate) j813_forms: bool,
    /// Whether HW data carries the T6050's 8-byte insert at 0x267c (true on T6050, false on
    /// T8142 and J700 26B123).
    pub(crate) hw_data_insert: bool,
    /// Board-specific HW data overrides applied after generic encoding.
    pub(crate) hw_words: &'static [(usize, u32)],
    /// Board-specific common26 policy overrides (J704 over J813 template).
    pub(crate) policy_words: &'static [(usize, u32)],
    /// Board-specific common26 region-C overrides (J704 over J813 template).
    pub(crate) region_c_words: &'static [(usize, u32)],
    /// The main and auxiliary domains' relative power curves (IEEE singles, HW data +0x19e4 and
    /// +0x1a64) where the board's controller defaults write their own over J714's.
    pub(crate) rel_power: Option<&'static [[u32; 14]; 2]>,
    /// The firmware compute queues one command queue's independent compute kicks may spread
    /// over (stock `Board::compute_channels`, g17/fw/m5/initdata.rs:3958-3966): three on the M5
    /// Pro, one where the board's own macOS driver keeps a command queue on one.
    pub(crate) compute_channels: u8,
    /// Optional row indices selecting the main performance table from a loader-filled DT table
    /// containing multiple tables (e.g. J700's 16-row table A + B -> 11 table-A rows).
    pub(crate) loader_rows: Option<&'static [usize]>,
    /// Whether the GPU starts only on voltages the boot loader read from this machine (stock
    /// `Board::loader_required`): the board's own tables then only check them, and a board
    /// voltage may lie [`LOADER_REQUIRED_SLACK_MV`] from them.
    pub(crate) loader_required: bool,
    /// Whether the board uses the G17P common 26B123 policy/Region-C InitData graph (J700 27.2)
    /// rather than the M5 policy/Region-C templates.
    pub(crate) common26_graph: bool,
    /// Whether the InitData graph allocates and binds an AON PTD block (`false` on G17P 26B123).
    pub(crate) aon_ptd: bool,
    /// Secondary MainConfig kind word at `+0x300` (`0x0c` on M5, `0x04` on G17P).
    pub(crate) secondary_kind: u32,
    /// Whether the GPU silicon uses G17P (HAL200) register & page-pool descriptor encodings
    /// while running the common 26B123 firmware protocol.
    pub(crate) g17p_regs: bool,
    /// Whether renders without `DRM_AURORA_SUB_RESOURCES` fold pass tilebuffer demand into a
    /// default M5 render plan (HAL200 userspace clients).
    pub(crate) default_render_resources: bool,
}

pub(crate) const J873_STATE_MHZ: [u32; 14] = [
    0, 502, 669, 834, 1002, 1090, 1178, 1266, 1354, 1442, 1530, 1620, 1680, 1735,
];

/// The main-domain state frequencies of every T6050 board, MHz (stock g17/fw/m5/initdata.rs:3643
/// `J714_GPU_PERF_STATES`, 3704 `J716C_GPU_PERF_STATES`, 3722 `J775D_GPU_PERF_STATES`).
pub(crate) const M5_STATE_MHZ: [u32; 14] = [
    0, 338, 486, 636, 796, 888, 988, 1084, 1182, 1278, 1374, 1470, 1578, 1620,
];

/// The relative-frequency curve of `mhz` based at state `floor`: 0 at and below it, then
/// `(f - f[floor]) x 100 / (f[13] - f[floor])` in single precision, in Hz before the multiply
/// and divide (stock initdata.rs:1664-1681 `relative_frequency`). Evaluated only at compile
/// time, so no kernel code runs floating point.
#[expect(
    clippy::float_arithmetic,
    reason = "a const fn the board tables evaluate at compile time"
)]
const fn relative_frequency(mhz: &[u32; 14], floor: usize) -> [u32; 16] {
    let mut values = [0; 16];
    let base = mhz[floor] as u64 * 1_000_000;
    let maximum = mhz[13] as u64 * 1_000_000;
    let denominator = (maximum - base) as f32;
    let mut state = floor + 1;
    while state < 14 {
        let frequency = mhz[state] as u64 * 1_000_000;
        values[state] = (((frequency - base) as f32 * 100.0) / denominator).to_bits();
        state += 1;
    }
    values
}

impl M5Board {
    /// The memory controllers this part has, from the word the boot loader copied out of the
    /// Mac's ADT (`active-mcc-bit-vector`): one or more of the board's own, or `None`. Smaller
    /// parts of a board can lack some. The two-die windows are listed one by one and not
    /// indexed by controller, so that board keeps its own mask.
    pub(crate) fn loader_mcc_mask(&self, word: u32) -> Option<u64> {
        let all = self.mcc_mask.filter(|_| self.num_dies == 1)?;
        let mask = u64::from(word);
        (mask != 0 && mask & !all == 0).then_some(mask)
    }

    /// Render block size, bytes.
    #[inline]
    pub(crate) const fn block_bytes(&self) -> usize {
        self.render_pool.0
    }

    /// Directory entries (4 KiB pages) of every pool: the board inventory, capped at what the
    /// ring addressing allows and rounded down to whole blocks (stock `pool.rs`
    /// `PoolGeometry::g17s`).
    #[inline]
    pub(crate) const fn dir_entries(&self) -> u32 {
        let max = crate::resources::RING_MAX_PAGES << 12;
        let inventory = if self.render_pool.1 < max {
            self.render_pool.1
        } else {
            max
        };
        ((inventory & !(self.render_pool.0 as u64 - 1)) >> 12) as u32
    }
}

/// The one-cluster six-core operand state (stock `g17/fw/compute.rs:202` `OperandState::ONE_BY_SIX`).
const OPERAND_ONE_BY_SIX: M5Operand = M5Operand {
    bank: 0x9000,
    tail: 0x13000,
    size: 0x14000,
};
/// The two-cluster six-core operand state (T8152 / G18G).
const OPERAND_TWO_BY_SIX: M5Operand = M5Operand {
    bank: 0x18400,
    tail: 0x31800,
    size: 0x34000,
};
/// The one-cluster operand state (stock `g17/fw/compute.rs:213` `OperandState::ONE_BY_TEN`).
const OPERAND_ONE_BY_TEN: M5Operand = M5Operand {
    bank: 0xf000,
    tail: 0x1f000,
    size: 0x20000,
};
/// The two-cluster operand state (stock `g17/fw/compute.rs:223` `OperandState::TWO_BY_TEN`).
const OPERAND_TWO_BY_TEN: M5Operand = M5Operand {
    bank: 0x1e000,
    tail: 0x3d800,
    size: 0x44000,
};
/// The four-cluster operand state (stock `g17/fw/compute.rs:232` `OperandState::FOUR_BY_TEN`).
const OPERAND_FOUR_BY_TEN: M5Operand = M5Operand {
    bank: 0x3c000,
    tail: 0x7a800,
    size: 0x80000,
};

/// M5 Pro: two clusters of ten cores (stock `g17/fw/m5/initdata.rs:2968` `J714`, `hw/t6050.rs:11`
/// `CONFIG`). The values the driver has always given the M5 Pro.
pub(crate) static M5_J714: M5Board = M5Board {
    board: "J714",
    id_variant: 3,
    num_dies: 1,
    clusters: 2,
    gpu_cores: 20,
    core_revision: (0x18, 4),
    perf_state_count: 13,
    perf_tables: 2,
    perf_states: None,
    aux_perf_states: None,
    min_parameter_buffer: 0x0020_0000,
    render_pool: (0x40_0000, 1 << 32),
    idle_standby_us: 3500,
    mcc_mask: None,
    topology_words: None,
    operand: OPERAND_TWO_BY_TEN,
    page_tlbi: false,
    max_power_f32: 0x47c1_2200,
    controller_words: &[],
    /* `relative_frequency(&J714_GPU_PERF_STATES, 1)` (initdata.rs:2979). */
    rel_freq: relative_frequency(&M5_STATE_MHZ, 1),
    firmware_cross_waits: true,
    g17d_forms: false,
    j813_forms: false,
    hw_data_insert: true,
    hw_words: &[],
    policy_words: &[],
    region_c_words: &[],
    rel_power: None,
    /* macOS runs an M5 Pro command queue on up to three firmware compute queues of one context
     * (stock initdata.rs:2990-2992). */
    compute_channels: 3,
    loader_rows: None,
    loader_required: false,
    common26_graph: false,
    aon_ptd: true,
    secondary_kind: 0x0c,
    g17p_regs: false,
    default_render_resources: false,
};

/// J716c ADT perf-states / perf-states-sram: four tables (0 == 3, 1 == 2) (stock
/// `g17/fw/m5/initdata.rs:3704` `J716C_GPU_PERF_STATES`).
#[rustfmt::skip]
static J716C_GPU_PERF_STATES: [M5PerfState; 14] = four_tables([
    (0, [125, 125, 125, 125], [775, 775, 775, 775]),
    (338, [635, 635, 635, 635], [775, 775, 775, 775]),
    (486, [655, 640, 640, 655], [775, 775, 775, 775]),
    (636, [680, 665, 665, 680], [775, 775, 775, 775]),
    (796, [730, 715, 715, 730], [775, 775, 775, 775]),
    (888, [740, 725, 725, 740], [775, 775, 775, 775]),
    (988, [775, 760, 760, 775], [775, 775, 775, 775]),
    (1084, [785, 785, 785, 785], [785, 785, 785, 785]),
    (1182, [805, 810, 810, 805], [805, 810, 810, 805]),
    (1278, [840, 840, 840, 840], [840, 840, 840, 840]),
    (1374, [875, 865, 865, 875], [875, 865, 865, 875]),
    (1470, [920, 905, 905, 920], [920, 905, 905, 920]),
    (1578, [995, 980, 980, 995], [995, 980, 980, 995]),
    (1620, [1015, 1015, 1015, 1015], [1015, 1015, 1015, 1015]),
]);

/// J716c ADT afr-perf-states, identical to its cs-perf-states, with SRAM at max(775, core) mV
/// (stock `g17/fw/m5/initdata.rs:1624-1631` `J716C_AUX_PERF_STATES`).
#[rustfmt::skip]
static J716C_AUX_PERF_STATES: [M5AuxPerfState; 14] = one_lane([
    (24, 125, 775), (338, 590, 775), (486, 625, 775), (636, 640, 775),
    (796, 690, 775), (888, 700, 775), (988, 740, 775), (1084, 765, 775),
    (1182, 780, 780), (1278, 830, 830), (1374, 875, 875),
    (1470, 910, 910), (1578, 975, 975), (1620, 1020, 1020),
]);

/// J775D ADT afr-perf-states and cs-perf-states: one voltage lane per die, mV, with SRAM at
/// max(775, core) (stock `g17/fw/m5/initdata.rs:1637-1646` `J775D_AUX_PERF_STATES`).
#[rustfmt::skip]
static J775D_AUX_PERF_STATES: [M5AuxPerfState; 14] = [
    (24, [125, 125], [775, 775]), (338, [600, 600], [775, 775]),
    (486, [660, 655], [775, 775]), (636, [670, 665], [775, 775]),
    (796, [710, 705], [775, 775]), (888, [720, 720], [775, 775]),
    (988, [755, 765], [775, 775]), (1084, [800, 795], [800, 795]),
    (1182, [810, 820], [810, 820]), (1278, [850, 860], [850, 860]),
    (1374, [905, 915], [905, 915]), (1470, [945, 955], [945, 955]),
    (1578, [1030, 1040], [1030, 1040]), (1620, [1075, 1085], [1075, 1085]),
];

/// M5 Max: four clusters of ten cores (stock `g17/fw/m5/initdata.rs:3003` `J716C`,
/// `hw/t6050.rs:154` `CONFIG_MAX`).
pub(crate) static M5_J716C: M5Board = M5Board {
    board: "J716C",
    id_variant: 4,
    num_dies: 1,
    clusters: 4,
    gpu_cores: 40,
    core_revision: (0x19, 4),
    perf_state_count: 13,
    perf_tables: 4,
    perf_states: Some(&J716C_GPU_PERF_STATES),
    /* `aux_perf_states: Some(&J716C_AUX_PERF_STATES)` (initdata.rs:3006). */
    aux_perf_states: Some(&J716C_AUX_PERF_STATES),
    min_parameter_buffer: 0x0030_0000,
    render_pool: (0x80_0000, 1 << 33),
    /* `idle_standby_us: None`: the image's 1500 us (initdata.rs:2939). */
    idle_standby_us: 1500,
    /* The ADT GPU node's active-mcc-bit-vector: eight memory cache controllers. */
    mcc_mask: Some(0xff),
    topology_words: Some((16, 40)),
    operand: OPERAND_FOUR_BY_TEN,
    /* `uat_quirks: CONFIG_ULTRA.uat_quirks` (hw/t6050.rs:177, page_tlbi: true at :345). */
    page_tlbi: true,
    max_power_f32: 0x483f_8080,
    /* `encode_m5_policy_controller_defaults_j716c` (initdata.rs:4712): the J714 defaults with
     * the reference part's leakage (clusters 0-3, base, AFR) and its AON PTD found masks. */
    controller_words: &[
        (0x121b0, 0x4524_9000),
        (0x121b4, 0x451f_9000),
        (0x121b8, 0x451f_9000),
        (0x121bc, 0x4524_9000),
        (0x12230, 0x434d_8000),
        (0x12234, 0x434d_8000),
        (0x12238, 0x434d_8000),
        (0x1223c, 0x434d_8000),
        (0x12280, 0x44b1_8000),
        (0x11a64, 3),
        (0x11a74, 1),
    ],
    /* `relative_frequency(&J716C_GPU_PERF_STATES, 1)` (initdata.rs:3014). */
    rel_freq: relative_frequency(&M5_STATE_MHZ, 1),
    firmware_cross_waits: true,
    g17d_forms: false,
    j813_forms: false,
    hw_data_insert: true,
    hw_words: &[],
    policy_words: &[],
    region_c_words: &[],
    rel_power: None,
    /* One (stock initdata.rs:3029). */
    compute_channels: 1,
    loader_rows: None,
    loader_required: false,
    common26_graph: false,
    aon_ptd: true,
    secondary_kind: 0x0c,
    g17p_regs: false,
    default_render_resources: false,
};

/// The eight-cluster operand state (stock `g17/fw/compute.rs:243` `OperandState::EIGHT_BY_TEN`).
const OPERAND_EIGHT_BY_TEN: M5Operand = M5Operand {
    bank: 0x78000,
    tail: 0xf4800,
    size: 0xf8000,
};

/// J775D ADT sgx perf-states (one table per cluster) and perf-states-sram, mV (stock
/// `g17/fw/m5/initdata.rs:3722` `J775D_GPU_PERF_STATES`).
#[rustfmt::skip]
static J775D_GPU_PERF_STATES: [M5PerfState; 14] = [
    (0, [125, 125, 125, 125, 125, 125, 125, 125], [775, 775, 775, 775, 775, 775, 775, 775]),
    (338, [615, 615, 615, 615, 615, 610, 610, 615], [775, 775, 775, 775, 775, 775, 775, 775]),
    (486, [670, 655, 655, 670, 650, 665, 665, 650], [775, 775, 775, 775, 775, 775, 775, 775]),
    (636, [695, 690, 690, 695, 690, 690, 690, 690], [775, 775, 775, 775, 775, 775, 775, 775]),
    (796, [760, 745, 745, 760, 745, 740, 740, 745], [775, 775, 775, 775, 775, 775, 775, 775]),
    (888, [770, 755, 755, 770, 750, 750, 750, 750], [775, 775, 775, 775, 775, 775, 775, 775]),
    (988, [795, 780, 780, 795, 775, 775, 775, 775], [795, 780, 780, 795, 775, 775, 775, 775]),
    (1084, [805, 805, 805, 805, 815, 800, 800, 815], [805, 805, 805, 805, 815, 800, 800, 815]),
    (1182, [815, 810, 810, 815, 825, 820, 820, 825], [815, 810, 810, 815, 825, 820, 820, 825]),
    (1278, [860, 845, 845, 860, 870, 855, 855, 870], [860, 845, 845, 860, 870, 855, 855, 870]),
    (1374, [885, 885, 885, 885, 895, 895, 895, 895], [885, 885, 885, 885, 895, 895, 895, 895]),
    (1470, [930, 930, 930, 930, 940, 935, 935, 940], [930, 930, 930, 930, 940, 935, 935, 940]),
    (1578, [1020, 1005, 1005, 1020, 1030, 1015, 1015, 1030],
        [1020, 1005, 1005, 1020, 1030, 1015, 1015, 1030]),
    (1620, [1045, 1040, 1040, 1045, 1065, 1050, 1050, 1065],
        [1045, 1040, 1040, 1045, 1065, 1050, 1050, 1065]),
];

/// The relative power curves of the M5 Ultra's power model, main then auxiliary domain (stock
/// `encode_m5_policy_controller_defaults_j775d`, initdata.rs:4743-4752).
#[rustfmt::skip]
static J775D_RELATIVE_POWER: [[u32; 14]; 2] = [
    [
        0x0000_0000, 0x4107_2435, 0x414b_7ecd, 0x4187_dfa6, 0x41be_759c, 0x41d6_f4a2, 0x41ff_340b,
        0x4215_4139, 0x4226_cc22, 0x4247_2db8, 0x426b_3fa4, 0x428b_aed3, 0x42b6_c65b, 0x42c8_0000,
    ],
    [
        0x0000_0000, 0x4106_2d7e, 0x4154_96b9, 0x4189_3d11, 0x41ba_e22e, 0x41d5_33ed, 0x4202_7bcd,
        0x421c_12dd, 0x4230_6915, 0x4250_6a36, 0x427d_e40c, 0x4294_0cc0, 0x42bd_bd8e, 0x42c8_0000,
    ],
];

/// The state the M5 Ultra's performance controllers run the GPU from (stock initdata.rs:3040
/// `J775D_PERF_FLOOR`).
const J775D_PERF_FLOOR: usize = 3;

/// M5 Ultra: two dies of four clusters of ten cores, G17D (stock `g17/fw/m5/initdata.rs:3043`
/// `J775D`, `hw/t6050.rs:321` `CONFIG_ULTRA`).
pub(crate) static M5_J775D: M5Board = M5Board {
    board: "J775D",
    id_variant: 6,
    num_dies: 2,
    clusters: 8,
    gpu_cores: 80,
    /* Firmware revision 2 for raw revision 0x11. */
    core_revision: (0x1a, 2),
    perf_state_count: 13,
    perf_tables: 8,
    perf_states: Some(&J775D_GPU_PERF_STATES),
    /* `aux_perf_states: Some(&J775D_AUX_PERF_STATES)` (initdata.rs:3048), a lane per die. */
    aux_perf_states: Some(&J775D_AUX_PERF_STATES),
    min_parameter_buffer: 0x0050_0000,
    /* 16 MiB render blocks in a 16 GiB inventory. */
    render_pool: (0x100_0000, 1 << 34),
    idle_standby_us: 3500,
    /* The ADT GPU node's active-mcc-bit-vector: eight memory cache controllers. */
    mcc_mask: Some(0xff),
    topology_words: None,
    operand: OPERAND_EIGHT_BY_TEN,
    /* `uat_quirks: page_tlbi: true` (hw/t6050.rs:342-351). */
    page_tlbi: true,
    max_power_f32: 0x48a8_95c0,
    /* `encode_m5_policy_controller_defaults_j775d` (initdata.rs:4741-4805) over the J714
     * defaults: the power model's synthetic leakage (1350.0 per cluster's cores and per die's
     * auxiliary domain, 51.0 per cluster's SRAM), the two controllers' gains (0.08, 0.005 and
     * 0.01, 0.28) and utilization thresholds 75 and 95, the P3 floor (300) in the three floor
     * words, the last byte-packed in the boost block at 0xbf9 with the boost idle share 20 at
     * 0xbfd (as aligned words: J714's 0x6400 and 0xa00 there become 0x1_2c00 and 0x1400), both
     * dies' AON temperature records with their found masks, and the temperature-sensor channel
     * masks of both dies. The maximum power, 345262 mW (0x48a8_95c0), is the spec's. */
    controller_words: &[
        (0x121b0, 0x44a8_c000),
        (0x121b4, 0x44a8_c000),
        (0x121b8, 0x44a8_c000),
        (0x121bc, 0x44a8_c000),
        (0x121c0, 0x44a8_c000),
        (0x121c4, 0x44a8_c000),
        (0x121c8, 0x44a8_c000),
        (0x121cc, 0x44a8_c000),
        (0x12230, 0x424c_0000),
        (0x12234, 0x424c_0000),
        (0x12238, 0x424c_0000),
        (0x1223c, 0x424c_0000),
        (0x12240, 0x424c_0000),
        (0x12244, 0x424c_0000),
        (0x12248, 0x424c_0000),
        (0x1224c, 0x424c_0000),
        (0x12280, 0x44a8_c000),
        (0x12284, 0x44a8_c000),
        (0x0aa0, 0x3da3_d70b),
        (0x0ab0, 0x3ba3_d70a),
        (0x45b4, 0x3c23_d70b),
        (0x45c4, 0x3e8f_5c29),
        (0x0b44, 75),
        (0x0b48, 95),
        (0x0b94, 300),
        (0x0bd4, 300),
        (0x0bf8, 0x0001_2c00),
        (0x0bfc, 0x0000_1400),
        (0x11a24, 0x6730_5452),
        (0x11a28, 0x6731_5452),
        (0x11a2c, 0x6732_5452),
        (0x11a30, 0x6733_5452),
        (0x11a64, 0xf),
        (0x11a6c, 0x7230_5452),
        (0x11a70, 0x7231_5452),
        (0x11a74, 0x3),
        (0x2324, 0),
        (0x2328, 0x6fcc_3fcc),
        (0x232c, 0x6fcc_3fcc),
        (0x2330, 0x6fcc_3fcc),
        (0x2334, 0x6fcc_3fcc),
        (0x2338, 0x6fcc_3fcc),
        (0x233c, 0x6fcc_3fcc),
        (0x2340, 0x6fcc_3fcc),
        (0x2344, 0x6fcc_3fcc),
        (0x2348, 0),
        (0x2cfc, 0x0303_0303),
        (0x2d00, 0),
        (0x2d04, 0),
        (0x2d08, 0),
        (0x2d0c, 0),
        (0x2d10, 0),
        (0x2d14, 0),
        (0x2d18, 0),
        (0x2d1c, 0),
        (0x2d20, 0),
        (0x4ba4, 0x0303_0303),
        (0x4ba8, 0x6fcc_3fcc),
        (0x4bac, 0x6fcc_3fcc),
        (0x4bb0, 0x6fcc_3fcc),
        (0x4bb4, 0x6fcc_3fcc),
        (0x4bb8, 0x6fcc_3fcc),
        (0x4bbc, 0x6fcc_3fcc),
        (0x4bc0, 0x6fcc_3fcc),
        (0x4bc4, 0x6fcc_3fcc),
        (0x4bc8, 0),
    ],
    /* `relative_frequency(&J775D_GPU_PERF_STATES, J775D_PERF_FLOOR)` (initdata.rs:3056). */
    rel_freq: relative_frequency(&M5_STATE_MHZ, J775D_PERF_FLOOR),
    /* Stock leaves the M5 Ultra's cross-queue waits on the host (`Board::firmware_cross_waits`
     * is false for J775D, g17/fw/m5/initdata.rs:3970-3982). */
    firmware_cross_waits: false,
    g17d_forms: true,
    j813_forms: false,
    hw_data_insert: true,
    hw_words: &[],
    policy_words: &[],
    region_c_words: &[],
    rel_power: Some(&J775D_RELATIVE_POWER),
    /* One (stock initdata.rs:3080). */
    compute_channels: 1,
    loader_rows: None,
    loader_required: false,
    common26_graph: false,
    aon_ptd: true,
    secondary_kind: 0x0c,
    g17p_regs: false,
    default_render_resources: false,
};

/// J700 (T8140 / A18 Pro) table-A state frequencies, MHz (rows past state 10 repeat top state).
pub(crate) const J700_STATE_MHZ: [u32; 14] = [
    0, 338, 492, 618, 796, 928, 1056, 1170, 1278, 1338, 1470, 1470, 1470, 1470,
];

/// J700 ADT table-A perf-states (MHz, core mV, SRAM mV) (stock `J700_GPU_PERF_STATES`). They only
/// check the boot loader's DT voltages: 26B123 runs on the machine's own voltages or not at all.
#[rustfmt::skip]
static J700_GPU_PERF_STATES: [M5PerfState; 14] = one_table([
    (0, 125, 765), (338, 605, 765), (492, 630, 765), (618, 650, 765),
    (796, 695, 765), (928, 745, 765), (1056, 800, 800), (1170, 845, 845),
    (1278, 885, 885), (1338, 905, 905), (1470, 975, 975),
    (1470, 975, 975), (1470, 975, 975), (1470, 975, 975),
]);

/// Row indices of J700's 16-row DT operating-point table that make table A (stock `J700_LOADER_ROWS`).
static J700_LOADER_ROWS: [usize; 11] = [0, 1, 2, 3, 4, 5, 7, 9, 11, 13, 15];

/// Relative performance of the J700 table-A rows in percent as IEEE-754 f32 bit patterns
/// (stock `J700_GPU_RELATIVE_POWER`).
#[rustfmt::skip]
static J700_RELATIVE_POWER: [[u32; 14]; 2] = [
    [
        0,
        0x4170_0000, /* 15.0 */
        0x41b0_0000, /* 22.0 */
        0x41e8_0000, /* 29.0 */
        0x4228_0000, /* 42.0 */
        0x4260_0000, /* 56.0 */
        0x4294_0000, /* 74.0 */
        0x42ac_0000, /* 86.0 */
        0x42b4_0000, /* 90.0 */
        0x42b8_0000, /* 92.0 */
        0x42c8_0000, /* 100.0 */
        0,
        0,
        0,
    ],
    [0; 14],
];

/// G17P (T8140 / J700) on macOS 27.2 (26B123): one cluster of six core slots on the A18 Pro's
/// build of the common 26B123 InitData graph, keeping G17P silicon render/compute/pool encodings.
pub(crate) static M5_J700_26B123: M5Board = M5Board {
    board: "J700",
    id_variant: 0,
    num_dies: 1,
    clusters: 1,
    gpu_cores: 6,
    core_revision: (0x1e, 4),
    perf_tables: 1,
    perf_states: Some(&J700_GPU_PERF_STATES),
    aux_perf_states: None,
    min_parameter_buffer: (32 + 16) << 15,
    render_pool: (0x10_0000, 1 << 30),
    idle_standby_us: 1500,
    mcc_mask: Some(1),
    topology_words: None,
    operand: OPERAND_ONE_BY_SIX,
    page_tlbi: false,
    max_power_f32: 0x4615_3800,
    controller_words: &[],
    rel_freq: relative_frequency(&J700_STATE_MHZ, 1),
    firmware_cross_waits: true,
    g17d_forms: false,
    j813_forms: true,
    hw_data_insert: false,
    hw_words: &[
        (0x0ff4, 0x10),
        (0x1040, 4),
        (0x1044, 0),
        (0x10a4, 6),
        (0x2660, 4),
        (0x2684, 5),
        (0x2720, 1),
        (0x2724, 0),
    ],
    policy_words: &[],
    region_c_words: &[],
    rel_power: Some(&J700_RELATIVE_POWER),
    compute_channels: 1,
    perf_state_count: 10,
    loader_rows: Some(&J700_LOADER_ROWS),
    loader_required: true,
    common26_graph: true,
    aon_ptd: false,
    secondary_kind: 0x04,
    g17p_regs: true,
    default_render_resources: true,
};

/// J813 ADT sgx perf-states frequencies (12 active states, state 13 repeats state 12).
const J813_STATE_MHZ: [u32; 14] = [
    0, 338, 486, 636, 796, 888, 988, 1084, 1182, 1278, 1374, 1470, 1578, 1578,
];

/// J813 ADT sgx perf-states and perf-states-sram (MHz, mV): 12 states after off
/// (stock `g17/fw/m5/initdata.rs:4001` `J813_GPU_PERF_STATES`).
#[rustfmt::skip]
static J813_GPU_PERF_STATES: [M5PerfState; 14] = one_table([
    (0, 125, 770), (338, 660, 770), (486, 675, 770), (636, 690, 770),
    (796, 705, 770), (888, 735, 770), (988, 760, 770), (1084, 790, 790),
    (1182, 830, 830), (1278, 865, 865), (1374, 890, 890), (1470, 945, 945),
    (1578, 1010, 1010), (1578, 1010, 1010),
]);

/// J813 per-state relative performance (stock `J813_GPU_RELATIVE_POWER`), aux curve unused.
#[rustfmt::skip]
static J813_RELATIVE_POWER: [[u32; 14]; 2] = [
    [
        0, 0x419b_36eb, 0x41d0_6202, 0x4205_907a, 0x4227_4b32, 0x4247_eae1, 0x426b_0873,
        0x428a_5bac, 0x42a4_5b3f, 0x42ab_4981, 0x42b0_3cd5, 0x42bb_20f3, 0x42c8_0000, 0,
    ],
    [0; 14],
];

/// J704 (MacBook Pro 14-inch, M5) ADT perf-states and perf-states-sram: 13 states after off
/// (stock `g17/fw/m5/initdata.rs:3485` `J704_GPU_PERF_STATES`).
#[rustfmt::skip]
static J704_GPU_PERF_STATES: [M5PerfState; 14] = one_table([
    (0, 125, 770), (338, 610, 770), (486, 625, 770), (636, 655, 770),
    (796, 700, 770), (888, 725, 770), (988, 745, 770), (1084, 775, 775),
    (1182, 805, 805), (1278, 840, 840), (1374, 885, 885), (1470, 940, 940),
    (1578, 1010, 1010), (1620, 1030, 1030),
]);

/// J704 per-state relative power (stock `J704_GPU_RELATIVE_POWER`), aux curve unused.
#[rustfmt::skip]
static J704_RELATIVE_POWER: [[u32; 14]; 2] = [
    [
        0, 0x4138_5b11, 0x4172_22f9, 0x41a0_41e5, 0x41d9_6af3, 0x41ff_232c, 0x4213_732e,
        0x422d_41a8, 0x424a_568b, 0x426d_5038, 0x428e_b19f, 0x42ae_ef46, 0x42c4_1dd3, 0x42c8_0000,
    ],
    [0; 14],
];

const J704_MAX_POWER_MW: u32 = 38_110;
const J704_PERF_LIMIT: u32 = 13 * 100;

/// J704 common26 power-policy overrides over J813 (stock `J704_POLICY_WORDS`).
#[rustfmt::skip]
static J704_POLICY_WORDS: &[(usize, u32)] = &[
    (0x0048, J704_PERF_LIMIT), (0x0088, J704_PERF_LIMIT), (0x0a04, J704_PERF_LIMIT),
    (0x0a08, J704_PERF_LIMIT), (0x0a48, J704_PERF_LIMIT), (0x0abc, J704_PERF_LIMIT),
    (0x0b8c, J704_PERF_LIMIT), (0x22d4, J704_PERF_LIMIT), (0x236c, J704_PERF_LIMIT),
    (0x2370, J704_PERF_LIMIT), (0x23b0, J704_PERF_LIMIT), (0x2928, J704_PERF_LIMIT),
    (0x2bd0, J704_PERF_LIMIT), (0x2bd4, J704_PERF_LIMIT), (0x2c14, J704_PERF_LIMIT),
    (0x2d60, J704_PERF_LIMIT), (0x2e1c, J704_PERF_LIMIT), (0x2fb4, J704_PERF_LIMIT),
    (0x2fb8, J704_PERF_LIMIT), (0x3020, J704_PERF_LIMIT), (0x3024, J704_PERF_LIMIT),
    (0x3030, J704_PERF_LIMIT), (0x3064, J704_PERF_LIMIT),
    (0x22b0, 0x44a2_8000), (0x2810, J704_PERF_LIMIT << 16), (0x2854, J704_PERF_LIMIT << 16),
    (0x301c, 12 * 100),
    (0x0a14, J704_MAX_POWER_MW), (0x0acc, J704_MAX_POWER_MW), (0x2aa0, J704_MAX_POWER_MW),
    (0x2aa4, J704_MAX_POWER_MW), (0x2aa8, J704_MAX_POWER_MW), (0x2be0, J704_MAX_POWER_MW),
    (0x09f0, 0x4714_de00), (0x2bdc, 0x4714_de00),
    (0x09fc, 0xbd0b_b8cc), (0x0b84, 0x414a_1af3), (0x22b4, 1620),
    (0x6c6c, 0x42e0_6667), (0x6cac, 0x44b3_0000), (0x6cec, 0x42ca_0000),
];

/// J704 common26 region-C overrides over J813 (stock `J704_REGION_C_WORDS`).
static J704_REGION_C_WORDS: [(usize, u32); 4] = [
    (0x088, J704_MAX_POWER_MW),
    (0x08c, J704_PERF_LIMIT),
    (0x090, J704_PERF_LIMIT),
    (0x09c, J704_PERF_LIMIT),
];

/// M5 (T8142, G17G, fanless MacBook Air J813/J815): one cluster of ten core slots, 12 perf states
/// (stock `g17/fw/m5/initdata.rs` `J813`, `hw/t8142.rs` `CONFIG`).
pub(crate) static M5_J813: M5Board = M5Board {
    board: "J813",
    id_variant: 2,
    num_dies: 1,
    clusters: 1,
    gpu_cores: 10,
    core_revision: (0x20, 5),
    perf_state_count: 12,
    perf_tables: 1,
    perf_states: Some(&J813_GPU_PERF_STATES),
    aux_perf_states: None,
    min_parameter_buffer: 0x0018_0000,
    /* Half J714's: 2 MiB render blocks in a 2 GiB inventory. */
    render_pool: (0x20_0000, 1 << 31),
    idle_standby_us: 1250,
    mcc_mask: Some(0x1),
    topology_words: None,
    operand: OPERAND_ONE_BY_TEN,
    page_tlbi: false,
    max_power_f32: 0x46bd_6000,
    controller_words: &[],
    rel_freq: relative_frequency(&J813_STATE_MHZ, 1),
    firmware_cross_waits: true,
    g17d_forms: false,
    j813_forms: true,
    hw_data_insert: false,
    hw_words: &[
        (0x0fa8, 0x8000),
        (0x0fb4, 2),
        (0x0fb8, 0),
        (0x1044, 0xc),
        (0x10d4, 0x17),
        (0x1118, 0),
        (0x2660, 4),
        (0x2720, 1),
        (0x2724, 0),
    ],
    policy_words: &[],
    region_c_words: &[],
    rel_power: Some(&J813_RELATIVE_POWER),
    compute_channels: 1,
    loader_rows: None,
    loader_required: false,
    common26_graph: false,
    aon_ptd: true,
    secondary_kind: 0x0c,
    g17p_regs: false,
    default_render_resources: false,
};

/// M5 (T8142, G17G, MacBook Pro 14-inch J704): one cluster of ten core slots, 13 perf states and
/// higher current limit (stock `g17/fw/m5/initdata.rs` `J704`, `hw/t8142.rs` `CONFIG_J704`).
pub(crate) static M5_J704: M5Board = M5Board {
    board: "J704",
    perf_state_count: 13,
    perf_states: Some(&J704_GPU_PERF_STATES),
    max_power_f32: 0x4714_de00,
    rel_freq: relative_frequency(&M5_STATE_MHZ, 1),
    hw_words: &[
        (0x0fa8, 0x8000),
        (0x0fb4, 2),
        (0x0fb8, 0),
        (0x1044, 0xc),
        (0x10d4, 0x17),
        (0x2660, 4),
        (0x2720, 1),
        (0x2724, 0),
    ],
    policy_words: J704_POLICY_WORDS,
    region_c_words: &J704_REGION_C_WORDS,
    rel_power: Some(&J704_RELATIVE_POWER),
    ..M5_J813
};

static J873_GPU_PERF_STATES: [M5PerfState; 14] = one_table([
    (0, 125, 775),
    (502, 675, 775),
    (669, 700, 775),
    (834, 720, 775),
    (1002, 755, 775),
    (1090, 770, 775),
    (1178, 795, 795),
    (1266, 810, 810),
    (1354, 840, 840),
    (1442, 875, 875),
    (1530, 915, 915),
    (1620, 960, 960),
    (1680, 975, 975),
    (1735, 990, 990),
]);

/// J873 G18G relative-performance ladder A (IEEE-754 float32 bits, HW data +0x19e4).
pub(crate) static J873_RELATIVE_POWER: [[u32; 14]; 2] = [
    [
        0, 1_100_735_714, 1_103_989_076, 1_107_351_648, 1_109_719_030, 1_110_992_894,
        1_112_721_914, 1_114_199_739, 1_116_076_971, 1_117_492_892, 1_119_211_535, 1_120_006_268,
        1_120_204_862, 1_120_403_456,
    ],
    [0; 14],
];

/// J873 G18G relative-performance ladder B (IEEE-754 float32 bits, HW data +0x1a24).
pub(crate) const J873_PERF_RELATIVE_B: [u32; 16] = [
    0, 0, 1_096_332_557, 1_104_636_123, 1_109_537_981, 1_111_408_920, 1_113_279_858,
    1_115_150_797, 1_116_353_300, 1_117_288_769, 1_118_224_238, 1_119_180_968, 1_119_818_789,
    1_120_403_456, 0, 0,
];

/// J873 G18G Common26 policy overrides over the J813 baseline (ADT tunables + 26A428 calibration).
#[rustfmt::skip]
static J873_POLICY_WORDS: &[(usize, u32)] = &[
    (0x0b38, 75), (0x0b6c, 0x3f92_e148), (0x0b70, 0x3f92_e148), (0x0b7c, 0x4092_e148),
    (0x0b80, 0x4092_e148), (0x22d4, 1300), (0x2928, 1300), (0x2e1c, 1300),
    (0x0048, 0x0000_0514), (0x0088, 0x0000_0514), (0x009c, 1), (0x00a0, 1), (0x00a4, 1),
    (0x00a8, 1), (0x0104, 0x3f82_8f5c), (0x09f0, 0x470f_1600), (0x09fc, 0xbd11_5e00),
    (0x0a04, 0x0000_0514), (0x0a08, 0x0000_0514), (0x0a14, 0x0000_8f16), (0x0a48, 0x0000_0514),
    (0x0abc, 0x0000_0514), (0x0acc, 0x0000_8f16), (0x0b4c, 1), (0x0b84, 0x414a_1af3),
    (0x0b8c, 0x0000_0514), (0x0ca0, 0), (0x22ac, 0x42c8_0000), (0x22b0, 0x44a2_8000),
    (0x22b4, 0x0000_06c7), (0x22c8, 0x0000_0064), (0x2320, 0xff00_3f80), (0x234c, 0x3d20_045e),
    (0x235c, 0x41a7_70a4), (0x236c, 0x0000_0514), (0x2370, 0x0000_0514), (0x23b0, 0x0000_0514),
    (0x25c8, 0x0000_0020), (0x2810, 0x0514_0000), (0x2854, 0x0514_0000), (0x298c, 0x0004_0000),
    (0x2a88, 0x7148_0000), (0x2a90, 0x0064_0000), (0x2aa0, 0x0000_8f16), (0x2aa4, 0x0000_8f16),
    (0x2aa8, 0x0000_8f16), (0x2bd0, 0x0000_0514), (0x2bd4, 0x0000_0514), (0x2bdc, 0x470f_1600),
    (0x2be0, 0x0000_8f16), (0x2c14, 0x0000_0514), (0x2d60, 0x0000_0514), (0x2f08, 0x0000_000c),
    (0x2f0c, 0x0000_1388), (0x2f10, 0x0000_07d0), (0x2f14, 0x0000_1388), (0x2fb4, 0x0000_0514),
    (0x2fb8, 0x0000_0514), (0x2fc8, 0), (0x301c, 0x0000_04b0), (0x3020, 0x0000_0514),
    (0x3024, 0x0000_0514), (0x3030, 0x0000_0514), (0x3064, 0x0000_0514), (0x30ac, 0),
    (0x30b0, 0x42c8_0000), (0x30c0, 0xff00_3f80), (0x3d38, 0xff00_3f80), (0x64e0, 0x6730_5452),
    (0x6520, 1), (0x6c6c, 0x4336_6667), (0x6cac, 0x44e5_c000), (0x6cec, 0x42f0_0000),
];

/// J873 G18G Common26 Region-C overrides: idle policy 0 (managed via DevCtl), ADT tunables,
/// detailed TA/CL progress sampler (0x232 at +0x9ac), and raised compute progress limit
/// (1000 at +0x9a4, ~3.0 s vs default 250 / ~758 ms) so legitimate long compute dispatches
/// complete while real hangs still trip the host 2 s watchdog and firmware mode-2 recovery.
static J873_REGION_C_WORDS: [(usize, u32); 9] = [
    (0x0030, 0),
    (0x0088, 0x8f16),
    (0x008c, 1300),
    (0x0090, 1300),
    (0x009c, 1300),
    (0x07c8, 1500),
    (0x07e4, 0x3f4c_cccd),
    (0x09a4, 1000),
    (0x09ac, 0x0232),
];

const J873_MAX_POWER_MW: u32 = 0x8f16;

/// with HAL400 execution engine.
pub(crate) static M5_J873: M5Board = M5Board {
    board: "J873",
    id_variant: 2,
    num_dies: 1,
    clusters: 2,
    gpu_cores: 12,
    core_revision: (0x1b, 4),
    perf_state_count: 13,
    perf_tables: 1,
    perf_states: Some(&J873_GPU_PERF_STATES),
    aux_perf_states: None,
    min_parameter_buffer: 0x0018_0000,
    render_pool: (0x10_0000, 1 << 30),
    idle_standby_us: 1500,
    mcc_mask: Some(0x1),
    topology_words: None,
    operand: OPERAND_TWO_BY_SIX,
    page_tlbi: false,
    max_power_f32: 0x470f_1600,
    controller_words: &[],
    rel_freq: J873_PERF_RELATIVE_B,
    firmware_cross_waits: true,
    g17d_forms: false,
    j813_forms: true,
    hw_data_insert: false,
    /* hw_data+0x2724 = 0 selects firmware-owned KSMFE queue setup (no host KSMFE MMIO). */
    hw_words: &[
        (0x0fa8, 0x8000),
        (0x0fac, 0),
        (0x1044, 12),
        (0x2710, 0),
        (0x2720, 0),
        (0x2724, 0),
        (0x281e, 1),
    ],
    policy_words: J873_POLICY_WORDS,
    region_c_words: &J873_REGION_C_WORDS,
    rel_power: Some(&J873_RELATIVE_POWER),
    compute_channels: 1,
    loader_rows: None,
    loader_required: false,
    common26_graph: false,
    aon_ptd: true,
    secondary_kind: 0x0c,
    g17p_regs: false,
    default_render_resources: false,
};

const _: () = {
    let mut i = 0;
    while i < 14 {
        assert!(J716C_GPU_PERF_STATES[i].0 == M5_STATE_MHZ[i]);
        assert!(J775D_GPU_PERF_STATES[i].0 == M5_STATE_MHZ[i]);
        /* The SRAM rule both CS/AFR tables follow on each lane they have, which the loader
         * check applies; the M5 Max has one lane, the M5 Ultra two at the same frequencies. */
        let (mhz, core, sram) = J716C_AUX_PERF_STATES[i];
        assert!(sram[0] == aux_sram(core[0]) && core[1] == 0 && sram[1] == 0);
        let (ultra_mhz, core, sram) = J775D_AUX_PERF_STATES[i];
        assert!(ultra_mhz == mhz && core[1] != 0);
        assert!(sram[0] == aux_sram(core[0]) && sram[1] == aux_sram(core[1]));
        i += 1;
    }
    /* The M5 Ultra's curve is based at P3 (stock initdata.rs:4778-4780, 3056). */
    assert!(M5_J775D.rel_freq[3] == 0 && M5_J775D.rel_freq[4] != 0);
    assert!(M5_J775D.rel_freq[13] == 0x42c8_0000);
    assert!(M5_J775D.operand.bank == M5_J775D.gpu_cores as u64 * 0x1800);
    assert!(M5_J775D.min_parameter_buffer == (32 + 16 * M5_J775D.clusters) << 15);
    /* 16 MiB blocks over 16 GiB, capped by the ring addressing: a 0x3ff000-entry directory. */
    assert!(M5_J775D.block_bytes() == 0x100_0000 && M5_J775D.dir_entries() == 0x3f_f000);
    /* 100.0 at the top state, 0 at and below the floor. */
    assert!(M5_J714.rel_freq[13] == 0x42c8_0000 && M5_J714.rel_freq[1] == 0);
    assert!(M5_J714.rel_freq[14] == 0 && M5_J714.rel_freq[2] != 0);
    /* One compute operand bank holds 0x1800 bytes per core slot (stock hw/t6050.rs:431). */
    assert!(M5_J714.operand.bank == M5_J714.gpu_cores as u64 * 0x1800);
    assert!(M5_J716C.operand.bank == M5_J716C.gpu_cores as u64 * 0x1800);
    /* The minimum parameter buffer is `32 + 16 x clusters` pages of 32 KiB (stock
     * initdata.rs:3254, m5/target.rs `min_parameter_buffer_pages`). */
    assert!(M5_J714.min_parameter_buffer == (32 + 16 * M5_J714.clusters) << 15);
    assert!(M5_J716C.min_parameter_buffer == (32 + 16 * M5_J716C.clusters) << 15);
    /* The M5 Pro's pools: 4 MiB blocks over a 4 GiB inventory (an 8 MiB directory). */
    assert!(M5_J714.block_bytes() == 0x40_0000 && M5_J714.dir_entries() == 0x10_0000);
    assert!(M5_J716C.block_bytes() == 0x80_0000 && M5_J716C.dir_entries() == 0x20_0000);
    /* Both take other queues' waits in firmware (stock initdata.rs:3970-3982). */
    assert!(M5_J714.firmware_cross_waits && M5_J716C.firmware_cross_waits);
    assert!(!M5_J775D.firmware_cross_waits);
    /* At most `COMPUTE_CHANNELS_MAX` (stock g17/pairs.rs:37). */
    assert!(
        M5_J714.compute_channels == 3
            && M5_J716C.compute_channels == 1
            && M5_J775D.compute_channels == 1
            && M5_J700_26B123.compute_channels == 1
            && M5_J813.compute_channels == 1
            && M5_J704.compute_channels == 1
    );
    assert!(M5_J700_26B123.operand.bank == M5_J700_26B123.gpu_cores as u64 * 0x1800);
    assert!(M5_J700_26B123.block_bytes() == 0x10_0000 && M5_J700_26B123.dir_entries() == 0x4_0000);
    assert!(M5_J700_26B123.rel_freq[10] == 0x42c8_0000 && M5_J700_26B123.rel_freq[1] == 0);
    assert!(M5_J813.operand.bank == M5_J813.gpu_cores as u64 * 0x1800);
    assert!(M5_J813.min_parameter_buffer == (32 + 16 * M5_J813.clusters) << 15);
    assert!(M5_J813.block_bytes() == 0x20_0000 && M5_J813.dir_entries() == 0x8_0000);
    assert!(M5_J813.j813_forms && M5_J704.j813_forms && M5_J700_26B123.j813_forms && !M5_J714.j813_forms);
    assert!(M5_J813.perf_state_count == 12 && M5_J704.perf_state_count == 13);
    assert!(M5_J813.rel_freq[12] == 0x42c8_0000 && M5_J704.rel_freq[13] == 0x42c8_0000);
    assert!(M5_J813.firmware_cross_waits && M5_J704.firmware_cross_waits);
};

/// The boards of `CHIPS`' M5/M6/common-26B123 specs, in the order [`select_m5_board`] indexes them.
static M5_BOARDS: [&M5Board; 7] = [
    &M5_J714,
    &M5_J716C,
    &M5_J775D,
    &M5_J813,
    &M5_J704,
    &M5_J700_26B123,
    &M5_J873,
];
/// Index into `M5_BOARDS` of the probed GPU's board (stock `pool::select_render_pool` keeps the
/// probed board's pool geometry the same way). The J714 until a probe selects another.
static M5_BOARD: AtomicUsize = AtomicUsize::new(0);

/// The probed M5 GPU's board, whose pool geometry and operand layout the queue code uses.
#[inline]
pub(crate) fn m5_board() -> &'static M5Board {
    M5_BOARDS[M5_BOARD.load(Ordering::Relaxed).min(M5_BOARDS.len() - 1)]
}

/// Render pairs an M5 board of `clusters` clusters gives one queue: two from four clusters, one
/// below, as stock gives each owner (`pairs_for_clusters`, g17/pairs.rs:43-45; `RENDER_PAIRS_MAX`,
/// hw/t8140.rs:445).
pub(crate) const fn render_pairs_for_clusters(clusters: u32) -> usize {
    if clusters >= 4 {
        2
    } else {
        1
    }
}

/// The operand state of the M5 board with `clusters` clusters (stock `CoreLayout::
/// operand_state`), the M5 Pro's for any other count.
pub(crate) fn m5_operand(clusters: u32) -> M5Operand {
    M5_BOARDS
        .iter()
        .find(|b| !b.g17p_regs && b.clusters == clusters)
        .map_or(M5_J714.operand, |b| b.operand)
}

/// The operand state for a compute kick (`OPERAND_ONE_BY_SIX` on G17P silicon, otherwise the M5
/// board layout for `clusters`).
pub(crate) fn m5_operand_for(clusters: u32, g17p_regs: bool) -> M5Operand {
    if g17p_regs {
        M5_J700_26B123.operand
    } else {
        m5_operand(clusters)
    }
}

/// Make `spec`'s board the one [`m5_board`] returns. Called once, at probe, before any queue
/// exists.
pub(crate) fn select_m5_board(spec: &ChipSpec) {
    if let Some(board) = spec.m5 {
        if let Some(i) = M5_BOARDS.iter().position(|b| core::ptr::eq(*b, board)) {
            M5_BOARD.store(i, Ordering::Relaxed);
        }
    }
}

impl ChipSpec {
    const fn with_render_beside_long_compute(mut self) -> Self {
        self.render_beside_long_compute = true;
        self
    }

    pub(crate) const fn with_sleep_prepare(mut self, sram: SleepSram) -> Self {
        self.sleep_stop = SleepStop::Prepare;
        self.sleep_sram = Some(sram);
        self
    }

    /// Number of ASIDs (one per VM) available to clients.
    #[inline]
    pub(crate) const fn user_asid_count(&self) -> usize {
        (self.last_user_asid - self.first_user_asid + 1) as usize
    }

    /// Number of L1 page-table entries (`1 << (uat_ias_bits - L1_SHIFT)`):
    /// 8 on 39-bit IAS parts (G13/G14), 64 on 42-bit IAS parts (G15+).
    #[inline]
    pub(crate) const fn uat_l1_entries(&self) -> usize {
        1usize << (self.uat_ias_bits - crate::uat::L1_SHIFT)
    }

    /// Physical address mask for UAT descriptors (`(1 << uat_oas_bits) - PAGE_SIZE`).
    #[inline]
    pub(crate) const fn uat_pa_mask(&self) -> u64 {
        (1u64 << self.uat_oas_bits) - (PAGE_SIZE as u64)
    }

    /// Firmware MMIO register-map aperture base VA inside TTB1.
    #[inline]
    pub(crate) const fn fw_mmio_aperture_va(&self) -> u64 {
        self.ttb1_base + (crate::initdata::FW_MMIO_APERTURE_42BIT - TTB1_BASE_42BIT)
    }

    /// Firmware scratch SRAM base VA inside TTB1.
    #[inline]
    pub(crate) const fn fw_scratch_va(&self) -> u64 {
        self.ttb1_base + (crate::initdata::FW_SCRATCH_VA_42BIT - TTB1_BASE_42BIT)
    }

    #[inline]
    pub(crate) const fn has_flag(&self, f: u32) -> bool {
        (self.flags & f) != 0
    }

    #[inline]
    pub(crate) const fn is_classic(&self) -> bool {
        matches!(self.classic_abi, ClassicWireAbi::G15 | ClassicWireAbi::G16)
    }

    /// Whether the queues of a VM share one Classic compute pipe. Where the firmware runs one
    /// compute pipe per VM (`vm_compute_pipes`), work on a second pipe has to wait on the host
    /// until the first is empty; on one pipe the ring orders it (stock `choose_compute_pipe`,
    /// g16/engine.rs).
    #[inline]
    pub(crate) const fn shares_vm_compute_pipe(&self) -> bool {
        self.is_classic() && self.vm_compute_pipes == 1
    }

    #[inline]
    pub(crate) const fn is_tier3(&self) -> bool {
        matches!(self.classic_abi, ClassicWireAbi::Tier3)
    }

    /// Device-wide queue pool size for `FileQuota` and `GET_INFO.max_queues`.
    #[inline]
    pub(crate) const fn queue_pool(&self) -> u32 {
        if self.is_tier3() {
            TIER3_QUEUE_LIMIT
        } else {
            MAX_QUEUE_POOL
        }
    }

    /// User ASIDs share kernel TTB1 with published roots. Tier 3 also needs it
    /// for the Parameter Manager to reach the kernel GPU page and block lists.
    #[inline]
    pub(crate) const fn shares_kernel_ttb1(&self) -> bool {
        matches!(self.uat_mode, UatMode::PublishedRoots) || self.is_tier3()
    }

    #[inline]
    pub(crate) const fn is_classic_or_tier3(&self) -> bool {
        self.is_classic() || self.is_tier3()
    }

    /// Idle reclaim needs a drain check for every engine using the VM.
    #[inline]
    pub(crate) const fn private_heap(&self) -> bool {
        match self.cmd_abi {
            CmdAbi::Classic => self.is_classic_or_tier3(),
            CmdAbi::SksmHal200 | CmdAbi::SksmHal300 | CmdAbi::SksmHal400 => true,
        }
    }

    #[inline]
    pub(crate) const fn is_classic_g15(&self) -> bool {
        matches!(self.classic_abi, ClassicWireAbi::G15)
    }

    #[inline]
    pub(crate) const fn is_classic_g16(&self) -> bool {
        matches!(self.classic_abi, ClassicWireAbi::G16)
    }

    /// Whether the selected layout allows depth-only ZLS control bit 0.
    #[inline]
    pub(crate) const fn supports_zls_depth_only(&self) -> bool {
        self.has_flag(CHIP_F_ZLS_DEPTH_ONLY)
    }

    #[inline]
    pub(crate) const fn is_multicluster_host_block(&self) -> bool {
        matches!(self.host_block, HostBlockMode::MultiCluster3)
    }

    /// Whether the boot power policy lets the firmware power the GPU off while idle.
    #[inline]
    pub(crate) const fn idle_power_off(&self) -> bool {
        self.is_classic() && self.has_flag(CHIP_F_IDLE_POWER_OFF)
    }

    /// How the host keeps the GPU powered across a register access that faults while it is off.
    #[inline]
    pub(crate) const fn powered_access(&self) -> PoweredAccess {
        if !self.idle_power_off() {
            return PoweredAccess::Direct;
        }
        match self.classic_layout().handoff_powered {
            Some(offset) => PoweredAccess::HandoffByte(offset),
            None => PoweredAccess::AutoPmHold,
        }
    }

    #[inline]
    pub(crate) const fn classic_layout(&self) -> &'static ClassicLayout {
        match self.classic {
            Some(c) => c,
            None => &CLASSIC_LAYOUT_G16G,
        }
    }

    /// Whether Classic TX channels use the 8-byte inline ring-header layout
    /// (`TxLayout::RingHeader`: completion at +0x08, 8-byte producer header before submit ring
    /// records, `RTKIT_DB_DEVCTL_27_2` init doorbell, `RTKIT_DB_G15S_RECV` receive doorbell).
    /// Single-cluster Classic GPUs (`T8122` G15G and `T8132` G16G) use `TxLayout::StateBlock`.
    #[inline]
    pub(crate) const fn has_classic_ring_header_tx(&self) -> bool {
        self.classic_layout().tx_ring_header
    }

    #[inline]
    pub(crate) const fn classic_root_version(&self) -> u64 {
        self.classic_layout().root_version
    }

    #[inline]
    pub(crate) const fn classic_compute_preempt_bytes(&self) -> usize {
        self.classic_layout().compute_preempt_bytes
    }

    #[inline]
    pub(crate) const fn classic_compute_ctx_bytes(&self) -> usize {
        self.classic_layout().compute_ctx_bytes
    }

    #[inline]
    pub(crate) const fn classic_compute_seeds(&self) -> u32 {
        self.classic_layout().compute_seeds
    }

    #[inline]
    pub(crate) const fn classic_render_seeds(&self) -> u32 {
        self.classic_layout().render_seeds
    }

    #[inline]
    pub(crate) const fn classic_fs_uma_ptc(&self) -> u64 {
        self.classic_layout().fs_uma_ptc
    }

    /// Effective Classic multi-cluster vertex-clustering mode: negative parameter values (`-1`,
    /// default) select this GPU's qualified default (`1` when `CHIP_F_DEFAULT_VERTEX_CLUSTERING`
    /// is set, `0` otherwise), while non-negative values (`0..=3`) override it at boot or runtime.
    #[inline]
    pub(crate) const fn classic_vertex_clustering_mode(&self, param: i32) -> u32 {
        if param < 0 {
            if self.has_flag(CHIP_F_DEFAULT_VERTEX_CLUSTERING) { 1 } else { 0 }
        } else {
            param as u32
        }
    }

    /// Whether the GPU speaks the HAL300 / common 26B123 SKSM firmware protocol
    /// (`sched_tier == TIER_HAL300`): M5 parts and G17P on macOS 27.2 (26B123). Hardware
    /// register/pool/graph differences between M5 silicon and G17P silicon are carried by
    /// `M5Board` fields (`g17p_regs`, `j813_forms`, `common26_graph`).
    #[inline]
    pub(crate) const fn is_m5_family(&self) -> bool {
        self.sched_tier == TIER_HAL300
    }

    /// Whether the driver lowers the firmware's performance effort for work nobody waits for.
    /// Not on G17P: at effort 0 its firmware takes loaded work down to the base state, where
    /// concurrent geometry and tessellation work stalled until the firmware restarted the GPU.
    #[inline]
    pub(crate) const fn has_demand_effort(&self) -> bool {
        self.is_m5_family() && !self.is_g17p_silicon()
    }

    /// Whether the GPU runs on G17P (HAL200) silicon under the common 26B123 firmware protocol.
    #[inline]
    pub(crate) const fn is_g17p_silicon(&self) -> bool {
        match self.m5 {
            Some(board) => board.g17p_regs,
            None => false,
        }
    }

    /// Whether the GPU exposes the M5 Region C host power budget and shared power-policy
    /// primary limiter for the host thermal governor (real M5/G18G silicon, excluding G17P
    /// silicon running the common 26B123 graph).
    #[inline]
    pub(crate) const fn has_m5_thermal_governor(&self) -> bool {
        self.is_m5_family() && !self.is_g17p_silicon()
    }

    /// Whether the M5 shared power-policy block carries the GPU power draw word at
    /// `M5_POLICY_GPU_POWER` (`0xad4`, multi-cluster M5 Pro/Max/Ultra only; single-cluster
    /// common26 policy layouts omit it).
    #[inline]
    pub(crate) const fn has_m5_policy_gpu_power(&self) -> bool {
        self.has_m5_thermal_governor() && !self.is_j813_forms()
    }

    /// Whether the GPU uses the J813 / Common 26B123 mailbox-only SKSM wire forms.
    #[inline]
    pub(crate) const fn is_j813_forms(&self) -> bool {
        match self.m5 {
            Some(board) => board.j813_forms,
            None => false,
        }
    }

    /// Whether the GPU uses the single-cluster common 26B123 InitData graph.
    #[inline]
    pub(crate) const fn is_common26_graph(&self) -> bool {
        match self.m5 {
            Some(board) => board.common26_graph,
            None => false,
        }
    }

        #[inline]
    pub(crate) const fn is_hal400(&self) -> bool {
        self.hal_gen >= 400
    }

    /// Whether the GPU runs the single-ASC SKSM 26B123 (`V25F84`/`V25G83`) firmware protocol
    /// (M4 Pro T6040 on macOS 27.2).
    #[inline]
    pub(crate) const fn is_sksm_v26b123(&self) -> bool {
        self.has_flag(CHIP_F_SKSM_V26B123)
    }

    /// Whether SKSM render targets carry the multi-cluster GTP tiler parameter slices
    /// (`gtp[1,2,4,5,6,7]`) after the TPC: multi-cluster M5 HAL300 (T6050), HAL400 (T8152),
    /// and T604x `V25G83`.
    #[inline]
    pub(crate) const fn has_sksm_gtp_slices(&self) -> bool {
        (self.is_m5_family() && !self.is_j813_forms()) || self.is_hal400() || self.is_sksm_v26b123()
    }

    /// Whether cross-queue compute firmware waits require DRM_AURORA_COMPUTE_VISIBLE_COMPLETION
    /// (the M5 boards that take firmware cross-queue waits; g17/runtime/backend.rs:184-186).
    pub(crate) fn compute_visible_completion(&self) -> bool {
        self.m5.is_some_and(|board| board.firmware_cross_waits)
    }

    /// Whether renders participate in cross-queue firmware waits (both exporting fragment
    /// sources and adopting cross-queue waits in TA KickEntry; M5 boards and chips with
    /// `CHIP_F_RENDER_CROSS_WAITS`, g17/runtime/backend.rs:187-203).
    pub(crate) fn firmware_render_cross_waits(&self) -> bool {
        self.m5.is_some_and(|board| board.firmware_cross_waits)
            || self.has_flag(CHIP_F_RENDER_CROSS_WAITS)
    }

    /// Whether a compute kick waits in firmware for other queues' kicks of its VM (`FwWaits`):
    /// Classic 27.2 (G15/G16), G17P HAL200 (compute-to-compute, without M5's visible-completion
    /// requirement), and the M5 boards that do so in stock (`M5Board::firmware_cross_waits`;
    /// g17/runtime/backend.rs:181-186).
    pub(crate) fn firmware_cross_waits(&self) -> bool {
        if self.is_classic_or_tier3() {
            return self.is_classic();
        }
        self.m5.is_none_or(|board| board.firmware_cross_waits)
    }

    /// Firmware compute queues one command queue may spread its compute over: the board's on M5
    /// (`M5Board::compute_channels`), one elsewhere, as stock takes it for each queue
    /// (`compute_channels_per_owner`, g17/pairs.rs:69-92).
    pub(crate) fn compute_channels(&self) -> usize {
        self.m5.map_or(1, |board| usize::from(board.compute_channels))
    }

    /// Select the large parameter buffer profile shared by the four-cluster graphs.
    pub(crate) fn wide_pb(&self, clusters: u32, cores: u32) -> bool {
        self.is_sksm_v26b123() && clusters >= 4 && cores <= 32
    }

    /// A physical second pair needs both the firmware wait path and attachment
    /// tracking. Keep the capability off until the complete graph is qualified.
    pub(crate) fn queue_render_pairs(&self, clusters: u32, cores: u32) -> usize {
        if self.cmd_abi == CmdAbi::SksmHal200 && self.firmware_render_cross_waits()
            && self.has_flag(CHIP_F_RENDER_ATTACHMENTS) && self.wide_pb(clusters, cores)
            && cores == 32 && clusters == 4 {
            2
        } else {
            self.render_pairs()
        }
    }

    /// Render pairs one command queue may run its renders on: its M5 board's
    /// (`render_pairs_for_clusters`), one elsewhere.
    pub(crate) fn render_pairs(&self) -> usize {
        self.m5.map_or(1, |board| render_pairs_for_clusters(board.clusters))
    }
}

const TIER_CLASSIC: u32 = uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_CLASSIC;
const TIER_HAL200: u32 = uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL200;
const TIER_HAL300: u32 = uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL300;

/* Declarative SoC MMIO register-map profiles (SGX-relative entries use live DT sgx.phys) */
#[allow(clippy::too_many_arguments)]
const fn w(
    slot: u8,
    instances: u8,
    rw: bool,
    sgx_rel: bool,
    phys_or_off: u64,
    elem_size: u32,
    stride: u32,
    tag: u32,
) -> MmioWin {
    MmioWin {
        slot,
        instances,
        rw,
        sgx_rel,
        phys_or_off,
        elem_size,
        stride,
        tag,
        insts: &[],
    }
}

/* T8122 (G15G, M3) 26B123 register windows (`G15G_LOADERS` at `slots_26b123()`). */
static MMIO_G15G_WINS: [MmioWin; 16] = [
    w(0, 1, true, false, 0x2_d101_4000, 0x04000, 0, 0),
    w(3, 2, true, false, 0x2_201c_4000, 0x18000, 0x2000000, 0),
    w(9, 1, true, false, 0x2_d03d_0000, 0x01000, 0, 0),
    w(10, 1, false, false, 0x2_d03c_0000, 0x02000, 0, 0),
    w(12, 1, true, false, 0x3_1145_c000, 0x04000, 0, 0),
    w(14, 1, false, false, 0x2_d028_0000, 0x08000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x20000, 0, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(32, 1, true, true, 0x00d0_d000, 0x01000, 0, 0x00d0_d000),
    w(33, 1, true, true, 0x00d5_0000, 0x08000, 0, 0x00d5_0000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(36, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(37, 1, true, true, 0x00d6_0000, 0x08000, 0, 0x00d6_0000),
    w(40, 1, true, true, 0x00e0_0000, 0x04000, 0, 0x00e0_0000),
    w(44, 1, true, true, 0x00e0_8000, 0x08000, 0, 0),
    w(45, 1, true, true, 0x00e1_c000, 0x04000, 0, 0x00e1_c000),
];
static MMIO_PROFILE_G15G: MmioProfile = MmioProfile {
    windows: &MMIO_G15G_WINS,
    max_slots: 60,
    force_rw_pte: false,
    empty_rw_mask: (1u64 << 2)
        | (7u64 << 5)
        | (1u64 << 35)
        | (3u64 << 38)
        | (3u64 << 42)
        | (7u64 << 46),
};

static MMIO_G15X_WINS: [MmioWin; 23] = [
    w(0, 1, true, false, 0x3_5101_4000, 0x04000, 0, 0),
    w(1, 1, false, false, 0x3_502b_c000, 0x04000, 0, 0),
    w(3, 2, true, false, 0x2_201c_4000, 0x18000, 0x2000000, 0),
    w(4, 1, false, false, 0x3_5104_c000, 0x04000, 0, 0),
    w(9, 1, true, false, 0x3_503d_0000, 0x04000, 0, 0),
    w(10, 1, false, false, 0x3_503c_0000, 0x04000, 0, 0),
    w(11, 1, true, false, 0x3_503d_8000, 0x04000, 0, 0),
    w(12, 1, true, false, 0x3_0945_c000, 0x04000, 0, 0),
    w(14, 1, false, false, 0x3_5028_0000, 0x08000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x20000, 0, 0),
    w(20, 1, true, true, 0x0300_0000, 0x400000, 0, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(33, 1, true, true, 0x00d5_0000, 0x08000, 0, 0x00d5_0000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(36, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(37, 1, true, true, 0x00d6_0000, 0x20000, 0, 0x00d6_0000),
    w(38, 1, true, true, 0x00d4_4000, 0x04000, 0, 0x00d4_4000),
    w(39, 1, true, true, 0x00d4_c000, 0x00200, 0, 0x00d4_c000),
    w(40, 1, true, true, 0x00e0_0000, 0x04000, 0, 0x00e0_0000),
    w(42, 1, true, true, 0x00e4_0000, 0x04000, 0, 0x00e4_0000),
    w(44, 1, true, true, 0x00e0_8000, 0x08000, 0, 0),
    w(45, 1, true, true, 0x00e5_c000, 0x04000, 0, 0x00e5_c000),
    w(48, 1, true, true, 0x00e6_0000, 0x00050, 0, 0x00e6_0000),
];
static MMIO_PROFILE_G15X: MmioProfile = MmioProfile {
    windows: &MMIO_G15X_WINS,
    max_slots: 60,
    force_rw_pte: false,
    empty_rw_mask: (1u64 << 2)
        | (0xfu64 << 5)
        | (7u64 << 25)
        | (1u64 << 32)
        | (1u64 << 35)
        | (1u64 << 43)
        | (3u64 << 46)
        | (0xfu64 << 52)
        | (1u64 << 58),
};

/* T6031 / G15C (M3 Max, 26B123): 14 fixed/per-SoC windows + 8 memory-cache banks (slot 3)
 * + AFR clock generator (slot 18) + AXI2AF (slot 22) + Fender SGX-relative blocks
 * (stock `g16/fw/initdata.rs::G15C_LOADERS`, `slots_g15c()`). */
static MMIO_G15C_WINS: [MmioWin; 24] = [
    w(0, 1, true, false, 0x2_9241_4000, 0x04000, 0, 0),
    w(1, 1, false, false, 0x2_9044_4000, 0x04000, 0, 0),
    w(3, 8, true, false, 0x2_201c_4000, 0x18000, 0x2000000, 0),
    w(4, 1, false, false, 0x2_9244_c000, 0x04000, 0, 0),
    w(9, 1, true, false, 0x2_903d_0000, 0x04000, 0, 0),
    w(10, 1, false, false, 0x2_903c_0000, 0x04000, 0, 0),
    w(11, 1, true, false, 0x2_903d_8000, 0x04000, 0, 0),
    w(12, 1, true, false, 0x3_c945_c000, 0x04000, 0, 0),
    w(14, 1, false, false, 0x2_9040_0000, 0x08000, 0, 0),
    w(15, 1, false, false, 0x2_a4dc_0000, 0x24000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x20000, 0, 0),
    w(18, 1, true, true, 0x00eb_4000, 0x04000, 0, 0),
    w(22, 1, true, true, 0x0100_0000, 0x08000, 0, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(33, 1, true, true, 0x00d5_0000, 0x08000, 0, 0x00d5_0000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(36, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(37, 1, true, true, 0x00d6_0000, 0x20000, 0, 0x00d6_0000),
    w(38, 1, true, true, 0x00d4_4000, 0x04000, 0, 0x00d4_4000),
    w(39, 1, true, true, 0x00d4_c000, 0x00200, 0, 0x00d4_c000),
    w(40, 1, true, true, 0x00e0_0000, 0x04000, 0, 0x00e0_0000),
    w(42, 1, true, true, 0x00e4_0000, 0x04000, 0, 0x00e4_0000),
    w(44, 1, true, true, 0x00e0_8000, 0x08000, 0, 0),
    w(45, 1, true, true, 0x00e1_c000, 0x04000, 0, 0x00e1_c000),
];
static MMIO_PROFILE_G15C: MmioProfile = MmioProfile {
    windows: &MMIO_G15C_WINS,
    max_slots: 60,
    force_rw_pte: false,
    empty_rw_mask: MMIO_PROFILE_G15X.empty_rw_mask | (1u64 << 20) | (1u64 << 48),
};

/* T6034 / six-channel G15C (M3 Max 30-core, 26B123): identical to T6031 except slot 3 maps
 * six contiguous memory-cache banks instead of eight (`G15C_26B123_SIX_MCC`). */
static MMIO_G15C_6MCC_WINS: [MmioWin; 24] = {
    let mut wins = MMIO_G15C_WINS;
    wins[2] = w(3, 6, true, false, 0x2_201c_4000, 0x18000, 0x2000000, 0);
    wins
};
static MMIO_PROFILE_G15C_6MCC: MmioProfile = MmioProfile {
    windows: &MMIO_G15C_6MCC_WINS,
    ..MMIO_PROFILE_G15C
};

/* T6032 / G15D (M3 Ultra, two dies, 26B123): G15C windows with dual-die temperature sensors
 * (slot 1), 8+8 memory-cache banks (slot 3), die-1 ANE doorbell (slot 13), and dual-die AFR
 * clock generator (slot 18) spaced by the +0x20_0000_0000 die stride. */
const G15D_TEMP_SENSOR_INSTS: [u64; 2] = [0x2_9044_4000, 0x22_9044_4000];
const G15D_MCC_INSTS: [u64; 16] = [
    0x2_201c_4000,
    0x2_221c_4000,
    0x2_241c_4000,
    0x2_261c_4000,
    0x2_281c_4000,
    0x2_2a1c_4000,
    0x2_2c1c_4000,
    0x2_2e1c_4000,
    0x22_201c_4000,
    0x22_221c_4000,
    0x22_241c_4000,
    0x22_261c_4000,
    0x22_281c_4000,
    0x22_2a1c_4000,
    0x22_2c1c_4000,
    0x22_2e1c_4000,
];
const G15D_AFR_CLKGEN_INSTS: [u64; 2] = [0x00eb_4000, 0x20_00eb_4000];
static MMIO_G15D_WINS: [MmioWin; 25] = [
    w(0, 1, true, false, 0x2_9241_4000, 0x04000, 0, 0),
    wi(1, false, false, &G15D_TEMP_SENSOR_INSTS, 0x04000, 0),
    wi(3, true, false, &G15D_MCC_INSTS, 0x18000, 0),
    w(4, 1, false, false, 0x2_9244_c000, 0x04000, 0, 0),
    w(9, 1, true, false, 0x2_903d_0000, 0x04000, 0, 0),
    w(10, 1, false, false, 0x2_903c_0000, 0x04000, 0, 0),
    w(11, 1, true, false, 0x2_903d_8000, 0x04000, 0, 0),
    w(12, 1, true, false, 0x3_c945_c000, 0x04000, 0, 0),
    w(13, 1, true, false, 0x23_c945_c000, 0x04000, 0, 0),
    w(14, 1, false, false, 0x2_9040_0000, 0x08000, 0, 0),
    w(15, 1, false, false, 0x2_a4dc_0000, 0x24000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x20000, 0, 0),
    wi(18, true, true, &G15D_AFR_CLKGEN_INSTS, 0x04000, 0),
    w(22, 1, true, true, 0x0100_0000, 0x08000, 0, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(33, 1, true, true, 0x00d5_0000, 0x08000, 0, 0x00d5_0000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(36, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(37, 1, true, true, 0x00d6_0000, 0x20000, 0, 0x00d6_0000),
    w(38, 1, true, true, 0x00d4_4000, 0x04000, 0, 0x00d4_4000),
    w(39, 1, true, true, 0x00d4_c000, 0x00200, 0, 0x00d4_c000),
    w(40, 1, true, true, 0x00e0_0000, 0x04000, 0, 0x00e0_0000),
    w(42, 1, true, true, 0x00e4_0000, 0x04000, 0, 0x00e4_0000),
    w(44, 1, true, true, 0x00e0_8000, 0x08000, 0, 0),
    w(45, 1, true, true, 0x00e1_c000, 0x04000, 0, 0x00e1_c000),
];
static MMIO_PROFILE_G15D: MmioProfile = MmioProfile {
    windows: &MMIO_G15D_WINS,
    ..MMIO_PROFILE_G15C
};

static MMIO_G16G_WINS: [MmioWin; 18] = [
    w(0, 1, true, false, 0x3_8101_4000, 0x04000, 0, 0),
    w(3, 2, true, false, 0x2_201c_4000, 0x18000, 0x2000000, 0),
    w(9, 1, true, false, 0x3_803d_0000, 0x01000, 0, 0),
    w(10, 1, false, false, 0x3_803c_0000, 0x02000, 0, 0),
    w(12, 1, true, false, 0x5_0165_c000, 0x04000, 0, 0),
    w(14, 1, false, false, 0x3_8028_0000, 0x08000, 0, 0),
    w(15, 1, false, false, 0x3_8c84_0000, 0x24000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x20000, 0, 0),
    w(22, 1, true, true, 0x0100_0000, 0x08000, 0, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(32, 1, true, true, 0x00d0_d000, 0x01000, 0, 0x00d0_d000),
    w(33, 1, true, true, 0x00d5_8000, 0x08000, 0, 0x00d5_8000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(36, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(37, 1, true, true, 0x00d6_0000, 0x08000, 0, 0x00d6_0000),
    w(44, 1, true, true, 0x00e0_8000, 0x08000, 0, 0),
    w(45, 1, true, true, 0x00e1_c000, 0x04000, 0, 0x00e1_c000),
    w(46, 1, true, true, 0x00e1_f800, 0x04000, 0, 0),
];
static MMIO_PROFILE_G16G: MmioProfile = MmioProfile {
    windows: &MMIO_G16G_WINS,
    max_slots: 60,
    force_rw_pte: false,
    empty_rw_mask: 0,
};

const fn v26b123_mmio_wins(src: &[v::V26b123Window; 25]) -> [MmioWin; 25] {
    let mut wins = [w(0, 0, false, false, 0, 0, 0, 0); 25];
    let mut i = 0;
    while i < wins.len() {
        let r = &src[i];
        let rel = r.sgx_rel && !matches!(r.slot, 20 | 22);
        let base = if rel { v::T6040_DEFAULT_SGX_PHYS } else { 0 };
        wins[i] = w(
            r.slot as u8,
            r.instances as u8,
            r.flags == 2,
            rel,
            r.phys - base,
            r.size,
            r.phys_stride as u32,
            r.tag as u32,
        );
        i += 1;
    }
    wins
}

/* Use the firmware window table, retaining fixed physical addresses for slots 20 and 22
 * in the driver's MMIO profile. */
static MMIO_G16S_WINS: [MmioWin; 25] = v26b123_mmio_wins(&v::T6040_REGISTER_WINDOWS);
static MMIO_PROFILE_G16S: MmioProfile = MmioProfile {
    windows: &MMIO_G16S_WINS,
    max_slots: 60,
    force_rw_pte: false,
    empty_rw_mask: 0,
};

static AON_PTD_G16S: [[u32; 3]; 3] = [
    [0x6730_5452, 0x006b_0001, 0x0000_1401], /* g0TR */
    [0x6731_5452, 0x00b5_0001, 0x0000_1401], /* g1TR */
    [0x7230_5452, 0x00c1_0001, 0x0000_1401], /* r0TR */
];

static MMIO_G16C_WINS: [MmioWin; 25] = v26b123_mmio_wins(&v::T6041_REGISTER_WINDOWS);
static MMIO_PROFILE_G16C: MmioProfile = MmioProfile {
    windows: &MMIO_G16C_WINS,
    max_slots: 60,
    force_rw_pte: false,
    empty_rw_mask: 0,
};

static AON_PTD_G16C: [[u32; 3]; 5] = [
    [0x6730_5452, 0x00c2_0001, 0x0000_1401], /* g0TR */
    [0x6731_5452, 0x0097_0001, 0x0000_1401], /* g1TR */
    [0x6732_5452, 0x0092_0001, 0x0000_1401], /* g2TR */
    [0x6733_5452, 0x00c7_0001, 0x0000_1401], /* g3TR */
    [0x7230_5452, 0x012c_0001, 0x0000_1401], /* r0TR */
];

static MMIO_G17P_WINS: [MmioWin; 18] = [
    w(0, 1, true, false, 0x3_0101_4000, 0x04000, 0, 0),
    w(3, 1, true, false, 0x2_2010_4000, 0x18000, 0, 0),
    w(9, 1, true, false, 0x3_003d_0000, 0x01000, 0, 0),
    w(10, 1, false, false, 0x3_003c_0000, 0x02000, 0, 0),
    w(12, 1, true, false, 0x4_0165_c000, 0x04000, 0, 0),
    w(14, 1, false, false, 0x3_0028_0000, 0x08000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x21400, 0, 0),
    w(22, 1, true, true, 0x0100_0000, 0x08000, 0, 0),
    w(26, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(27, 1, true, true, 0x00d0_d000, 0x01000, 0, 0x00d0_d000),
    w(28, 1, true, true, 0x00d5_8000, 0x08000, 0, 0x00d5_8000),
    w(29, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(31, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(32, 1, true, true, 0x00d6_0000, 0x04000, 0, 0x00d6_0000),
    w(35, 1, true, true, 0x00e0_0000, 0x04000, 0, 0x00e0_0000),
    w(39, 1, true, true, 0x00e0_8000, 0x08000, 0, 0),
    w(40, 1, true, true, 0x00e1_c000, 0x04000, 0, 0x00e1_c000),
    w(41, 1, true, true, 0x00e1_f800, 0x04000, 0, 0),
];
static MMIO_PROFILE_G17P: MmioProfile = MmioProfile {
    windows: &MMIO_G17P_WINS,
    max_slots: 53,
    force_rw_pte: true,
    empty_rw_mask: (1u64 << 2)
        | (0xfu64 << 5)
        | (1u64 << 30)
        | (3u64 << 33)
        | (3u64 << 37)
        | (3u64 << 42)
        | (0xfu64 << 46)
        | (1u64 << 52),
};

/// J700's register windows in the 60-slot common 26B123 register map: slots below 26 keep their
/// 25G83 indices and slots 26..=41 shift up by 5 to 31..=46 (stock `J700_REGISTER_WINDOWS`).
static MMIO_G17P_26B123_WINS: [MmioWin; 18] = [
    w(0, 1, true, false, 0x3_0101_4000, 0x04000, 0, 0),
    w(3, 1, true, false, 0x2_2010_4000, 0x18000, 0, 0),
    w(9, 1, true, false, 0x3_003d_0000, 0x01000, 0, 0),
    w(10, 1, false, false, 0x3_003c_0000, 0x02000, 0, 0),
    w(12, 1, true, false, 0x4_0165_c000, 0x04000, 0, 0),
    w(14, 1, false, false, 0x3_0028_0000, 0x08000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x21400, 0, 0),
    w(22, 1, true, true, 0x0100_0000, 0x08000, 0, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(32, 1, true, true, 0x00d0_d000, 0x01000, 0, 0x00d0_d000),
    w(33, 1, true, true, 0x00d5_8000, 0x08000, 0, 0x00d5_8000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(36, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(37, 1, true, true, 0x00d6_0000, 0x04000, 0, 0x00d6_0000),
    w(40, 1, true, true, 0x00e0_0000, 0x04000, 0, 0x00e0_0000),
    w(44, 1, true, true, 0x00e0_8000, 0x08000, 0, 0),
    w(45, 1, true, true, 0x00e1_c000, 0x04000, 0, 0x00e1_c000),
    w(46, 1, true, true, 0x00e1_f800, 0x04000, 0, 0),
];
static MMIO_PROFILE_G17P_26B123: MmioProfile = MmioProfile {
    windows: &MMIO_G17P_26B123_WINS,
    max_slots: 60,
    force_rw_pte: true,
    empty_rw_mask: (1u64 << 2)
        | (0xfu64 << 5)
        | (0x7u64 << 25)
        | (1u64 << 35)
        | (3u64 << 38)
        | (3u64 << 42)
        | (3u64 << 47)
        | (0xfu64 << 52)
        | (1u64 << 58),
};

static MMIO_G17S_WINS: [MmioWin; 30] = [
    w(0, 1, true, false, 0x2_8041_4000, 0x04000, 0, 0),
    w(3, 4, true, false, 0x22_2010_4000, 0x18000, 0x200_0000, 0),
    w(4, 1, false, false, 0x2_8046_8000, 0x04000, 0, 0),
    w(9, 1, true, false, 0x2_8425_0000, 0x04000, 0, 0),
    w(10, 1, false, false, 0x2_8424_0000, 0x04000, 0, 0),
    w(11, 1, true, false, 0x2_8425_8000, 0x04000, 0, 0),
    w(12, 1, true, false, 0x5_0965_c000, 0x04000, 0, 0),
    w(14, 1, false, false, 0x23_8030_0000, 0x08000, 0, 0),
    w(15, 1, true, false, 0x2_8cdc_0000, 0x24000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x21500, 0, 0),
    w(18, 1, true, true, 0x00eb_4000, 0x04000, 0, 0),
    w(20, 2, true, true, 0x0300_0000, 0x40000, 0x200000, 0),
    w(22, 1, true, true, 0x0100_0000, 0x08000, 0, 0),
    w(23, 1, true, true, 0x00f0_0000, 0x10000, 0, 0),
    w(24, 2, true, true, 0x00ec_0000, 0x10000, 0x010000, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(33, 1, true, true, 0x00d5_0000, 0x10000, 0, 0x00d5_0000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(36, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(37, 1, true, true, 0x00d6_0000, 0x20000, 0, 0x00d6_0000),
    w(38, 1, true, true, 0x00d4_4000, 0x04000, 0, 0x00d4_4000),
    w(39, 1, true, true, 0x00d4_c000, 0x00200, 0, 0x00d4_c000),
    w(40, 1, true, true, 0x00e0_0000, 0x04000, 0, 0x00e0_0000),
    w(42, 1, true, true, 0x00e4_0000, 0x04000, 0, 0x00e4_0000),
    w(44, 2, true, true, 0x00e0_8000, 0x08000, 0x008000, 0),
    w(46, 1, true, true, 0x00e3_3800, 0x04000, 0, 0),
    w(48, 1, true, true, 0x00e6_0000, 0x00058, 0, 0x00e6_0000),
    w(52, 1, true, true, 0x00e4_8000, 0x08000, 0, 0),
    w(53, 1, true, true, 0x0002_3d00, 0x00200, 0, 0x0002_3d00),
    w(58, 1, true, true, 0x00e7_3800, 0x04000, 0, 0),
];
static MMIO_PROFILE_G17S: MmioProfile = MmioProfile {
    windows: &MMIO_G17S_WINS,
    max_slots: 60,
    force_rw_pte: true,
    empty_rw_mask: 0,
};

/// J714's windows with all eight AMCCs in slot 3 and four instances, one per cluster, in slots
/// 20 and 24, where J714 has two at the same stride (stock `g17/fw/m5/initdata.rs:3856`
/// `J716C_REGISTER_WINDOW_SPECS`).
static MMIO_G17C_WINS: [MmioWin; 30] = {
    let mut wins = MMIO_G17S_WINS;
    assert!(wins[1].slot == 3 && wins[11].slot == 20 && wins[14].slot == 24);
    wins[1].instances = 8;
    wins[11].instances = 4;
    wins[14].instances = 4;
    wins
};
static MMIO_PROFILE_G17C: MmioProfile = MmioProfile {
    windows: &MMIO_G17C_WINS,
    max_slots: 60,
    force_rw_pte: true,
    empty_rw_mask: 0,
};

/// A window whose instances sit at `insts` (SGX offsets where `sgx_rel`).
const fn wi(
    slot: u8,
    rw: bool,
    sgx_rel: bool,
    insts: &'static [u64],
    elem_size: u32,
    tag: u32,
) -> MmioWin {
    MmioWin {
        slot,
        instances: insts.len() as u8,
        rw,
        sgx_rel,
        phys_or_off: insts[0],
        elem_size,
        stride: 0,
        tag,
        insts,
    }
}

/// The second die's offset from the first's, for windows of both.
const DIE1: u64 = 0x40_0000_0000;

/// J775D: the explicit instances of both dies, in device-VA order (stock
/// `g17/fw/m5/initdata.rs:3884` `J775D_REGISTER_WINDOWS`); GPU blocks as SGX offsets.
#[rustfmt::skip]
static MMIO_G17D_WINS: [MmioWin; 32] = [
    w(0, 1, true, false, 0x2_8041_4000, 0x04000, 0, 0),
    wi(3, true, false, &[0x22_2010_4000, 0x22_2210_4000, 0x22_2410_4000, 0x22_2610_4000,
        0x22_2810_4000, 0x22_2a10_4000, 0x22_2c10_4000, 0x22_2e10_4000], 0x18000, 0),
    w(4, 1, false, false, 0x2_8046_8000, 0x04000, 0, 0),
    w(9, 1, true, false, 0x2_8425_0000, 0x04000, 0, 0),
    w(10, 1, false, false, 0x2_8424_0000, 0x04000, 0, 0),
    w(11, 1, true, false, 0x2_8425_8000, 0x04000, 0, 0),
    w(12, 1, true, false, 0x5_0965_c000, 0x04000, 0, 0),
    w(13, 1, true, false, 0x45_0965_c000, 0x04000, 0, 0),
    w(14, 1, false, false, 0x23_8030_0000, 0x08000, 0, 0),
    w(15, 1, true, false, 0x2_8cdc_0000, 0x24000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x21500, 0, 0),
    wi(18, true, true, &[0xeb_4000, 0xeb_4000 + DIE1], 0x4000, 0),
    wi(20, true, true, &[0x300_0000, 0x320_0000, 0x340_0000, 0x360_0000, 0x380_0000,
        0x3a0_0000, 0x3c0_0000, 0x3e0_0000, 0x35a_8000, 0x37a_8000, 0x3da_8000, 0x3fa_8000],
        0x40000, 0),
    w(22, 1, true, true, 0x0100_0000, 0x08000, 0, 0),
    wi(23, true, true, &[0xf0_0000, 0xf0_0000 + DIE1], 0x10000, 0),
    wi(24, true, true, &[0xec_0000, 0xed_0000, 0xee_0000, 0xef_0000, 0xec_0000 + DIE1,
        0xed_0000 + DIE1, 0xee_0000 + DIE1, 0xef_0000 + DIE1], 0x10000, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(33, 1, true, true, 0x00d5_0000, 0x10000, 0, 0x00d5_0000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(36, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(37, 1, true, true, 0x00d6_0000, 0x20000, 0, 0x00d6_0000),
    w(38, 1, true, true, 0x00d4_4000, 0x04000, 0, 0x00d4_4000),
    w(39, 1, true, true, 0x00d4_c000, 0x00200, 0, 0x00d4_c000),
    w(40, 1, true, true, 0x00e0_0000, 0x04000, 0, 0x00e0_0000),
    w(42, 1, true, true, 0x00e4_0000, 0x04000, 0, 0x00e4_0000),
    w(44, 2, true, true, 0x00e0_8000, 0x08000, 0x008000, 0),
    w(46, 1, true, true, 0x00e3_3800, 0x04000, 0, 0),
    w(48, 1, true, true, 0x00e6_0000, 0x00058, 0, 0x00e6_0000),
    w(52, 1, true, true, 0x00e4_8000, 0x08000, 0, 0),
    w(53, 1, true, true, 0x0002_3d00, 0x00200, 0, 0x0002_3d00),
    w(58, 1, true, true, 0x00e7_3800, 0x04000, 0, 0),
    wi(59, true, true, &[0x358_0000, 0x378_0000, 0x3d8_0000, 0x3f8_0000], 0x60000, 0),
];
static MMIO_PROFILE_G17D: MmioProfile = MmioProfile {
    windows: &MMIO_G17D_WINS,
    max_slots: 60,
    force_rw_pte: true,
    empty_rw_mask: 0,
};

/// T8142 (J813/J704) register windows (stock `g17/fw/m5/initdata.rs:4139` `J813_REGISTER_WINDOWS`).
#[rustfmt::skip]
static MMIO_G17G_WINS: [MmioWin; 22] = [
    w(0, 1, true, false, 0x3_8101_4000, 0x04000, 0, 0),
    w(3, 1, true, false, 0x2_2010_4000, 0x18000, 0, 0),
    w(8, 1, true, false, 0x3_a135_0000, 0x04000, 0, 0),
    w(9, 1, true, false, 0x3_803d_0000, 0x04000, 0, 0),
    w(10, 1, false, false, 0x3_803c_0000, 0x04000, 0, 0),
    w(12, 1, true, false, 0x4_2165_c000, 0x04000, 0, 0),
    w(14, 1, false, false, 0x3_8028_0000, 0x08000, 0, 0),
    w(15, 1, true, false, 0x3_8c84_0000, 0x24000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x21400, 0, 0),
    w(22, 1, true, true, 0x0100_0000, 0x08000, 0, 0),
    w(24, 1, true, true, 0x00ec_0000, 0x10000, 0, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(32, 1, true, true, 0x00d0_d000, 0x01000, 0, 0x00d0_d000),
    w(33, 1, true, true, 0x00d5_0000, 0x10000, 0, 0x00d5_0000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(36, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(37, 1, true, true, 0x00d6_0000, 0x08000, 0, 0x00d6_0000),
    w(40, 1, true, true, 0x00e0_0000, 0x04000, 0, 0x00e0_0000),
    w(44, 2, true, true, 0x00e0_8000, 0x08000, 0x008000, 0),
    w(46, 1, true, true, 0x00e3_3800, 0x04000, 0, 0),
    w(47, 1, true, true, 0x00e3_5000, 0x04000, 0, 0),
    w(56, 1, false, true, 0x0001_4400, 0x00400, 0, 0x0001_4400),
];
static MMIO_PROFILE_G17G: MmioProfile = MmioProfile {
    windows: &MMIO_G17G_WINS,
    max_slots: 60,
    force_rw_pte: true,
    /* Unused slots with flag 2 in stock `J813_HW_REGISTER_SLOT_FLAGS`. */
    empty_rw_mask: 0x04f1_2cc8_0e00_00e4,
};

/// SGX base 0x5_8000_0000, slot 41 zeroed).
#[rustfmt::skip]
static MMIO_G18G_WINS: [MmioWin; 21] = [
    w(0, 1, true, false, 0x3_0101_4000, 0x04000, 0, 0),
    w(3, 1, true, false, 0x2_2010_4000, 0x18000, 0, 0),
    w(9, 1, true, false, 0x3_003d_0000, 0x04000, 0, 0),
    w(10, 1, false, false, 0x3_003c_0000, 0x04000, 0, 0),
    w(14, 1, false, false, 0x3_0028_0000, 0x14f54, 0, 0),
    w(15, 1, true, false, 0x3_0c84_0000, 0x24000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x36000, 0, 0),
    w(22, 1, true, true, 0x0100_0000, 0x08000, 0, 0),
    w(29, 1, false, true, 0x0000_1800, 0x027f8, 0, 0),
    w(30, 1, false, true, 0x00ec_2200, 0x000fc, 0, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(32, 1, true, true, 0x00d0_d000, 0x01000, 0, 0x00d0_d000),
    w(33, 1, true, true, 0x00d5_0000, 0x10000, 0, 0x00d5_0000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(35, 1, true, true, 0x00d2_8000, 0x04000, 0, 0x00d2_8000),
    w(36, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(37, 1, true, true, 0x00d6_0000, 0x08000, 0, 0x00d6_0000),
    w(40, 1, true, true, 0x00e0_0000, 0x04000, 0, 0x00e0_0000),
    w(44, 1, true, true, 0x00de_0000, 0x15000, 0, 0),
    w(46, 1, true, true, 0x00e3_3800, 0x04000, 0, 0),
    w(49, 1, false, true, 0x00e1_8000, 0x04000, 0, 0x00e1_8000),
];
static MMIO_PROFILE_G18G: MmioProfile = MmioProfile {
    windows: &MMIO_G18G_WINS,
    max_slots: 60,
    force_rw_pte: false,
    /* Unmapped RW-flag slots: [2,5,6,7,8,25,26,27,38,39,42,43,45,47,48,52,53,54,55,58]. */
    empty_rw_mask: 0x04f1_acc0_0e00_01e4,
};

static AON_PTD_EMPTY: [[u32; 3]; 0] = [];
/// J813 row tagged RT0g (one GPU cluster, stock `J813_AON_RECORDS`).
static AON_PTD_J813: [[u32; 3]; 1] = [[0x6730_5452, 0x001d_0001, 0x0000_1401]];
/// J704 rows tagged RT0g, LFCR, LFXG, PLXG (stock `J704_AON_RECORDS`).
static AON_PTD_J704: [[u32; 3]; 4] = [
    [0x6730_5452, 0x0028_0001, 0x0000_1401],
    [0x5243_464c, 0x00b1_0001, 0x0000_ff01],
    [0x4758_464c, 0x014f_0001, 0x0000_ff01],
    [0x4758_4c50, 0x014e_0001, 0x0000_ff01],
];
static AON_PTD_G17S: [[u32; 3]; 3] = [
    [0x6730_5452, 0x0079_0001, 0x0000_1401],
    [0x6731_5452, 0x00bc_0001, 0x0000_1401],
    [0x7230_5452, 0x00ce_0001, 0x0000_1401],
];
/// J775D's rows of both dies, g0TR-g3TR and r0TR-r1TR (stock `g17/fw/m5/initdata.rs:1901`
/// `J775D_AON_RECORDS`).
static AON_PTD_G17D: [[u32; 3]; 6] = [
    [0x6730_5452, 0x019f_0001, 0x0000_1401],
    [0x6731_5452, 0x01bb_0001, 0x0000_1401],
    [0x6732_5452, 0x00a7_0001, 0x0000_1401],
    [0x6733_5452, 0x00c3_0001, 0x0000_1401],
    [0x7230_5452, 0x0113_0001, 0x0000_1401],
    [0x7231_5452, 0x001b_0001, 0x0000_1401],
];
/// J716c's rows tagged RT0g, RT1g and RT0r (stock `g17/fw/m5/initdata.rs:1894`
/// `J716C_AON_RECORDS`).
static AON_PTD_G17C: [[u32; 3]; 3] = [
    [0x6730_5452, 0x0058_0001, 0x0000_1401],
    [0x6731_5452, 0x00a3_0001, 0x0000_1401],
    [0x7230_5452, 0x00b8_0001, 0x0000_1401],
];

#[allow(clippy::too_many_arguments)]
const fn classic_42(
    name: &'static str,
    chip_id: u32,
    gpu_gen: u32,
    variant: char,
    hal_gen: u32,
    classic_abi: ClassicWireAbi,
    host_block: HostBlockMode,
    max_tile: u32,
    extra_flags: u32,
    vm_compute_pipes: u8,
    fault_banks: u8,
    default_sgx_phys: u64,
    mmio: &'static MmioProfile,
    classic: &'static ClassicLayout,
) -> ChipSpec {
    assert!(vm_compute_pipes >= 1 && vm_compute_pipes as usize <= CLASSIC_VM_COMPUTE_PIPES);
    ChipSpec {
        name,
        chip_id,
        gpu_gen,
        gpu_variant: variant as u32,
        hal_gen,
        sched_tier: TIER_CLASSIC,
        uat_mode: UatMode::PplHandoff,
        cmd_abi: CmdAbi::Classic,
        rt_tier: crate::rt::Tier::Classic,
        classic_abi,
        host_block,
        sleep_stop: SleepStop::Commit,
        sleep_sram: None,
        flags: CHIP_F_RAY_TRAVERSAL
            | CHIP_F_CLEAN_TABLES
            | CHIP_F_TA_TICKS
            | CHIP_F_RENDER_ATTACHMENTS
            | CHIP_F_PPL_MAGIC_V3
            | CHIP_F_CLASSIC_PM
            | CHIP_F_ADT_OPPS
            | CHIP_F_ZLS_DEPTH_ONLY
            | extra_flags,
        feed_floor_pct: 100,
        gpu_bound_rx_util_min: None,
        klpt_prealloc_l2: &[],
        handoff_init_slot: 0,
        handoff_init_unk2: 0,
        first_user_asid: 1,
        last_user_asid: 63,
        max_tile_buffer_bytes: max_tile,
        max_mesh_workgroups: classic.max_mesh_workgroups,
        vm_compute_pipes,
        render_beside_long_compute: false,
        fault_banks,
        max_power_budget: 0,
        vm_start: VM_START_DEFAULT,
        vm_end: VM_END_42BIT,
        vm_kernel_min_size: VM_KERNEL_MIN_DEFAULT,
        uat_ias_bits: 42,
        uat_oas_bits: 42,
        ttb1_base: TTB1_BASE_42BIT,
        fw_host_va_base: HOST_VA_42BIT,
        sparse_ro_offset: 0,
        secondary_root_offset: 0,
        default_sgx_phys,
        mmio,
        aon_ptd_records: &AON_PTD_EMPTY,
        classic: Some(classic),
        m5: None,
    }
}

#[allow(clippy::too_many_arguments)]
const fn sksm_spec(
    name: &'static str,
    chip_id: u32,
    gpu_gen: u32,
    variant: char,
    hal_gen: u32,
    sched_tier: u32,
    cmd_abi: CmdAbi,
    rt_tier: crate::rt::Tier,
    flags: u32,
    feed_floor_pct: u8,
    gpu_bound_rx_util_min: Option<i32>,
    klpt_prealloc_l2: &'static [usize],
    handoff_init_slot: u32,
    handoff_init_unk2: u8,
    max_tile_buffer_bytes: u32,
    max_mesh_workgroups: u32,
    first_asid: u32,
    last_asid: u32,
    sparse_ro: u64,
    sec_root_off: u64,
    max_power_budget: u32,
    default_sgx_phys: u64,
    mmio: &'static MmioProfile,
    aon_ptd_records: &'static [[u32; 3]],
    m5: Option<&'static M5Board>,
) -> ChipSpec {
    /* The scratch model follows the register file: G17P registers under the HAL300 command layout
     * take the Gen1 resource-list tier, and nothing else does. */
    let g17p_regs = match m5 {
        Some(board) => board.g17p_regs,
        None => false,
    };
    assert!(matches!(rt_tier, crate::rt::Tier::Gen1Resources) == g17p_regs);
    ChipSpec {
        name,
        chip_id,
        gpu_gen,
        gpu_variant: variant as u32,
        hal_gen,
        sched_tier,
        uat_mode: UatMode::PublishedRoots,
        cmd_abi,
        rt_tier,
        classic_abi: ClassicWireAbi::None,
        host_block: HostBlockMode::None,
        sleep_stop: SleepStop::Commit,
        sleep_sram: None,
        flags: CHIP_F_PPL_MAGIC_V3 | CHIP_F_SOFT_FAULTS_DEFAULT | flags,
        feed_floor_pct,
        gpu_bound_rx_util_min,
        klpt_prealloc_l2,
        handoff_init_slot,
        handoff_init_unk2,
        first_user_asid: first_asid,
        last_user_asid: last_asid,
        max_tile_buffer_bytes,
        max_mesh_workgroups,
        vm_compute_pipes: 0,
        render_beside_long_compute: false,
        fault_banks: 0,
        max_power_budget,
        vm_start: VM_START_DEFAULT,
        vm_end: VM_END_42BIT,
        vm_kernel_min_size: VM_KERNEL_MIN_DEFAULT,
        uat_ias_bits: 42,
        uat_oas_bits: 42,
        ttb1_base: TTB1_BASE_42BIT,
        fw_host_va_base: HOST_VA_42BIT,
        sparse_ro_offset: sparse_ro,
        secondary_root_offset: sec_root_off,
        default_sgx_phys,
        mmio,
        aon_ptd_records,
        classic: None,
        m5,
    }
}

static MMIO_PROFILE_TIER3_EMPTY: MmioProfile = MmioProfile {
    windows: &[],
    max_slots: 60,
    force_rw_pte: false,
    empty_rw_mask: 0,
};

/// A Tier 3 (G13/G14, firmware 27.2) part: 39-bit IAS UAT with a 40-bit (single-die) or
/// 42-bit (Pro/Max) OAS, the PPL handoff, and the v27_2 register map (`v27_2_hw`) in place of
/// an `MmioProfile`. Its firmware is driven by the Tier 3 runtime (`v27_2_rt`), not the Classic
/// or SKSM paths; it shares only the Classic command decoder limits (`CmdAbi::Classic`).
const fn tier3_39(
    name: &'static str,
    chip_id: u32,
    gpu_gen: u32,
    variant: char,
    uat_oas_bits: u32,
    default_sgx_phys: u64,
) -> ChipSpec {
    ChipSpec {
        name,
        chip_id,
        gpu_gen,
        gpu_variant: variant as u32,
        hal_gen: 100,
        sched_tier: TIER_CLASSIC,
        uat_mode: UatMode::PplHandoff,
        cmd_abi: CmdAbi::Classic,
        rt_tier: crate::rt::Tier::None,
        classic_abi: ClassicWireAbi::Tier3,
        host_block: HostBlockMode::None,
        sleep_stop: SleepStop::Commit,
        sleep_sram: None,
        flags: CHIP_F_CLEAN_TABLES
            | CHIP_F_TA_TICKS
            | CHIP_F_RENDER_ATTACHMENTS
            | CHIP_F_NO_VERTEX_CLUSTERING
            | CHIP_F_PPL_MAGIC_V3
            | CHIP_F_CLASSIC_PM
            | CHIP_F_ADT_OPPS,
        feed_floor_pct: 100,
        gpu_bound_rx_util_min: None,
        klpt_prealloc_l2: &[],
        handoff_init_slot: 0,
        handoff_init_unk2: 0,
        first_user_asid: 1,
        last_user_asid: 63,
        max_tile_buffer_bytes: 32768,
        max_mesh_workgroups: 0,
        vm_compute_pipes: 1,
        render_beside_long_compute: false,
        fault_banks: 0,
        max_power_budget: 0,
        vm_start: VM_START_DEFAULT,
        vm_end: VM_END_39BIT,
        vm_kernel_min_size: VM_KERNEL_MIN_DEFAULT,
        uat_ias_bits: 39,
        uat_oas_bits,
        ttb1_base: TTB1_BASE_39BIT,
        fw_host_va_base: HOST_VA_39BIT,
        sparse_ro_offset: 0,
        secondary_root_offset: 0,
        default_sgx_phys,
        mmio: &MMIO_PROFILE_TIER3_EMPTY,
        aon_ptd_records: &AON_PTD_EMPTY,
        classic: None,
        m5: None,
    }
}

const KLPT_PREALLOC_MERGED: [usize; 2] = [1, 7];
const KLPT_PREALLOC_M5: [usize; 3] = [1, 7, 8];

const CHIP_F_M5_COMMON: u32 = CHIP_F_DUAL_ASC
    | CHIP_F_RAY_TRAVERSAL
    | CHIP_F_CLEAN_TABLES
    | CHIP_F_M5_FW_PREP
    | CHIP_F_SKSM_AWAIT_ACK
    | CHIP_F_M5_COMPUTE_RESOURCES
    | CHIP_F_ID_SELECT
    | CHIP_F_TA_TICKS
    | CHIP_F_MSAA_ZLS_COMP
    | CHIP_F_SAMPLES8
    | CHIP_F_RENDER_ATTACHMENTS
    | CHIP_F_NONZERO_ASID_GEN;

pub(crate) static CHIPS: [ChipSpec; 24] = [
    tier3_39("Apple G13G (M1)", 0x8103, 13, 'G', 40, 0x02_0400_0000),
    tier3_39("Apple G13S (M1 Pro)", 0x6000, 13, 'S', 42, 0x04_0400_0000),
    tier3_39("Apple G13C (M1 Max)", 0x6001, 13, 'C', 42, 0x04_0400_0000),
    tier3_39("Apple G13D (M1 Ultra)", 0x6002, 13, 'D', 42, 0x04_0400_0000),
    tier3_39("Apple G14G (M2)", 0x8112, 14, 'G', 40, 0x02_0400_0000),
    tier3_39("Apple G14S (M2 Pro)", 0x6020, 14, 'S', 42, 0x04_0400_0000),
    tier3_39("Apple G14C (M2 Max)", 0x6021, 14, 'C', 42, 0x04_0400_0000),
    tier3_39("Apple G14D (M2 Ultra)", 0x6022, 14, 'D', 42, 0x04_0400_0000),
    classic_42(
        "Apple G15G (M3)",
        0x8122,
        15,
        'G',
        100,
        ClassicWireAbi::G15,
        HostBlockMode::Standard13,
        /* Stock TILE_BUFFER_32K (g16/hw.rs:860). */
        32768,
        CHIP_F_NO_VERTEX_CLUSTERING | CHIP_F_SOFT_FAULTS_DEFAULT | CHIP_F_IDLE_POWER_OFF,
        CLASSIC_VM_COMPUTE_PIPES as u8,
        1,
        0x02_9000_0000,
        &MMIO_PROFILE_G15G,
        &CLASSIC_LAYOUT_G15G,
    ),
    classic_42(
        "Apple G15S (M3 Pro)",
        0x6030,
        15,
        'S',
        100,
        ClassicWireAbi::G15,
        HostBlockMode::MultiCluster3,
        49152,
        CHIP_F_NO_VERTEX_CLUSTERING | CHIP_F_DEFAULT_VERTEX_CLUSTERING,
        1,
        2,
        0x02_9000_0000,
        &MMIO_PROFILE_G15X,
        &CLASSIC_LAYOUT_G15S,
    )
    .with_render_beside_long_compute()
    .with_sleep_prepare(SleepSram {
        offset: 0xd6_0000,
        save_len: 0x2_0000,
        restore_len: 0x1_4000,
    }),
    classic_42(
        "Apple G15C (M3 Max)",
        0x6031,
        15,
        'C',
        100,
        ClassicWireAbi::G15,
        HostBlockMode::MultiCluster3,
        /* Stock TILE_BUFFER_32K on T6031 26B123 (g16/hw.rs:670). */
        32768,
        CHIP_F_NO_VERTEX_CLUSTERING,
        1,
        2,
        0x04_0800_0000,
        &MMIO_PROFILE_G15C,
        &CLASSIC_LAYOUT_G15C,
    )
    .with_render_beside_long_compute(),
    classic_42(
        "Apple G15D (M3 Ultra)",
        0x6032,
        15,
        'D',
        100,
        ClassicWireAbi::G15,
        HostBlockMode::MultiCluster3,
        32768,
        CHIP_F_NO_VERTEX_CLUSTERING,
        1,
        2,
        0x04_0800_0000,
        &MMIO_PROFILE_G15D,
        &CLASSIC_LAYOUT_G15D,
    ),
    classic_42(
        "Apple G15C (M3 Max 30-core)",
        0x6034,
        15,
        'C',
        100,
        ClassicWireAbi::G15,
        HostBlockMode::MultiCluster3,
        32768,
        CHIP_F_NO_VERTEX_CLUSTERING,
        1,
        2,
        0x04_0800_0000,
        &MMIO_PROFILE_G15C_6MCC,
        &CLASSIC_LAYOUT_G15C,
    )
    .with_render_beside_long_compute(),
    classic_42(
        "Apple G16G (M4)",
        0x8132,
        16,
        'G',
        200,
        ClassicWireAbi::G16,
        HostBlockMode::Standard13,
        /* Stock TILE_BUFFER_48K: macOS 26B123 programs 48 KiB tiles (g16/hw.rs:294). */
        49152,
        CHIP_F_AXI2AF
            | CHIP_F_PMP_GPU_PREP
            | CHIP_F_IDLE_POWER_OFF
            | CHIP_F_INC_PER_BINDING
            | CHIP_F_SOFT_FAULTS_DEFAULT,
        CLASSIC_VM_COMPUTE_PIPES as u8,
        8,
        0x03_0000_0000,
        &MMIO_PROFILE_G16G,
        &CLASSIC_LAYOUT_G16G,
    ),
    /* M4 Pro (T6040, G16S) on macOS 27.2 (26B123) single-ASC SKSM firmware. */
    sksm_spec(
        "Apple G16S (M4 Pro)",
        0x6040,
        16,
        'S',
        200,
        TIER_HAL200,
        CmdAbi::SksmHal200,
        crate::rt::Tier::G17p,
        CHIP_F_RAY_TRAVERSAL
            | CHIP_F_CLEAN_TABLES
            | CHIP_F_PAGE_TLBI
            | CHIP_F_NATIVE_GPU_PERMS
            | CHIP_F_SKSM_V26B123
            | CHIP_F_UAT_MERGED_ROOTS
            | CHIP_F_T6040_CAL,
        100,
        None,
        &KLPT_PREALLOC_MERGED,
        u32::MAX,
        0,
        /* 48 KiB tile buffer, matching G16G (M4), G16C (M4 Max), and G17P. */
        49152,
        256,
        5,
        62,
        0,
        0,
        0,
        v::T6040_DEFAULT_SGX_PHYS,
        &MMIO_PROFILE_G16S,
        &AON_PTD_G16S,
        None,
    ),
    /* M4 Max (T6041, G16C) on macOS 27.2 (26B123) 4-cluster single-ASC SKSM firmware. */
    sksm_spec(
        "Apple G16C (M4 Max)",
        0x6041,
        16,
        'C',
        200,
        TIER_HAL200,
        CmdAbi::SksmHal200,
        crate::rt::Tier::G17p,
        CHIP_F_RAY_TRAVERSAL
            | CHIP_F_CLEAN_TABLES
            | CHIP_F_PAGE_TLBI
            | CHIP_F_NATIVE_GPU_PERMS
            | CHIP_F_SKSM_V26B123
            | CHIP_F_UAT_MERGED_ROOTS
            | CHIP_F_T6040_CAL
            | CHIP_F_RENDER_CROSS_WAITS,
        100,
        None,
        &KLPT_PREALLOC_MERGED,
        u32::MAX,
        0,
        49152,
        0,
        5,
        62,
        0,
        0,
        0,
        v::T6040_DEFAULT_SGX_PHYS,
        &MMIO_PROFILE_G16C,
        &AON_PTD_G16C,
        None,
    ),
    sksm_spec(
        "Apple G17P (A18 Pro)",
        0x8140,
        17,
        'P',
        200,
        TIER_HAL200,
        CmdAbi::SksmHal200,
        crate::rt::Tier::G17p,
        CHIP_F_DUAL_ASC
            | CHIP_F_RAY_TRAVERSAL
            | CHIP_F_FABRIC_BRIDGE
            | CHIP_F_SKSM_AWAIT_ACK
            | CHIP_F_COMPUTE_MCACHE,
        50,
        Some(256),
        &[],
        0,
        0,
        49152,
        1024,
        5,
        62,
        0,
        0x40000,
        0,
        0x04_8000_0000,
        &MMIO_PROFILE_G17P,
        &AON_PTD_EMPTY,
        None,
    ),
    sksm_spec(
        "Apple G17P (A18 Pro, 27.2)",
        0x8140,
        17,
        'P',
        200,
        TIER_HAL300,
        CmdAbi::SksmHal300,
        crate::rt::Tier::Gen1Resources,
        CHIP_F_DUAL_ASC
            | CHIP_F_RAY_TRAVERSAL
            | CHIP_F_CLEAN_TABLES
            | CHIP_F_FABRIC_BRIDGE
            | CHIP_F_SKSM_AWAIT_ACK
            | CHIP_F_M5_COMPUTE_RESOURCES
            | CHIP_F_TA_TICKS
            | CHIP_F_MSAA_ZLS_COMP
            | CHIP_F_RENDER_ATTACHMENTS
            | CHIP_F_NONZERO_ASID_GEN,
        100,
        None,
        &KLPT_PREALLOC_M5,
        0,
        0,
        49152,
        1024,
        5,
        62,
        SPARSE_RO_OFFSET_G17,
        0x40000,
        0x254e,
        0x04_8000_0000,
        &MMIO_PROFILE_G17P_26B123,
        &AON_PTD_EMPTY,
        Some(&M5_J700_26B123),
    ),
    sksm_spec(
        "Apple G17S (M5 Pro)",
        0x6050,
        17,
        'S',
        300,
        TIER_HAL300,
        CmdAbi::SksmHal300,
        crate::rt::Tier::M5,
        CHIP_F_M5_COMMON,
        100,
        None,
        &KLPT_PREALLOC_M5,
        0xffff,
        1,
        65536,
        0,
        5,
        62,
        SPARSE_RO_OFFSET_G17,
        0x40000,
        0x0001_8244,
        0x23_0000_0000,
        &MMIO_PROFILE_G17S,
        &AON_PTD_G17S,
        Some(&M5_J714),
    ),
    /* Every T6050 board has chip ID 0x6050; the ID registers tell them apart (`select_t6050`).
     * GPU variant C and HAL generation 300 (stock hw/t6050.rs:153). */
    sksm_spec(
        "Apple G17C (M5 Max)",
        0x6050,
        17,
        'C',
        300,
        TIER_HAL300,
        CmdAbi::SksmHal300,
        crate::rt::Tier::M5,
        CHIP_F_M5_COMMON | CHIP_F_PAGE_TLBI,
        100,
        None,
        &KLPT_PREALLOC_M5,
        0xffff,
        1,
        65536,
        0,
        5,
        62,
        SPARSE_RO_OFFSET_G17,
        0x40000,
        /* MAXIMUM_POWER, 196098 mW (stock g17/fw/m5/initdata.rs:4715). */
        196_098,
        0x23_0000_0000,
        &MMIO_PROFILE_G17C,
        &AON_PTD_G17C,
        Some(&M5_J716C),
    ),
    /* GPU variant D, ID variant 6, two dies, HAL generation 300 (stock hw/t6050.rs:321-331). */
    sksm_spec(
        "Apple G17D (M5 Ultra)",
        0x6050,
        17,
        'D',
        300,
        TIER_HAL300,
        CmdAbi::SksmHal300,
        crate::rt::Tier::M5,
        CHIP_F_M5_COMMON | CHIP_F_PAGE_TLBI,
        100,
        None,
        &KLPT_PREALLOC_M5,
        0xffff,
        1,
        65536,
        0,
        5,
        62,
        SPARSE_RO_OFFSET_G17,
        0x40000,
        /* MAXIMUM_POWER, 345262 mW (stock g17/fw/m5/initdata.rs:4754-4761). */
        345_262,
        0x23_0000_0000,
        &MMIO_PROFILE_G17D,
        &AON_PTD_G17D,
        Some(&M5_J775D),
    ),
    /* M5 (T8142, G17G, fanless MacBook Air J813/J815) on common 26A428/26B123 firmware. */
    sksm_spec(
        "Apple G17G (M5, J813)",
        0x8142,
        17,
        'G',
        300,
        TIER_HAL300,
        CmdAbi::SksmHal300,
        crate::rt::Tier::M5,
        CHIP_F_M5_COMMON & !CHIP_F_ID_SELECT,
        100,
        None,
        &KLPT_PREALLOC_M5,
        0xffff,
        1,
        65536,
        0,
        5,
        62,
        SPARSE_RO_OFFSET_G17,
        0x40000,
        /* 1.010 V x 24000 mA = 24240 mW (stock J813 template). */
        24_240,
        0x05_8000_0000,
        &MMIO_PROFILE_G17G,
        &AON_PTD_J813,
        Some(&M5_J813),
    ),
    /* M5 (T8142, G17G, 13-state profile) selected when `operating-points-v2` has 14 entries. */
    sksm_spec(
        "Apple G17G (M5, J704)",
        0x8142,
        17,
        'G',
        300,
        TIER_HAL300,
        CmdAbi::SksmHal300,
        crate::rt::Tier::M5,
        CHIP_F_M5_COMMON & !CHIP_F_ID_SELECT,
        100,
        None,
        &KLPT_PREALLOC_M5,
        0xffff,
        1,
        65536,
        0,
        5,
        62,
        SPARSE_RO_OFFSET_G17,
        0x40000,
        /* 1.030 V x 37000 mA = 38110 mW (stock J704_MAX_POWER_MW). */
        J704_MAX_POWER_MW,
        0x05_8000_0000,
        &MMIO_PROFILE_G17G,
        &AON_PTD_J704,
        Some(&M5_J704),
    ),
    /* M6 (T8152, G18G, J873/J804/J833ct) on Common26 27.2/27.0 firmware with HAL400 engine. */
    sksm_spec(
        "Apple G18G (M6)",
        0x8152,
        18,
        'G',
        400,
        TIER_HAL300,
        CmdAbi::SksmHal400,
        crate::rt::Tier::M5,
        (CHIP_F_M5_COMMON & !(CHIP_F_ID_SELECT | CHIP_F_M5_COMPUTE_RESOURCES))

            | CHIP_F_PSD_POWER,
        100,
        None,
        &KLPT_PREALLOC_M5,
        0xffff,
        1,
        131072,
        0,
        5,
        62,
        SPARSE_RO_OFFSET_G17,
        0x40000,
        J873_MAX_POWER_MW,
        0x05_8000_0000,
        &MMIO_PROFILE_G18G,
        &AON_PTD_J813,
        Some(&M5_J873),
    ),
];

const _: () = {
    let mut i = 0;
    while i < CHIPS.len() {
        let c = &CHIPS[i];
        if let Some(b) = c.m5 {
            assert!(c.has_flag(CHIP_F_PAGE_TLBI) == b.page_tlbi);
        }
        // Check every entry independently of the order of the chip table.
        let g17p_hal200 = c.gpu_gen == 17 && c.gpu_variant == 'P' as u32 && c.m5.is_none();
        assert!(c.feed_floor_pct == if g17p_hal200 { 50 } else { 100 });
        assert!(matches!(c.gpu_bound_rx_util_min, Some(256)) == g17p_hal200);
        assert!(c.gpu_bound_rx_util_min.is_none() == !g17p_hal200);
        assert!(!c.is_tier3() || c.uat_ias_bits == 39);
        i += 1;
    }
    assert!(CHIPS[T8142_J813_IDX].chip_id == 0x8142 && CHIPS[T8142_J813_IDX].max_power_budget == 24_240);
    assert!(CHIPS[T8142_J704_IDX].chip_id == 0x8142 && CHIPS[T8142_J704_IDX].max_power_budget == J704_MAX_POWER_MW);
};

const T8142_J813_IDX: usize = 21;
const T8142_J704_IDX: usize = 22;

/// The first spec with `chip_id`: for 0x6050 the M5 Pro's, which [`select_t6050`] refines;
/// for 0x8140 the 26.6.2 HAL200 spec, which [`select_sksm_for_fw`] refines when booted on 27.2+.
pub(crate) fn lookup_by_id(chip_id: u32) -> Option<&'static ChipSpec> {
    CHIPS.iter().find(|c| c.chip_id == chip_id)
}

/// Select the common 26B123 (27.2+) spec for a dual-firmware SKSM part when the booted OS
/// firmware release is 27.2 or newer. Returns `spec` unchanged when no 27.2 variant exists or
/// when running on an older firmware release.
pub(crate) fn select_sksm_for_fw(spec: &'static ChipSpec, fw_ver: [u32; 3]) -> &'static ChipSpec {
    if spec.sched_tier == TIER_HAL200 && (fw_ver[0] > 27 || (fw_ver[0] == 27 && fw_ver[1] >= 2)) {
        if let Some(v27) = CHIPS
            .iter()
            .find(|c| c.chip_id == spec.chip_id && c.is_common26_graph())
        {
            return v27;
        }
    }
    spec
}

/// Select the T8142 GPU spec whose M5 profile matches `opp_count` entries in the GPU node's
/// `operating-points-v2` table (including the off state: 13 for the 12-state fanless profile,
/// 14 for the 13-state higher-current profile). Unsupported tables return `None` so probe fails
/// closed.
pub(crate) fn select_t8142_for_opp_count(opp_count: usize) -> Option<&'static ChipSpec> {
    [&CHIPS[T8142_J813_IDX], &CHIPS[T8142_J704_IDX]]
        .into_iter()
        .find(|c| {
            c.m5.is_some_and(|b| b.perf_state_count as usize + 1 == opp_count)
        })
}

/// The T6050 spec whose board the SGX ID registers name (stock `hw/t6050.rs:439` `config`:
/// family 0xb, then the ID variant and the die count). `None` for a variant with no board here.
pub(crate) fn select_t6050(id_version: u32, id_counts: u32) -> Option<&'static ChipSpec> {
    let family = (id_version >> 24) & 0xff;
    let variant = (id_version >> 16) & 0xff;
    let dies = (id_counts >> 16) & 0xf;
    if family != 0xb {
        return None;
    }
    CHIPS.iter().find(|c| {
        c.has_flag(CHIP_F_ID_SELECT)
            && c.m5
                .is_some_and(|b| b.id_variant == variant && b.num_dies == dies)
    })
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct Topology {
    pub(crate) gpu_revision: u32,
    pub(crate) gpu_rev_id: u32,
    pub(crate) id_version_raw: u32,
    pub(crate) id_counts_raw: u32,
    pub(crate) id_unk18_raw: u32,
    pub(crate) id_clusters_raw: u32,
    pub(crate) core_mask_wide: u128,
    pub(crate) num_dies: u32,
    pub(crate) num_clusters_total: u32,
    pub(crate) num_cores_per_cluster: u32,
    pub(crate) num_cores_total: u32,
    pub(crate) core_masks: [u64; MAX_CLUSTERS],
    pub(crate) total_system_ram: u64,
    pub(crate) memory_limit: u64,
    pub(crate) client_memory_limit: u64,
    pub(crate) timestamp_freq_hz: u64,
    pub(crate) runtime_caps: u64,
}

impl Topology {
    pub(crate) fn memory_ledger(&self, spec: &ChipSpec) -> crate::gem::Ledger {
        let limits = crate::gem::Ledger::new(self.memory_limit, self.client_memory_limit);
        if spec.private_heap() {
            limits.with_private_heap(self.total_system_ram)
        } else {
            limits
        }
    }

    pub(crate) fn discover(
        spec: &ChipSpec,
        sgx_base: *mut u8,
        sgx_size: u64,
        soft_faults: bool,
    ) -> Self {
        let mut t = Self {
            gpu_revision: 0,
            gpu_rev_id: 3,
            id_version_raw: 0,
            id_counts_raw: 0,
            id_unk18_raw: 0,
            id_clusters_raw: 0,
            core_mask_wide: 0,
            num_dies: 1,
            num_clusters_total: 1,
            num_cores_per_cluster: 8,
            num_cores_total: 0,
            core_masks: [0; MAX_CLUSTERS],
            total_system_ram: 0,
            memory_limit: 0,
            client_memory_limit: 0,
            /* User timestamps and GET_TIME are in ns, as stock reports them
             * (`command_timestamp_frequency_hz`, file.rs:881). */
            timestamp_freq_hz: 1_000_000_000,
            runtime_caps: 0,
        };

        if !sgx_base.is_null() && sgx_size >= 0x00e0_2000 {
            let rd = |off: usize| -> u32 {
                // SAFETY: caller verified `sgx_base` maps at least `sgx_size` >= 0xe02000.
                unsafe { core::ptr::read_volatile(sgx_base.add(off).cast::<u32>()) }
            };
            let id_ver = rd(regs::SGX_ID_VERSION);
            let counts = rd(regs::SGX_ID_COUNTS_1);
            /* Only Tier 3 (G13/G14) reads these extra ID words; G15+ keeps its register reads. */
            let tier3 = spec.is_tier3();
            let id_unk18 = if tier3 { rd(regs::SGX_ID_UNK18) } else { 0 };
            let id_clusters = if tier3 { rd(regs::SGX_ID_CLUSTERS) } else { 0 };
            let family = (id_ver >> 24) & 0xff;
            let cores_per_cl = counts & 0xff;

            t.id_version_raw = id_ver;
            t.id_counts_raw = counts;
            t.id_unk18_raw = id_unk18;
            t.id_clusters_raw = id_clusters;
            t.gpu_revision = (id_ver >> 8) & 0xff;
            t.gpu_rev_id = match t.gpu_revision {
                0x00 => 1,
                0x01 => 2,
                0x10 => 3,
                0x11 => 4,
                0x20 => 5,
                0x21 => 6,
                _ => 3,
            };

            if cores_per_cl != 0 {
                t.num_cores_per_cluster = cores_per_cl;
            }
            let mut raw = [0u32; 3];
            if tier3 && matches!(family, 4 | 5) {
                /* G13 and G14G store core masks at 0xd01500/0xd01514 and cluster count in
                 * SGX_ID_CLUSTERS[19:12]. */
                t.num_dies = crate::v27_2_root::lookup_v27_2_soc(spec.chip_id)
                    .map_or(1, |s| s.num_dies)
                    .clamp(1, MAX_DIES);
                let clusters = (id_clusters >> 12) & 0xff;
                if clusters != 0 {
                    t.num_clusters_total = clusters.clamp(1, MAX_CLUSTERS as u32);
                }
                raw[0] = rd(regs::SGX_CORE_MASK_0);
                raw[1] = rd(regs::SGX_CORE_MASK_1);
            } else {
                let cl_per_die = (counts >> 8) & 0xff;
                let dies = (counts >> 16) & 0xf;
                if dies != 0 {
                    t.num_dies = dies.clamp(1, MAX_DIES);
                }
                if cl_per_die != 0 {
                    t.num_clusters_total =
                        (cl_per_die * t.num_dies).clamp(1, MAX_CLUSTERS as u32);
                }
                let total_slots = t.num_clusters_total * t.num_cores_per_cluster;
                raw[0] = rd(regs::SGX_CORE_MASK_G14X_0);
                if total_slots > 32 {
                    raw[1] = rd(regs::SGX_CORE_MASK_G14X_1);
                }
                if total_slots > 64 {
                    raw[2] = rd(regs::SGX_CORE_MASK_G14X_2);
                }
            }
            t.core_mask_wide = u128::from(raw[0])
                | (u128::from(raw[1]) << 32)
                | (u128::from(raw[2]) << 64);
            if raw[0] != 0 || raw[1] != 0 || raw[2] != 0 {
                unpack_core_masks(&mut t, spec.gpu_gen, &raw);
            }
        }

        let mut total_cores = 0u32;
        for c in 0..(t.num_clusters_total as usize) {
            if t.core_masks[c] == 0 {
                let w = t.num_cores_per_cluster.clamp(1, 64);
                t.core_masks[c] = if w == 64 { u64::MAX } else { (1u64 << w) - 1 };
            }
            total_cores += t.core_masks[c].count_ones();
        }
        t.num_cores_total = total_cores;

        let ram = shim::sys_ram_bytes();
        t.total_system_ram = if ram != 0 { ram } else { 16u64 << 30 };
        /* Fixed pins retain separate limits even when private shmem can be reclaimed. */
        t.memory_limit = crate::gem::pct_of(t.total_system_ram, crate::gem::UNRECLAIMABLE_PCT);
        t.client_memory_limit =
            crate::gem::pct_of(t.total_system_ram, crate::gem::CLIENT_UNRECLAIMABLE_PCT);

        if soft_faults {
            t.runtime_caps |= u64::from(uapi::drm_aurora_cap_flags_DRM_AURORA_CAP_SOFT_FAULTS);
        }
        t
    }

    pub(crate) fn fill_device_info(
        &self,
        spec: &ChipSpec,
        fw_ver: (u32, u32, u32),
        info: &mut uapi::drm_aurora_device_info,
    ) {
        *info = uapi::drm_aurora_device_info {
            size: core::mem::size_of::<uapi::drm_aurora_device_info>() as u32,
            flags: 0,
            gpu_generation: spec.gpu_gen,
            gpu_variant: spec.gpu_variant,
            gpu_revision: self.gpu_revision,
            hal_generation: spec.hal_gen,
            chip_id: spec.chip_id,
            sched_tier: spec.sched_tier,
            fw_abi_major: fw_ver.0,
            fw_abi_minor: fw_ver.1,
            fw_abi_patch: fw_ver.2,
            pad0: 0,
            num_dies: self.num_dies,
            num_clusters_total: self.num_clusters_total,
            num_cores_per_cluster: self.num_cores_per_cluster,
            num_cores_total: self.num_cores_total,
            core_masks: self.core_masks,
            vm_page_size: PAGE_SIZE as u32,
            max_tile_buffer_bytes: spec.max_tile_buffer_bytes,
            vm_start: spec.vm_start,
            vm_end: spec.vm_end,
            vm_kernel_min_size: spec.vm_kernel_min_size,
            sparse_ro_offset: spec.sparse_ro_offset,
            /* What one process can always hold (`file::may_take`). */
            max_queues: spec.queue_pool() / 2,
            max_in_flight: MAX_IN_FLIGHT,
            max_mesh_workgroups: spec.max_mesh_workgroups,
            min_submit_ring_bytes: MIN_RING_BYTES,
            max_submit_ring_bytes: MAX_RING_BYTES,
            default_submit_ring_bytes: DEFAULT_RING_BYTES,
            memory_limit: self.memory_limit,
            client_memory_limit: self.client_memory_limit,
            timestamp_freq_hz: self.timestamp_freq_hz,
            caps: self.runtime_caps,
            feat_compat: 0,
        };
    }
}

fn unpack_core_masks(t: &mut Topology, gpu_gen: u32, raw: &[u32; 3]) {
    let width = t.num_cores_per_cluster.clamp(1, 64);
    let stride = if gpu_gen == 15 && width <= 10 {
        10
    } else {
        width
    };
    let mut bit_pos = 0u32;
    for c in 0..(t.num_clusters_total as usize).min(MAX_CLUSTERS) {
        let mut mask = 0u64;
        for b in 0..width {
            let idx = bit_pos + b;
            let word = (idx / 32) as usize;
            let bit = idx % 32;
            if word < 3 && (raw[word] & (1u32 << bit)) != 0 {
                mask |= 1u64 << b;
            }
        }
        t.core_masks[c] = mask;
        bit_pos += stride;
    }
}

/// Complete DT operating-point table (preserves all states including state 0 = off),
/// including optional dual-lane M5 core/SRAM voltages and CS/AFR auxiliary OPP table.
#[derive(Debug)]
pub(crate) struct OppTable {
    pub(crate) count: usize,
    pub(crate) lanes: usize,
    /// Number of Classic ADT cluster voltage tables populated (1..=8).
    pub(crate) tables: usize,
    pub(crate) freq_mhz: [u32; MAX_OPPS],
    pub(crate) main_aux_freq_mhz: [u32; MAX_OPPS],
    pub(crate) volt_mv: [u32; MAX_OPPS],
    pub(crate) sram_mv: [u32; MAX_OPPS],
    pub(crate) volt1_mv: [u32; MAX_OPPS],
    pub(crate) sram1_mv: [u32; MAX_OPPS],
    /// Per-cluster core/SRAM voltages for Classic multi-cluster parts (tables 0..tables).
    pub(crate) cluster_volt_mv: [[u32; MAX_OPPS]; MAX_CLASSIC_CLUSTERS],
    pub(crate) cluster_sram_mv: [[u32; MAX_OPPS]; MAX_CLASSIC_CLUSTERS],
    pub(crate) aux_count: usize,
    pub(crate) aux_lanes: usize,
    pub(crate) aux_sram_floor_mv: u32,
    pub(crate) aux_freq_mhz: [u32; 16],
    pub(crate) aux_volt0_mv: [u32; 16],
    pub(crate) aux_volt1_mv: [u32; 16],
    /// Whether `freq_mhz`..`sram1_mv` came from populated live DT `operating-points-v2` rows
    /// rather than unfilled placeholders or the generic fallback table.
    pub(crate) from_live_dt: bool,
    /// Classic ADT `cs-perf-states` and `afr-perf-states` tables (when present; 1 or 2 dies).
    pub(crate) cs_dies: usize,
    pub(crate) cs_count: usize,
    pub(crate) cs_sram_floor_mv: [u32; 2],
    pub(crate) cs_freq_mhz: [u32; 16],
    pub(crate) cs_volt_mv: [[u32; 16]; 2],
    pub(crate) afr_dies: usize,
    pub(crate) afr_count: usize,
    pub(crate) afr_sram_floor_mv: [u32; 2],
    pub(crate) afr_freq_mhz: [u32; 16],
    pub(crate) afr_volt_mv: [[u32; 16]; 2],
    /// Memory controllers counted from ADT `/arm-io/mcc` `reg` (0 when absent).
    pub(crate) memory_controllers: u32,
    /// Machine ADT GPU power-sampling period in 24 MHz AIC ticks (`gpu-pwr-sample-period-aic-clks`).
    pub(crate) power_sample_clks: u32,
    /// Machine ADT average power filter time constant in ms (`cpu-avg-limiter-input-tc`).
    pub(crate) avg_power_filter_tc_ms: u32,
    /// The HW data's main-domain rows on a board with its own table (`OppTable::load_m5_rows`).
    pub(crate) m5_rows: Option<KBox<M5PerfRows>>,
    /// This part's memory controllers where the loader gave them (`M5Board::loader_mcc_mask`);
    /// `None` is the board's own `mcc_mask`.
    pub(crate) m5_mcc_mask: Option<u64>,
    /// Validated v2 loader calibration for single-ASC T6040 (26B123) GPUs.
    pub(crate) t6040_cal: Option<KBox<T6040Calibration>>,
}

/// Validated per-chip v2 calibration supplied by the boot loader for two-cluster T6040 GPUs
/// (stock `g17/calibration.rs`).
#[derive(Copy, Clone, Debug)]
pub(crate) struct T6040Calibration {
    pub(crate) clusters: usize,
    pub(crate) states_a: [u8; 11],
    pub(crate) states_b: [u8; 11],
    pub(crate) relative_a: [u32; 11],
    pub(crate) relative_b: [u32; 11],
    pub(crate) sram_min_mv: u32,
    pub(crate) leakage: [u32; 56],
    pub(crate) max_power_mw: u32,
    pub(crate) core_mask: u64,
    pub(crate) active_mcc_mask: Option<u32>,
    pub(crate) aon_table: Option<[u32; 15]>,
    pub(crate) opp_freq_mhz: [u32; 16],
    pub(crate) opp_volt_mv: [[u32; 4]; 16],
    pub(crate) cs_count: usize,
    pub(crate) cs_freq_mhz: [u32; 16],
    pub(crate) cs_volt_mv: [u32; 16],
    pub(crate) afr_count: usize,
    pub(crate) afr_freq_mhz: [u32; 16],
    pub(crate) afr_volt_mv: [u32; 16],
}

impl T6040Calibration {
    fn read_aux_domain(
        dev: *mut bindings::device,
        table: &CStr,
    ) -> Result<(usize, [u32; 16], [u32; 16]), kernel::error::Error> {
        let buf = LoaderOppsBuf::read(dev, table)?;
        if !(2..=16).contains(&buf.n) || buf.cells[..buf.n].iter().any(|&n| n != 1) {
            return Err(EINVAL);
        }
        let mut freq = [0; 16];
        let mut volt = [0; 16];
        for i in 0..buf.n {
            freq[i] = (buf.hz[i] / 1_000_000) as u32;
            let uv = buf.core_uv[i][0];
            if (i > 0 && freq[i] <= freq[i - 1]) || !(400_000..=1_300_000).contains(&uv) {
                return Err(EINVAL);
            }
            volt[i] = uv / 1000;
        }
        Ok((buf.n, freq, volt))
    }

    /// Read and validate mandatory v2 calibration for a two-cluster T6040 GPU (stock
    /// `Calibration::read` + `check_cores` + `check_perf_opps`, g17/calibration.rs),
    /// populating the heap-allocated struct in place to keep probe stack usage small.
    #[inline(never)]
    pub(crate) fn load_boxed(
        dev: *mut bindings::device,
        topo: &Topology,
    ) -> Result<KBox<Self>, kernel::error::Error> {
        fn read<const N: usize>(
            dev: *mut bindings::device,
            name: &CStr,
        ) -> kernel::error::Result<[u32; N]> {
            let mut values = [0; N];
            if shim::of_read_u32_array(dev, name, &mut values) != 0 {
                return Err(EINVAL);
            }
            Ok(values)
        }

        let clusters = topo.num_clusters_total as usize;
        let (legacy_version_prop, max_power_ceiling) = match clusters {
            2 => (c"apple,t6040-handoff-version", 200_000u32),
            4 => (c"apple,t6041-handoff-version", 250_000u32),
            _ => return Err(EINVAL),
        };
        if crate::abi::read_handoff_version(dev, legacy_version_prop) != Some(2) {
            return Err(EINVAL);
        }
        let core_mask: u64 = match clusters {
            2 => {
                let [mask] = read(dev, c"apple,core-mask")?;
                if mask == 0 || (mask & !0xfffff) != 0 {
                    return Err(EINVAL);
                }
                u64::from(mask)
            }
            4 => {
                let [hi, lo] = read(dev, c"apple,core-mask")?;
                let mask = (u64::from(hi) << 32) | u64::from(lo);
                if mask == 0 || (mask & !((1u64 << 40) - 1)) != 0 {
                    return Err(EINVAL);
                }
                mask
            }
            _ => return Err(EINVAL),
        };
        for (c, &cm) in topo.core_masks.iter().enumerate().take(clusters) {
            if cm != ((core_mask >> (c * 10)) & 0x3ff) {
                return Err(EINVAL);
            }
        }
        let [max_power_mw] = read(dev, c"apple,max-power-mw")?;
        if !(1..=max_power_ceiling).contains(&max_power_mw)
            || read(dev, c"apple,perf-base-pstate")? != [1]
        {
            return Err(EINVAL);
        }

        let map_a = read(dev, c"apple,perf-map-a")?;
        let map_b = read(dev, c"apple,perf-map-b")?;
        let rel_a = read(dev, c"apple,perf-relative-a")?;
        let rel_b = read(dev, c"apple,perf-relative-b")?;
        let states_a = v::v26b123_parse_perf_map(&map_a)?;
        let states_b = v::v26b123_parse_perf_map(&map_b)?;
        let relative_a = v::v26b123_active_11(&rel_a)?;
        let relative_b = v::v26b123_active_11(&rel_b)?;
        if !v::v26b123_relative_valid(&relative_a)
            || !v::v26b123_relative_valid(&relative_b)
            || relative_b[1] != 0
        {
            return Err(EINVAL);
        }

        let mut cal = KBox::init(
            init!(Self {
                clusters,
                states_a,
                states_b,
                relative_a,
                relative_b,
                sram_min_mv: 810,
                leakage: [0; 56],
                max_power_mw,
                core_mask,
                active_mcc_mask: None,
                aon_table: None,
                opp_freq_mhz: [0; 16],
                opp_volt_mv: [[0; 4]; 16],
                cs_count: 0,
                cs_freq_mhz: [0; 16],
                cs_volt_mv: [0; 16],
                afr_count: 0,
                afr_freq_mhz: [0; 16],
                afr_volt_mv: [0; 16],
            }),
            GFP_KERNEL,
        )?;

        let mut valid = true;
        for (name, range) in [
            (c"apple,core-leak-coef", 0..clusters),
            (c"apple,sram-leak-coef", 32..32 + clusters),
            (c"apple,cs-leak-coef", 52..53),
            (c"apple,afr-leak-coef", 54..55),
        ] {
            let values = &mut cal.leakage[range];
            if shim::of_read_u32_array(dev, name, values) != 0 {
                return Err(EINVAL);
            }
            valid &= values
                .iter()
                .all(|v| (0x3f80_0000..0x4780_0000).contains(v));
        }
        if !valid {
            return Err(EINVAL);
        }

        if clusters == 4 {
            let [mask] = read(dev, c"apple,active-mcc-bit-vector")?;
            if mask == 0 || (mask & !0xff) != 0 {
                return Err(EINVAL);
            }
            let table: [u32; 15] = read(dev, c"apple,aon-table")?;
            if !v::v26b123_check_aon_keys(&table) {
                return Err(EINVAL);
            }
            cal.active_mcc_mask = Some(mask);
            cal.aon_table = Some(table);
        }

        /* Main 16-state `clusters`-cell OPP table (operating-points-v2). */
        let main = LoaderOppsBuf::read(dev, c"operating-points-v2")?;
        if main.n != 16 || main.hz[0] != 0 || main.cells[..16].iter().any(|&c| c as usize != clusters)
        {
            return Err(EINVAL);
        }
        for i in 0..16 {
            cal.opp_freq_mhz[i] = (main.hz[i] / 1_000_000) as u32;
            for lane in 0..clusters {
                cal.opp_volt_mv[i][lane] = main.core_uv[i][lane] / 1000;
            }
        }
        for sel in [&cal.states_a, &cal.states_b] {
            let mut prev = 0u64;
            for &idx in &sel[1..] {
                let i = usize::from(idx);
                let mhz = main.hz[i] / 1_000_000;
                if mhz <= prev
                    || main.core_uv[i][..clusters]
                        .iter()
                        .any(|uv| !(400_000..=1_300_000).contains(uv))
                {
                    return Err(EINVAL);
                }
                prev = mhz;
            }
        }
        let freq = |idx: u8| u64::from(cal.opp_freq_mhz[usize::from(idx)]);
        let (base, top) = (freq(cal.states_a[1]), freq(cal.states_a[10]));
        if top <= base {
            return Err(EINVAL);
        }
        for (&idx, &relative) in cal.states_a[1..].iter().zip(&cal.relative_b[1..]) {
            if u64::from(relative) != 100 * (freq(idx) - base) / (top - base) {
                return Err(EINVAL);
            }
        }

        let (cs_count, cs_freq_mhz, cs_volt_mv) = Self::read_aux_domain(dev, c"apple,cs-opp")?;
        let (afr_count, afr_freq_mhz, afr_volt_mv) = Self::read_aux_domain(dev, c"apple,afr-opp")?;
        cal.cs_count = cs_count;
        cal.cs_freq_mhz = cs_freq_mhz;
        cal.cs_volt_mv = cs_volt_mv;
        cal.afr_count = afr_count;
        cal.afr_freq_mhz = afr_freq_mhz;
        cal.afr_volt_mv = afr_volt_mv;
        Ok(cal)
    }
}

/// Returns `true` when `n >= 2` DT OPP entries carry populated non-zero active frequencies and
/// voltages (allowing an optional state-0 OFF entry with `freqs[0] == 0`). Rejects unfilled
/// all-zero DT placeholder tables (e.g. `t6050-g17s-gpu-opp.dtsi` before boot-loader fill).
pub(crate) fn dt_opp_states_populated(freqs: &[u32], volts: &[u32], n: usize) -> bool {
    if n < 2 || n > freqs.len() || n > volts.len() {
        return false;
    }
    let start = usize::from(freqs[0] == 0);
    (start..n).all(|i| freqs[i] > 0 && freqs[i] <= 3000 && volts[i] > 0)
}

/// Why the boot loader's operating points were not taken (stock `g17/fw/m5/initdata.rs`
/// `LoaderOppError`).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum LoaderOppError {
    /// The DT table is still the zero placeholders: no loader filled it.
    NotFilled,
    /// The table has the wrong number of states or voltage cells.
    Shape,
    /// The state's frequency is not the board's.
    State(usize),
    /// The state's voltage is not whole mV or is far from the board's.
    Voltage(usize),
}

/// How far a loader voltage may lie from the board's table (stock `LOADER_VOLTAGE_SLACK_MV`).
const LOADER_VOLTAGE_SLACK_MV: u32 = 50;

/// The same on a board that starts only on the loader's voltages, where a refusal costs the GPU
/// (stock `LOADER_REQUIRED_SLACK_MV`): the J700 measured is already 45 mV from its board's table.
const LOADER_REQUIRED_SLACK_MV: u32 = 100;

fn loader_mv(uv: u32, board_mv: u32, slack_mv: u32) -> Option<u32> {
    let mv = uv / 1000;
    (uv % 1000 == 0 && mv != 0 && mv.abs_diff(board_mv) <= slack_mv).then_some(mv)
}

/// One operating-point table the loader filled, in DT order (stock `LoaderOpp`): per state its
/// frequency, its core and SRAM voltage cells (µV) and how many of each it has.
#[derive(Copy, Clone)]
pub(crate) struct LoaderOpps<'a> {
    pub(crate) hz: &'a [u64],
    pub(crate) core_uv: &'a [[u32; M5_PERF_TABLES]],
    pub(crate) sram_uv: &'a [[u32; M5_PERF_TABLES]],
    pub(crate) cells: &'a [u32],
    pub(crate) sram_cells: &'a [u32],
}

impl LoaderOpps<'_> {
    /// Validate the unmodified loader table before the generic reader can fill missing lanes.
    fn complete_main(&self, lanes: usize) -> bool {
        let n = M5_STATE_MHZ.len();
        self.states() == Ok(n)
            && (1..=M5_PERF_TABLES).contains(&lanes)
            && M5_STATE_MHZ.iter().enumerate().all(|(i, &mhz)| {
                self.hz[i] == u64::from(mhz) * 1_000_000
                    && self.cells[i] as usize == lanes
                    && self.sram_cells[i] as usize == lanes
                    && self.core_uv[i][..lanes]
                        .iter()
                        .chain(&self.sram_uv[i][..lanes])
                        .all(|&uv| (100_000..=1_100_000).contains(&uv) && uv % 1000 == 0)
            })
    }

    /// The table's states, all its columns having one each.
    fn states(&self) -> Result<usize, LoaderOppError> {
        let n = self.hz.len();
        if self.core_uv.len() != n
            || self.sram_uv.len() != n
            || self.cells.len() != n
            || self.sram_cells.len() != n
        {
            return Err(LoaderOppError::Shape);
        }
        Ok(n)
    }

    /// The DT's zero placeholders: no loader filled the table (stock `loader_opps_unfilled`).
    fn unfilled(&self) -> bool {
        self.hz.iter().all(|&h| h == 0)
            && self
                .core_uv
                .iter()
                .chain(self.sram_uv)
                .flatten()
                .all(|&uv| uv == 0)
    }
}

/// The performance rows the HW data carries on a board with its own tables: the board's main
/// and auxiliary-domain states, with this part's voltages where the loader filled the DT, and
/// the outcome: how many states differ from the board's, or why the loader's were not taken.
#[derive(Copy, Clone, Debug)]
pub(crate) struct M5PerfRows {
    pub(crate) states: [M5PerfState; 14],
    /// The CS/AFR rows of a board with its own (`M5Board::aux_perf_states`).
    pub(crate) aux: Option<[M5AuxPerfState; 14]>,
    pub(crate) loader: Result<usize, LoaderOppError>,
}

impl M5PerfRows {
    /// Heap-allocated variant of [`Self::with_loader_voltages`] that populates the table in place.
    #[inline(never)]
    pub(crate) fn boxed_board_rows(
        board: &M5Board,
        table: &'static [M5PerfState; 14],
        why: LoaderOppError,
    ) -> Option<KBox<Self>> {
        let mut out = KBox::init(
            init!(Self {
                states: [(0, [0; M5_PERF_TABLES], [0; M5_PERF_TABLES]); 14],
                aux: None,
                loader: Err(why),
            }),
            GFP_KERNEL,
        )
        .ok()?;
        out.states.copy_from_slice(table);
        if let Some(a) = board.aux_perf_states {
            let dst = out.aux.insert([(0, [0; 2], [0; 2]); 14]);
            dst.copy_from_slice(a);
        }
        Some(out)
    }

    #[inline(never)]
    pub(crate) fn apply_loader_voltages(
        &mut self,
        board: &M5Board,
        table: &'static [M5PerfState; 14],
        main: LoaderOpps<'_>,
        aux: Option<(LoaderOpps<'_>, u32)>,
    ) {
        if main.unfilled() {
            self.loader = Err(LoaderOppError::NotFilled);
            return;
        }
        if let Err(why) = self.take_in_place(board, table, main, aux) {
            self.states.copy_from_slice(table);
            if let Some(a) = board.aux_perf_states {
                let dst = self.aux.insert([(0, [0; 2], [0; 2]); 14]);
                dst.copy_from_slice(a);
            } else {
                self.aux = None;
            }
            self.loader = Err(why);
        }
    }

    fn take_in_place(
        &mut self,
        board: &M5Board,
        table: &[M5PerfState; 14],
        main: LoaderOpps<'_>,
        aux: Option<(LoaderOpps<'_>, u32)>,
    ) -> Result<(), LoaderOppError> {
        self.states.copy_from_slice(table);
        let main_n = main.states()?;
        let used = (board.perf_state_count as usize + 1).min(self.states.len());
        let slack = if board.loader_required {
            LOADER_REQUIRED_SLACK_MV
        } else {
            LOADER_VOLTAGE_SLACK_MV
        };
        if let Some(pick) = board.loader_rows {
            if pick.is_empty() || pick.len() > self.states.len() {
                return Err(LoaderOppError::Shape);
            }
            for (state, &src) in pick.iter().enumerate() {
                if src >= main_n {
                    return Err(LoaderOppError::Shape);
                }
                let row = &mut self.states[state];
                /* One core and one SRAM cell a voltage table: the loader fills both from this
                 * machine's ADT, and an SRAM cell it left at zero fails as a voltage. */
                if main.cells[src] as usize != board.perf_tables
                    || main.sram_cells[src] as usize != board.perf_tables
                {
                    return Err(LoaderOppError::Shape);
                }
                if main.hz[src] != u64::from(row.0) * 1_000_000 {
                    return Err(LoaderOppError::State(state));
                }
                for t in 0..board.perf_tables {
                    let core = loader_mv(main.core_uv[src][t], row.1[t], slack)
                        .ok_or(LoaderOppError::Voltage(state))?;
                    let sram = loader_mv(main.sram_uv[src][t], row.2[t], slack)
                        .ok_or(LoaderOppError::Voltage(state))?;
                    row.1[t] = core;
                    row.2[t] = sram;
                }
            }
            /*
             * Pad rows past the active table with the top active state
             * (stock J700_GPU_PERF_STATES).
             */
            let top = self.states[pick.len() - 1];
            for row in self.states.iter_mut().skip(pick.len()) {
                *row = top;
            }
        } else {
            if main_n != used {
                return Err(LoaderOppError::Shape);
            }
            for (state, row) in self.states.iter_mut().enumerate().take(used) {
                if main.cells[state] as usize != board.perf_tables
                    || main.sram_cells[state] as usize != board.perf_tables
                {
                    return Err(LoaderOppError::Shape);
                }
                if main.hz[state] != u64::from(row.0) * 1_000_000 {
                    return Err(LoaderOppError::State(state));
                }
                for t in 0..board.perf_tables {
                    row.1[t] = loader_mv(main.core_uv[state][t], row.1[t], slack)
                        .ok_or(LoaderOppError::Voltage(state))?;
                    row.2[t] = loader_mv(main.sram_uv[state][t], row.2[t], slack)
                        .ok_or(LoaderOppError::Voltage(state))?;
                }
            }
        }
        let mut changed = self.states[..used]
            .iter()
            .zip(&table[..used])
            .filter(|(a, b)| a != b)
            .count();

        let Some(board_aux) = board.aux_perf_states else {
            self.aux = None;
            self.loader = Ok(changed);
            return Ok(());
        };
        let (opps, floor_uv) = aux.ok_or(LoaderOppError::Shape)?;
        let aux_rows = self.aux.insert([(0, [0; 2], [0; 2]); 14]);
        aux_rows.copy_from_slice(board_aux);
        if opps.states()? != aux_rows.len() || floor_uv % 1000 != 0 {
            return Err(LoaderOppError::Shape);
        }
        let floor = floor_uv / 1000;
        /* One core cell a voltage lane, as many as the board's table has. */
        let lanes = aux_lanes(board_aux);
        for (state, row) in aux_rows.iter_mut().enumerate() {
            if opps.cells[state] as usize != lanes {
                return Err(LoaderOppError::Shape);
            }
            if opps.hz[state] != u64::from(row.0) * 1_000_000 {
                return Err(LoaderOppError::State(state));
            }
            for lane in 0..lanes {
                let core = loader_mv(opps.core_uv[state][lane], row.1[lane], slack)
                    .ok_or(LoaderOppError::Voltage(state))?;
                /* The SRAM rule the board tables follow: the floor, or the core voltage above
                 * it. A floor far from the board's (zero, or misread) shows in the result. */
                let sram = core.max(floor);
                if sram.abs_diff(row.2[lane]) > slack {
                    return Err(LoaderOppError::Voltage(state));
                }
                row.1[lane] = core;
                row.2[lane] = sram;
            }
        }
        changed += aux_rows
            .iter()
            .zip(board_aux.iter())
            .filter(|(a, b)| a != b)
            .count();
        self.loader = Ok(changed);
        Ok(())
    }

    /// Stock `M5PerfRows::with_loader_voltages` over the loader's main table `main` (one row of
    /// [`M5_PERF_TABLES`] cells per state) and its CS/AFR table and SRAM floor (µV) `aux`.
    /// Every frequency must be the board's: only voltages are per part. Any mismatch keeps the
    /// board's tables whole, both domains'.
    #[cfg_attr(not(test), allow(dead_code))]
    pub(crate) fn with_loader_voltages(
        board: &M5Board,
        table: &'static [M5PerfState; 14],
        main: LoaderOpps<'_>,
        aux: Option<(LoaderOpps<'_>, u32)>,
    ) -> Self {
        let loader = if main.unfilled() {
            Err(LoaderOppError::NotFilled)
        } else {
            Self::take(board, table, main, aux)
        };
        match loader {
            Ok(rows) => rows,
            Err(why) => Self {
                states: *table,
                aux: board.aux_perf_states.copied(),
                loader: Err(why),
            },
        }
    }

    fn take(
        board: &M5Board,
        table: &[M5PerfState; 14],
        main: LoaderOpps<'_>,
        aux: Option<(LoaderOpps<'_>, u32)>,
    ) -> Result<Self, LoaderOppError> {
        let mut rows = *table;
        let main_n = main.states()?;
        let used = (board.perf_state_count as usize + 1).min(rows.len());
        let slack = if board.loader_required {
            LOADER_REQUIRED_SLACK_MV
        } else {
            LOADER_VOLTAGE_SLACK_MV
        };
        if let Some(pick) = board.loader_rows {
            if pick.is_empty() || pick.len() > rows.len() {
                return Err(LoaderOppError::Shape);
            }
            for (state, &src) in pick.iter().enumerate() {
                if src >= main_n {
                    return Err(LoaderOppError::Shape);
                }
                let row = &mut rows[state];
                /* One core and one SRAM cell a voltage table: the loader fills both from this
                 * machine's ADT, and an SRAM cell it left at zero fails as a voltage. */
                if main.cells[src] as usize != board.perf_tables
                    || main.sram_cells[src] as usize != board.perf_tables
                {
                    return Err(LoaderOppError::Shape);
                }
                if main.hz[src] != u64::from(row.0) * 1_000_000 {
                    return Err(LoaderOppError::State(state));
                }
                for t in 0..board.perf_tables {
                    let core = loader_mv(main.core_uv[src][t], row.1[t], slack)
                        .ok_or(LoaderOppError::Voltage(state))?;
                    let sram = loader_mv(main.sram_uv[src][t], row.2[t], slack)
                        .ok_or(LoaderOppError::Voltage(state))?;
                    row.1[t] = core;
                    row.2[t] = sram;
                }
            }
            /*
             * Pad rows past the active table with the top active state
             * (stock J700_GPU_PERF_STATES).
             */
            let top = rows[pick.len() - 1];
            for row in rows.iter_mut().skip(pick.len()) {
                *row = top;
            }
        } else {
            if main_n != used {
                return Err(LoaderOppError::Shape);
            }
            for (state, row) in rows.iter_mut().enumerate().take(used) {
                if main.cells[state] as usize != board.perf_tables
                    || main.sram_cells[state] as usize != board.perf_tables
                {
                    return Err(LoaderOppError::Shape);
                }
                if main.hz[state] != u64::from(row.0) * 1_000_000 {
                    return Err(LoaderOppError::State(state));
                }
                for t in 0..board.perf_tables {
                    row.1[t] = loader_mv(main.core_uv[state][t], row.1[t], slack)
                        .ok_or(LoaderOppError::Voltage(state))?;
                    row.2[t] = loader_mv(main.sram_uv[state][t], row.2[t], slack)
                        .ok_or(LoaderOppError::Voltage(state))?;
                }
            }
        }
        let mut changed = rows[..used]
            .iter()
            .zip(&table[..used])
            .filter(|(a, b)| a != b)
            .count();

        let Some(board_aux) = board.aux_perf_states else {
            return Ok(Self {
                states: rows,
                aux: None,
                loader: Ok(changed),
            });
        };
        let (opps, floor_uv) = aux.ok_or(LoaderOppError::Shape)?;
        let mut aux_rows = *board_aux;
        if opps.states()? != aux_rows.len() || floor_uv % 1000 != 0 {
            return Err(LoaderOppError::Shape);
        }
        let floor = floor_uv / 1000;
        /* One core cell a voltage lane, as many as the board's table has. */
        let lanes = aux_lanes(board_aux);
        for (state, row) in aux_rows.iter_mut().enumerate() {
            if opps.cells[state] as usize != lanes {
                return Err(LoaderOppError::Shape);
            }
            if opps.hz[state] != u64::from(row.0) * 1_000_000 {
                return Err(LoaderOppError::State(state));
            }
            for lane in 0..lanes {
                let core = loader_mv(opps.core_uv[state][lane], row.1[lane], slack)
                    .ok_or(LoaderOppError::Voltage(state))?;
                /* The SRAM rule the board tables follow: the floor, or the core voltage above
                 * it. A floor far from the board's (zero, or misread) shows in the result. */
                let sram = core.max(floor);
                if sram.abs_diff(row.2[lane]) > slack {
                    return Err(LoaderOppError::Voltage(state));
                }
                row.1[lane] = core;
                row.2[lane] = sram;
            }
        }
        changed += aux_rows
            .iter()
            .zip(board_aux.iter())
            .filter(|(a, b)| a != b)
            .count();
        Ok(Self {
            states: rows,
            aux: Some(aux_rows),
            loader: Ok(changed),
        })
    }
}

/// Room for one DT operating-point table's states.
const LOADER_OPPS_MAX: usize = 16;

/// The backing of a [`LoaderOpps`] read from the DT.
struct LoaderOppsBuf {
    n: usize,
    hz: [u64; LOADER_OPPS_MAX],
    core_uv: [[u32; M5_PERF_TABLES]; LOADER_OPPS_MAX],
    sram_uv: [[u32; M5_PERF_TABLES]; LOADER_OPPS_MAX],
    cells: [u32; LOADER_OPPS_MAX],
    sram_cells: [u32; LOADER_OPPS_MAX],
}

impl LoaderOppsBuf {
    /// The operating-point table the phandle property `table` names, read as stock reads it
    /// (`m5_loader_opps`). Heap-allocated so callers stay within the kernel stack budget.
    fn read(dev: *mut bindings::device, table: &CStr) -> kernel::error::Result<KBox<Self>> {
        let mut buf = KBox::init(
            init!(Self {
                n: 0,
                hz: [0; LOADER_OPPS_MAX],
                core_uv: [[0; M5_PERF_TABLES]; LOADER_OPPS_MAX],
                sram_uv: [[0; M5_PERF_TABLES]; LOADER_OPPS_MAX],
                cells: [0; LOADER_OPPS_MAX],
                sram_cells: [0; LOADER_OPPS_MAX],
            }),
            GFP_KERNEL,
        )?;
        let b = &mut *buf;
        b.n = shim::of_read_opp_cells(
            dev,
            table,
            &mut b.hz,
            &mut b.core_uv,
            &mut b.sram_uv,
            &mut b.cells,
            &mut b.sram_cells,
        )?;
        Ok(buf)
    }

    fn opps(&self) -> LoaderOpps<'_> {
        LoaderOpps {
            hz: &self.hz[..self.n],
            core_uv: &self.core_uv[..self.n],
            sram_uv: &self.sram_uv[..self.n],
            cells: &self.cells[..self.n],
            sram_cells: &self.sram_cells[..self.n],
        }
    }
}

impl OppTable {
    /// On a board with its own performance tables, the HW data's rows: the board's states with
    /// the voltages the loader read from this part's ADT into the DT operating points, when
    /// every state and cell of both domains checks out (stock `g17/initdata/m5.rs:43-89`
    /// `m5_perf_rows`, `m5_loader_perf_rows`).
    #[inline(never)]
    pub(crate) fn load_m5_rows(&mut self, dev: *mut bindings::device, board: &M5Board) {
        let Some(table) = board.perf_states else {
            return;
        };
        let Some(mut out) = M5PerfRows::boxed_board_rows(board, table, LoaderOppError::NotFilled)
        else {
            return;
        };
        let main = match LoaderOppsBuf::read(dev, c"operating-points-v2") {
            Ok(main) => main,
            Err(e) if e == ENODEV => {
                out.loader = Err(LoaderOppError::NotFilled);
                self.m5_rows = Some(out);
                return;
            }
            Err(_) => {
                out.loader = Err(LoaderOppError::Shape);
                self.m5_rows = Some(out);
                return;
            }
        };
        /* The AFR domain's table, which the CS domain's must equal (the HW data has one table
         * for both), and their SRAM floor. */
        let aux = (|| -> Result<Option<(KBox<LoaderOppsBuf>, u32)>, LoaderOppError> {
            let afr = match LoaderOppsBuf::read(dev, c"apple,afr-opp") {
                Ok(afr) => afr,
                Err(e) if e == ENODEV => return Ok(None),
                Err(_) => return Err(LoaderOppError::Shape),
            };
            match LoaderOppsBuf::read(dev, c"apple,cs-opp") {
                Ok(cs) => {
                    let (c, a) = (cs.opps(), afr.opps());
                    if c.hz != a.hz || c.cells != a.cells || c.core_uv != a.core_uv {
                        return Err(LoaderOppError::Shape);
                    }
                }
                Err(e) if e == ENODEV => {}
                Err(_) => return Err(LoaderOppError::Shape),
            }
            let mut floor = [0u32; 1];
            if shim::of_read_u32_array(dev, c"apple,csafr-min-sram-microvolt", &mut floor) != 0 {
                return Err(LoaderOppError::Shape);
            }
            Ok(Some((afr, floor[0])))
        })();
        match aux {
            Ok(aux) => out.apply_loader_voltages(
                board,
                table,
                main.opps(),
                aux.as_ref().map(|(afr, floor)| (afr.opps(), *floor)),
            ),
            Err(why) => out.loader = Err(why),
        }
        self.m5_rows = Some(out);
    }

    /// Core and SRAM mV for Classic MAIN voltage lane `lane` at firmware row `row`:
    /// uses cluster `lane` when `lane < self.tables` (for multi-cluster ADT tables),
    /// otherwise cluster 0 (stock `Performance::lane`, `g16/fw/initdata.rs`).
    #[inline]
    pub(crate) fn classic_lane(&self, lane: usize, row: usize) -> (u32, u32) {
        if self.tables > 1 && lane < self.tables && lane < MAX_CLASSIC_CLUSTERS {
            (self.cluster_volt_mv[lane][row], self.cluster_sram_mv[lane][row])
        } else {
            (self.volt_mv[row], self.sram_mv[row])
        }
    }

    /// Load mandatory v2 loader calibration for T6040 (26B123), failing closed on any missing or
    /// invalid property.
    #[inline(never)]
    pub(crate) fn load_t6040_calibration(
        &mut self,
        dev: *mut bindings::device,
        topo: &Topology,
    ) -> Result<(), kernel::error::Error> {
        self.t6040_cal = Some(T6040Calibration::load_boxed(dev, topo)?);
        Ok(())
    }

    #[inline(never)]
    pub(crate) fn load_for_spec_boxed(
        dev: *mut bindings::device,
        spec: &ChipSpec,
        sram_floor_mv: u32,
    ) -> kernel::error::Result<KBox<Self>> {
        let mut opp = KBox::init(
            init!(Self {
                count: 0,
                lanes: 1,
                tables: 1,
                freq_mhz: [0; MAX_OPPS],
                main_aux_freq_mhz: [0; MAX_OPPS],
                volt_mv: [0; MAX_OPPS],
                sram_mv: [0; MAX_OPPS],
                volt1_mv: [0; MAX_OPPS],
                sram1_mv: [0; MAX_OPPS],
                cluster_volt_mv: [[0; MAX_OPPS]; MAX_CLASSIC_CLUSTERS],
                cluster_sram_mv: [[0; MAX_OPPS]; MAX_CLASSIC_CLUSTERS],
                aux_count: 0,
                aux_lanes: 1,
                aux_sram_floor_mv: 0,
                aux_freq_mhz: [0; 16],
                aux_volt0_mv: [0; 16],
                aux_volt1_mv: [0; 16],
                from_live_dt: false,
                cs_dies: 0,
                cs_count: 0,
                cs_sram_floor_mv: [0; 2],
                cs_freq_mhz: [0; 16],
                cs_volt_mv: [[0; 16]; 2],
                afr_dies: 0,
                afr_count: 0,
                afr_sram_floor_mv: [0; 2],
                afr_freq_mhz: [0; 16],
                afr_volt_mv: [[0; 16]; 2],
                memory_controllers: 0,
                power_sample_clks: 0,
                avg_power_filter_tc_ms: 0,
                m5_rows: None,
                m5_mcc_mask: None,
                t6040_cal: None,
            }),
            GFP_KERNEL,
        )?;
        let required_lanes = spec
            .m5
            .filter(|board| board.perf_states.is_none())
            .map(|board| board.perf_tables);
        opp.populate(
            dev,
            spec.has_flag(CHIP_F_ADT_OPPS),
            sram_floor_mv,
            required_lanes,
        );
        Ok(opp)
    }

    /// Without fallback rows, each firmware state needs its original DT index.
    /// Validate both voltage columns before publishing any part of the table.
    pub(super) fn load_main_rows(&mut self, rows: LoaderOpps<'_>, lanes: usize, floor: u32) {
        self.from_live_dt = false;
        self.count = 0;
        if !rows.complete_main(lanes) {
            return;
        }

        let second = usize::from(lanes > 1);
        for (i, &mhz) in M5_STATE_MHZ.iter().enumerate() {
            let voltage = |k: usize| {
                let core = rows.core_uv[i][k] / 1000;
                let sram = rows.sram_uv[i][k] / 1000;
                (core, sram.max(core).max(floor).min(1100))
            };
            self.freq_mhz[i] = mhz;
            (self.volt_mv[i], self.sram_mv[i]) = voltage(0);
            (self.volt1_mv[i], self.sram1_mv[i]) = voltage(second);
        }
        self.lanes = lanes.min(2);
        self.count = M5_STATE_MHZ.len();
        self.from_live_dt = true;
    }

    #[cfg_attr(not(test), allow(dead_code))]
    pub(crate) fn load_for_spec(
        dev: *mut bindings::device,
        spec: &ChipSpec,
        sram_floor_mv: u32,
    ) -> Self {
        let required_lanes = spec
            .m5
            .filter(|board| board.perf_states.is_none())
            .map(|board| board.perf_tables);
        Self::load_with_lanes(
            dev,
            spec.has_flag(CHIP_F_ADT_OPPS),
            sram_floor_mv,
            required_lanes,
        )
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn load(dev: *mut bindings::device, is_classic: bool, sram_floor_mv: u32) -> Self {
        Self::load_with_lanes(dev, is_classic, sram_floor_mv, None)
    }

    #[cfg_attr(not(test), allow(dead_code))]
    fn load_with_lanes(
        dev: *mut bindings::device,
        is_classic: bool,
        sram_floor_mv: u32,
        required_lanes: Option<usize>,
    ) -> Self {
        let mut opp = Self {
            count: 0,
            lanes: 1,
            tables: 1,
            freq_mhz: [0; MAX_OPPS],
            main_aux_freq_mhz: [0; MAX_OPPS],
            volt_mv: [0; MAX_OPPS],
            sram_mv: [0; MAX_OPPS],
            volt1_mv: [0; MAX_OPPS],
            sram1_mv: [0; MAX_OPPS],
            cluster_volt_mv: [[0; MAX_OPPS]; MAX_CLASSIC_CLUSTERS],
            cluster_sram_mv: [[0; MAX_OPPS]; MAX_CLASSIC_CLUSTERS],
            aux_count: 0,
            aux_lanes: 1,
            aux_sram_floor_mv: 0,
            aux_freq_mhz: [0; 16],
            aux_volt0_mv: [0; 16],
            aux_volt1_mv: [0; 16],
            from_live_dt: false,
            cs_dies: 0,
            cs_count: 0,
            cs_sram_floor_mv: [0; 2],
            cs_freq_mhz: [0; 16],
            cs_volt_mv: [[0; 16]; 2],
            afr_dies: 0,
            afr_count: 0,
            afr_sram_floor_mv: [0; 2],
            afr_freq_mhz: [0; 16],
            afr_volt_mv: [[0; 16]; 2],
            memory_controllers: 0,
            power_sample_clks: 0,
            avg_power_filter_tc_ms: 0,
            m5_rows: None,
            m5_mcc_mask: None,
            t6040_cal: None,
        };
        opp.populate(dev, is_classic, sram_floor_mv, required_lanes);
        opp
    }

    #[inline(never)]
    fn load_classic_adt(&mut self) -> bool {
        let Ok(mut adt) = KBox::init(pin_init::zeroed::<shim::AdtGpuClassic>(), GFP_KERNEL) else {
            return false;
        };
        if !shim::adt_read_gpu_classic_into(&mut adt) {
            return false;
        }
        if adt.tables > 1 && adt.rows > 11 {
            return false;
        }
        let n = (adt.rows as usize).min(11).min(MAX_OPPS);
        let tables = (adt.tables as usize).clamp(1, MAX_CLASSIC_CLUSTERS);
        self.tables = tables;
        for i in 0..n {
            self.freq_mhz[i] = adt.freq_mhz[i];
            self.main_aux_freq_mhz[i] = adt.aux_freq_mhz[i];
            for t in 0..tables {
                let v = adt.volt_mv[t][i].clamp(100, 1100);
                let s = adt.sram_mv[t][i].max(v).min(1100);
                self.cluster_volt_mv[t][i] = v;
                self.cluster_sram_mv[t][i] = s;
            }
            self.volt_mv[i] = self.cluster_volt_mv[0][i];
            self.sram_mv[i] = self.cluster_sram_mv[0][i];
            self.volt1_mv[i] = self.cluster_volt_mv[if tables > 1 { 1 } else { 0 }][i];
            self.sram1_mv[i] = self.cluster_sram_mv[if tables > 1 { 1 } else { 0 }][i];
        }
        if (1..=2).contains(&adt.cs_dies) && (2..=16).contains(&adt.cs_count) {
            self.cs_dies = adt.cs_dies as usize;
            self.cs_count = adt.cs_count as usize;
            self.cs_sram_floor_mv = adt.cs_sram_floor_mv;
            self.cs_freq_mhz = adt.cs_freq_mhz;
            self.cs_volt_mv = adt.cs_volt_mv;
        }
        if (1..=2).contains(&adt.afr_dies) && (2..=16).contains(&adt.afr_count) {
            self.afr_dies = adt.afr_dies as usize;
            self.afr_count = adt.afr_count as usize;
            self.afr_sram_floor_mv = adt.afr_sram_floor_mv;
            self.afr_freq_mhz = adt.afr_freq_mhz;
            self.afr_volt_mv = adt.afr_volt_mv;
        }
        self.memory_controllers = adt.memory_controllers;
        self.power_sample_clks = adt.power_sample_clks;
        self.avg_power_filter_tc_ms = adt.avg_power_filter_tc_ms;
        self.count = n;
        self.from_live_dt = true;
        true
    }

    #[inline(never)]
    fn populate(
        &mut self,
        dev: *mut bindings::device,
        is_classic: bool,
        sram_floor_mv: u32,
        required_lanes: Option<usize>,
    ) {
        const DEF_FREQ: [u32; 9] = [0, 338, 444, 618, 796, 924, 1056, 1200, 1380];
        const DEF_VOLT: [u32; 9] = [600, 600, 620, 650, 690, 730, 780, 840, 900];
        const DEF_SRAM: [u32; 9] = [720, 720, 720, 720, 720, 750, 800, 860, 920];
        let opp = self;

        /* Classic 27.2 (G15/G16): prefer preserved bootloader ADT `/arm-io/sgx` first so
         * equal-voltage (aux, main) pairs (14->9 rows on G15S/G15C, 16->10/11 rows on G16G)
         * and per-cluster voltages, CS/AFR tables and MCC count are decoded directly. */
        if is_classic && opp.load_classic_adt() {
            return;
        }

        let (aux_n, aux_lanes, aux_floor) = shim::of_read_aux_opps(
            dev,
            &mut opp.aux_freq_mhz,
            &mut opp.aux_volt0_mv,
            &mut opp.aux_volt1_mv,
        );
        let aux_used = aux_n.min(16);
        if dt_opp_states_populated(&opp.aux_freq_mhz, &opp.aux_volt0_mv, aux_used) {
            opp.aux_count = aux_used;
            opp.aux_lanes = aux_lanes;
            opp.aux_sram_floor_mv = aux_floor;
        } else {
            opp.aux_freq_mhz.fill(0);
            opp.aux_volt0_mv.fill(0);
            opp.aux_volt1_mv.fill(0);
        }

        if let Some(lanes) = required_lanes {
            // A partial table must never fall through to the generic sort and filter.
            if let Ok(buf) = LoaderOppsBuf::read(dev, c"operating-points-v2") {
                opp.load_main_rows(buf.opps(), lanes, sram_floor_mv);
            }
            return;
        }

        let mut raw_f = [0u32; MAX_OPPS];
        let mut raw_v = [0u32; MAX_OPPS];
        let mut raw_s = [0u32; MAX_OPPS];
        let mut raw_v1 = [0u32; MAX_OPPS];
        let mut raw_s1 = [0u32; MAX_OPPS];
        let (raw_n, lanes) = shim::of_read_opps(
            dev,
            &mut raw_f,
            &mut raw_v,
            &mut raw_s,
            &mut raw_v1,
            &mut raw_s1,
        );
        opp.lanes = lanes;

        let raw_used = raw_n.min(MAX_OPPS);
        if raw_used >= 2 {
            /* Preserve DT order when the table already starts with the OFF state,
             * provided the active states are actually populated (not zero placeholders). */
            let has_off = raw_f[0] == 0;
            if has_off && dt_opp_states_populated(&raw_f, &raw_v, raw_used) {
                for i in 0..raw_used {
                    opp.freq_mhz[i] = raw_f[i];
                    opp.volt_mv[i] = raw_v[i].clamp(100, 1100);
                    opp.sram_mv[i] = raw_s[i].max(opp.volt_mv[i]).max(sram_floor_mv).min(1100);
                    opp.volt1_mv[i] = raw_v1[i].clamp(100, 1100);
                    opp.sram1_mv[i] = raw_s1[i].max(opp.volt1_mv[i]).max(sram_floor_mv).min(1100);
                }
                opp.count = raw_used;
                opp.from_live_dt = true;
                return;
            }

            /* Otherwise prepend state 0 (off) and sort active states ascending */
            let mut n = 1usize;
            for i in 0..raw_used {
                if n >= MAX_OPPS {
                    break;
                }
                if raw_f[i] == 0 || raw_f[i] > 3000 || raw_v[i] == 0 {
                    continue;
                }
                let mv = raw_v[i].clamp(100, 1100);
                let mv1 = raw_v1[i].clamp(100, 1100);
                opp.freq_mhz[n] = raw_f[i];
                opp.volt_mv[n] = mv;
                opp.sram_mv[n] = raw_s[i].max(mv).max(sram_floor_mv).min(1100);
                opp.volt1_mv[n] = mv1;
                opp.sram1_mv[n] = raw_s1[i].max(mv1).max(sram_floor_mv).min(1100);
                n += 1;
            }
            if n >= 2 {
                for i in 1..n {
                    for j in (i + 1)..n {
                        if opp.freq_mhz[j] < opp.freq_mhz[i] {
                            opp.freq_mhz.swap(i, j);
                            opp.volt_mv.swap(i, j);
                            opp.sram_mv.swap(i, j);
                            opp.volt1_mv.swap(i, j);
                            opp.sram1_mv.swap(i, j);
                        }
                    }
                }
                opp.freq_mhz[0] = 0;
                opp.volt_mv[0] = opp.volt_mv[1];
                opp.sram_mv[0] = opp.sram_mv[1];
                opp.volt1_mv[0] = opp.volt1_mv[1];
                opp.sram1_mv[0] = opp.sram1_mv[1];
                for i in 2..n {
                    opp.volt_mv[i] = opp.volt_mv[i].max(opp.volt_mv[i - 1]);
                    opp.sram_mv[i] = opp.sram_mv[i].max(opp.volt_mv[i]).max(opp.sram_mv[i - 1]);
                    opp.volt1_mv[i] = opp.volt1_mv[i].max(opp.volt1_mv[i - 1]);
                    opp.sram1_mv[i] = opp.sram1_mv[i]
                        .max(opp.volt1_mv[i])
                        .max(opp.sram1_mv[i - 1]);
                }
                opp.count = n;
                opp.from_live_dt = true;
                return;
            }
        }

        /* Fall back to preserved bootloader ADT `/arm-io/sgx` factory OPP table (e.g. M4 mini J773g) */
        let mut adt_f = [0u32; MAX_OPPS];
        let mut adt_af = [0u32; MAX_OPPS];
        let mut adt_v = [0u32; MAX_OPPS];
        let mut adt_s = [0u32; MAX_OPPS];
        let adt_n = shim::adt_read_gpu_opps(&mut adt_f, &mut adt_af, &mut adt_v, &mut adt_s);
        if adt_n >= 2 {
            let n = adt_n.min(MAX_OPPS);
            for i in 0..n {
                opp.freq_mhz[i] = adt_f[i];
                opp.main_aux_freq_mhz[i] = adt_af[i];
                opp.volt_mv[i] = adt_v[i].clamp(100, 1100);
                opp.sram_mv[i] = adt_s[i].max(opp.volt_mv[i]).min(1100);
                opp.volt1_mv[i] = opp.volt_mv[i];
                opp.sram1_mv[i] = opp.sram_mv[i];
            }
            opp.count = n;
            return;
        }

        opp.count = DEF_FREQ.len();
        for i in 0..DEF_FREQ.len() {
            opp.freq_mhz[i] = DEF_FREQ[i];
            opp.volt_mv[i] = DEF_VOLT[i];
            opp.sram_mv[i] = DEF_SRAM[i].max(sram_floor_mv);
            opp.volt1_mv[i] = DEF_VOLT[i];
            opp.sram1_mv[i] = DEF_SRAM[i].max(sram_floor_mv);
        }
    }

    /// M5 firmware requires both a populated main GPU OPP table and a CS/AFR auxiliary table
    /// (from the boot loader's live DT/ADT handoff or validated `m5_rows`); booting M5 firmware
    /// with the generic fallback OPPs or an empty auxiliary table crashes firmware on probe.
    pub(crate) fn m5_has_valid_opps(&self) -> bool {
        self.m5_rows.is_some()
            || (self.from_live_dt
                && self.count == M5_STATE_MHZ.len()
                && self.aux_count == M5_STATE_MHZ.len())
    }

    /// Derive Classic power-sampling wire parameters `(power_sample_clks, power_sample_us,
    /// filter_samples)` from live ADT properties at the 24 MHz Apple Silicon system counter.
    /// Returns `None` if either property is absent/zero or yields fewer than 2 filter samples.
    pub(crate) fn classic_power_sampling(&self) -> Option<(u32, u32, u32)> {
        if self.power_sample_clks == 0 || self.avg_power_filter_tc_ms == 0 {
            return None;
        }
        let us = u32::try_from((u64::from(self.power_sample_clks) * 1_000_000) / 24_000_000).ok()?;
        if us == 0 {
            return None;
        }
        let samples = u32::try_from((u64::from(self.avg_power_filter_tc_ms) * 1000) / u64::from(us))
            .ok()?;
        if samples < 2 || samples.checked_mul(4).is_none() {
            return None;
        }
        Some((self.power_sample_clks, us, samples))
    }
}
