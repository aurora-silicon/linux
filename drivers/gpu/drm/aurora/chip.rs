// SPDX-License-Identifier: GPL-2.0-only

//! Data-driven Apple Silicon GPU chip specifications (M1–M6 + A18 Pro),
//! live SGX MMIO topology discovery, DT OPP loading, and lockless GPU clock.

#![allow(dead_code)]

use crate::regs;
use crate::shim;
use kernel::bindings;
use kernel::uapi;

pub(crate) const PAGE_SHIFT: u32 = 14;
pub(crate) const PAGE_SIZE: usize = 1 << PAGE_SHIFT;
pub(crate) const PAGE_MASK: u64 = !((PAGE_SIZE as u64) - 1);

pub(crate) const MAX_ASIDS: usize = 64;
pub(crate) const MAX_QIDS: u32 = 128;
pub(crate) const MAX_CLUSTERS: usize = 64;
pub(crate) const MAX_DIES: u32 = 4;
/// Largest share of a device-wide pool that one DRM file may hold: half. Entries count against
/// the file while they are out of the pool, quarantined ones included, so one file cannot take
/// a whole pool. This is a per-file limit only: a process that opens several files of the
/// device gets a share in each.
pub(crate) const fn per_file_share(pool: usize) -> usize {
    pool / 2
}

/// Every queue holds one compute QID (a Classic compute pipe or an SKSM compute graph slot)
/// for its lifetime, so the per-file queue cap is a share of the smaller of those pools.
pub(crate) const MAX_QUEUES_PER_FILE: u32 = per_file_share(
    if crate::fw::CLASSIC_COMP_MAX_PIPES < crate::fw::SKSM_COMP_GRAPH_SLOTS {
        crate::fw::CLASSIC_COMP_MAX_PIPES
    } else {
        crate::fw::SKSM_COMP_GRAPH_SLOTS
    },
) as u32;
pub(crate) const MAX_IN_FLIGHT: u32 = 64;
pub(crate) const MIN_RING_BYTES: u32 = 16384;
pub(crate) const MAX_RING_BYTES: u32 = 4 * 1024 * 1024;
pub(crate) const DEFAULT_RING_BYTES: u32 = 65536;
pub(crate) const MAX_OPPS: usize = 32;

const VM_START_DEFAULT: u64 = 0x0000_0000_0000_4000;
const VM_END_39BIT: u64 = 0x0000_007f_fff0_0000;
const VM_END_42BIT: u64 = 0x0000_02ff_fff8_0000;
const VM_KERNEL_MIN_DEFAULT: u64 = 0x0000_0002_0000_0000;
const TTB1_BASE_39BIT: u64 = 0xffff_ff80_0000_0000;
const HOST_VA_39BIT: u64 = 0xffff_ffa0_0000_0000;
const TTB1_BASE_42BIT: u64 = 0xffff_fc00_0000_0000;
const HOST_VA_42BIT: u64 = 0xffff_fc20_0000_0000;
const SPARSE_RO_OFFSET_G17: u64 = 0x0000_0040_0000_0000;

/* Chip behavior flags (purely architectural capabilities & firmware protocols) */
pub(crate) const CHIP_F_PACKED_PARAMS: u32 = 1 << 0;
pub(crate) const CHIP_F_SCRATCHRAM_RING: u32 = 1 << 1;
pub(crate) const CHIP_F_DUAL_ASC: u32 = 1 << 2;
pub(crate) const CHIP_F_RAY_TRAVERSAL: u32 = 1 << 3;
pub(crate) const CHIP_F_SHARED_RO_SPARSE: u32 = 1 << 4;
pub(crate) const CHIP_F_PERSISTENT_GATING: u32 = 1 << 5;
pub(crate) const CHIP_F_TYPED_DEPS: u32 = 1 << 6;
pub(crate) const CHIP_F_CLEAN_TABLES: u32 = 1 << 7;
pub(crate) const CHIP_F_PAGE_TLBI: u32 = 1 << 8;
pub(crate) const CHIP_F_FABRIC_BRIDGE: u32 = 1 << 9;
pub(crate) const CHIP_F_M5_FW_PREP: u32 = 1 << 10;
pub(crate) const CHIP_F_COPROC_BUFFERS: u32 = 1 << 11;
pub(crate) const CHIP_F_MAP_KERN_TO_USER: u32 = 1 << 12;
pub(crate) const CHIP_F_G17_PIPE2_RENDER: u32 = 1 << 13;
pub(crate) const CHIP_F_AXI2AF: u32 = 1 << 14;
pub(crate) const CHIP_F_PMP_GPU_PREP: u32 = 1 << 15;
pub(crate) const CHIP_F_SKSM_AWAIT_ACK: u32 = 1 << 16;
pub(crate) const CHIP_F_CLASSIC_G15_PWR: u32 = 1 << 17;
pub(crate) const CHIP_F_ABI_FIXED_26_6: u32 = 1 << 18;
pub(crate) const CHIP_F_REFINE_BY_HW_ID: u32 = 1 << 19;
/// M5 compute packets plan their private-memory pool and resource words from the listed
/// dispatch storage (`DRM_AURORA_FEAT_COMPUTE_RESOURCES`). Set where the compute pool's
/// block size and address inventory (`SKSM_M5_RENDER_BLOCK_BYTES`,
/// `SKSM_M5_RENDER_DIR_ENTRIES`) are this part's (stock J714 `render_pool`).
pub(crate) const CHIP_F_M5_COMPUTE_RESOURCES: u32 = 1 << 20;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum DoorbellKind {
    Mailbox,
    HostPort,
    KsmfeDirect,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum TvbMode {
    Legacy,
    Uma,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum UatMode {
    PplHandoff,
    PublishedRoots,
    NoPeerRoots,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum ClassicWireAbi {
    None,
    G15,
    G16,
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
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct MmioProfile {
    pub(crate) windows: &'static [MmioWin],
    pub(crate) max_slots: u8,
    pub(crate) force_rw_pte: bool,
    pub(crate) empty_rw_mask: u64,
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct ChipSpec {
    pub(crate) name: &'static str,
    pub(crate) compatible: &'static str,
    pub(crate) chip_id: u32,
    pub(crate) gpu_gen: u32,
    pub(crate) gpu_variant: u32,
    pub(crate) hal_gen: u32,
    pub(crate) sched_tier: u32,
    pub(crate) doorbell_kind: DoorbellKind,
    pub(crate) tvb_mode: TvbMode,
    pub(crate) uat_mode: UatMode,
    pub(crate) classic_abi: ClassicWireAbi,
    pub(crate) host_block: HostBlockMode,
    pub(crate) flags: u32,
    pub(crate) ias_bits: u8,
    pub(crate) oas_bits: u8,
    pub(crate) first_user_asid: u32,
    pub(crate) last_user_asid: u32,
    pub(crate) max_qids: u32,
    pub(crate) max_tile_buffer_bytes: u32,
    pub(crate) max_mesh_workgroups: u32,
    pub(crate) max_power_budget: u32,
    pub(crate) vm_start: u64,
    pub(crate) vm_end: u64,
    pub(crate) vm_kernel_min_size: u64,
    pub(crate) ttb1_base: u64,
    pub(crate) fw_host_va_base: u64,
    pub(crate) sparse_ro_offset: u64,
    pub(crate) secondary_root_offset: u64,
    pub(crate) hostport_tag_base: u64,
    pub(crate) hostport_qid_shift: u32,
    pub(crate) ksmfe_kick_base: usize,
    pub(crate) kick_validate_off: usize,
    pub(crate) default_sgx_phys: u64,
    pub(crate) mmio: &'static MmioProfile,
    pub(crate) aon_ptd_records: &'static [[u32; 3]],
}

impl ChipSpec {
    /// Number of ASIDs (one per VM) available to clients.
    #[inline]
    pub(crate) const fn user_asid_count(&self) -> usize {
        (self.last_user_asid - self.first_user_asid + 1) as usize
    }

    #[inline]
    pub(crate) const fn has_flag(&self, f: u32) -> bool {
        (self.flags & f) != 0
    }

    #[inline]
    pub(crate) const fn is_classic(&self) -> bool {
        self.sched_tier == uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_CLASSIC
    }

    #[inline]
    pub(crate) const fn is_classic_g15(&self) -> bool {
        matches!(self.classic_abi, ClassicWireAbi::G15)
    }

    #[inline]
    pub(crate) const fn is_classic_g16(&self) -> bool {
        matches!(self.classic_abi, ClassicWireAbi::G16)
    }

    #[inline]
    pub(crate) const fn is_multicluster_host_block(&self) -> bool {
        matches!(self.host_block, HostBlockMode::MultiCluster3)
    }

    #[inline]
    pub(crate) const fn is_m5_family(&self) -> bool {
        self.hal_gen >= 300
    }
}

const TIER_CLASSIC: u32 = uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_CLASSIC;
const TIER_HAL200: u32 = uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL200;
const TIER_HAL300: u32 = uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL300;
const TIER_HAL400: u32 = uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL400;

/* Declarative SoC MMIO register-map profiles (SGX-relative entries use live DT sgx.phys) */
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
    }
}

static MMIO_G13G_WINS: [MmioWin; 14] = [
    w(0, 1, true, false, 0x2_3b10_4000, 0x04000, 0, 0),
    w(1, 1, false, false, 0x2_3b2e_8000, 0x01000, 0, 0),
    w(2, 1, true, false, 0x2_3bc0_0000, 0x01000, 0, 0),
    w(3, 1, true, false, 0x2_0000_4000, 0x50000, 0, 0),
    w(5, 1, true, false, 0x2_3b73_8000, 0x01000, 0, 0),
    w(12, 1, true, false, 0x2_6b45_c000, 0x04000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x20000, 0, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x0c000, 0, 0x00d0_4000),
    w(32, 1, true, true, 0x00d6_1000, 0x01000, 0, 0x00d6_1000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(37, 1, true, true, 0x00e1_0000, 0x01000, 0, 0x00e1_0000),
    w(38, 1, true, true, 0x00d1_8000, 0x04000, 0, 0x00d1_8000),
    w(40, 1, true, true, 0x00d0_0000, 0x04000, 0, 0x00d0_0000),
    w(44, 1, true, true, 0x00d8_0000, 0x05000, 0, 0),
];
static MMIO_PROFILE_G13G: MmioProfile = MmioProfile {
    windows: &MMIO_G13G_WINS,
    max_slots: 60,
    force_rw_pte: false,
    empty_rw_mask: (1u64 << 6)
        | (3u64 << 7)
        | (7u64 << 25)
        | (1u64 << 33)
        | (3u64 << 35)
        | (1u64 << 39)
        | (3u64 << 42)
        | (0xfu64 << 45)
        | (0xfu64 << 52)
        | (1u64 << 58),
};

static MMIO_G14G_WINS: [MmioWin; 15] = [
    w(0, 1, true, false, 0x2_3b0c_4000, 0x04000, 0, 0),
    w(1, 1, false, false, 0x2_3b2c_0000, 0x01000, 0, 0),
    w(3, 1, true, false, 0x2_00f0_4000, 0x18000, 0, 0),
    w(8, 1, true, false, 0x2_7d05_0000, 0x04000, 0, 0),
    w(9, 1, true, false, 0x2_3b3d_0000, 0x01000, 0, 0),
    w(10, 1, false, false, 0x2_3b3c_0000, 0x01000, 0, 0),
    w(12, 1, true, false, 0x2_6b45_c000, 0x04000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x20000, 0, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x0c000, 0, 0x00d0_4000),
    w(32, 1, true, true, 0x00d6_1000, 0x01000, 0, 0x00d6_1000),
    w(33, 1, true, true, 0x00e0_c000, 0x04000, 0, 0x00e0_c000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(37, 1, true, true, 0x00e1_0000, 0x01000, 0, 0x00e1_0000),
    w(40, 1, true, true, 0x00d0_0000, 0x04000, 0, 0x00d0_0000),
    w(44, 1, true, true, 0x00d8_0000, 0x08000, 0, 0),
];
static MMIO_PROFILE_G14G: MmioProfile = MmioProfile {
    windows: &MMIO_G14G_WINS,
    max_slots: 60,
    force_rw_pte: false,
    empty_rw_mask: (1u64 << 2)
        | (7u64 << 5)
        | (7u64 << 25)
        | (3u64 << 35)
        | (3u64 << 38)
        | (3u64 << 42)
        | (0xfu64 << 45)
        | (0xfu64 << 52)
        | (1u64 << 58),
};

static MMIO_G14X_WINS: [MmioWin; 20] = [
    w(0, 1, true, false, 0x2_8e10_6000, 0x04000, 0, 0),
    w(1, 1, false, false, 0x2_8e46_0000, 0x04000, 0, 0),
    w(3, 1, true, false, 0x2_001c_4000, 0x18000, 0, 0),
    w(4, 1, false, false, 0x2_8e11_8000, 0x04000, 0, 0),
    w(9, 1, true, false, 0x2_8e3d_0000, 0x04000, 0, 0),
    w(10, 1, false, false, 0x2_8e3c_0000, 0x04000, 0, 0),
    w(11, 1, true, false, 0x2_8e3d_8000, 0x04000, 0, 0),
    w(12, 1, true, false, 0x2_8545_c000, 0x04000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x20000, 0, 0),
    w(18, 1, true, true, 0x00ea_c000, 0x04000, 0, 0),
    w(31, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(33, 1, true, true, 0x00d5_0000, 0x04000, 0, 0x00d5_0000),
    w(34, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(36, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(37, 1, true, true, 0x00d6_0000, 0x20000, 0, 0x00d6_0000),
    w(38, 1, true, true, 0x00d4_4000, 0x04000, 0, 0x00d4_4000),
    w(39, 1, true, true, 0x00d4_c000, 0x00200, 0, 0x00d4_c000),
    w(40, 1, true, true, 0x00e4_0000, 0x04000, 0, 0x00e4_0000),
    w(42, 1, true, true, 0x00e0_0000, 0x04000, 0, 0x00e0_0000),
    w(44, 1, true, true, 0x00e0_8000, 0x08000, 0, 0),
];
static MMIO_PROFILE_G14X: MmioProfile = MmioProfile {
    windows: &MMIO_G14X_WINS,
    max_slots: 60,
    force_rw_pte: false,
    empty_rw_mask: (1u64 << 2)
        | (0xfu64 << 5)
        | (7u64 << 25)
        | (1u64 << 32)
        | (1u64 << 35)
        | (1u64 << 43)
        | (0xfu64 << 45)
        | (0xfu64 << 52)
        | (1u64 << 58),
};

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

static MMIO_G16S_WINS: [MmioWin; 25] = [
    w(0, 1, true, false, 0x5_0241_4000, 0x04000, 0, 0),
    w(3, 4, true, false, 0x2_201c_4000, 0x18000, 0x2000000, 0),
    w(4, 1, false, false, 0x5_0244_c000, 0x04000, 0, 0),
    w(9, 1, true, false, 0x5_003d_0000, 0x04000, 0, 0),
    w(10, 1, false, false, 0x5_003c_0000, 0x04000, 0, 0),
    w(11, 1, true, false, 0x5_003d_8000, 0x04000, 0, 0),
    w(12, 1, true, false, 0x4_8565_c000, 0x04000, 0, 0),
    w(14, 1, false, false, 0x5_0040_0000, 0x10000, 0, 0),
    w(15, 1, false, false, 0x5_0cdc_0000, 0x04000, 0, 0),
    w(17, 1, true, true, 0x0000_0000, 0x21400, 0, 0),
    w(20, 4, true, true, 0x0300_0000, 0x40000, 0x200000, 0),
    w(22, 1, true, true, 0x0100_0000, 0x08000, 0, 0),
    w(26, 1, true, true, 0x00d0_4000, 0x08000, 0, 0x00d0_4000),
    w(28, 1, true, true, 0x00d5_8000, 0x08000, 0, 0x00d5_8000),
    w(29, 1, true, true, 0x00d1_0000, 0x04000, 0, 0x00d1_0000),
    w(31, 1, true, true, 0x00d4_0000, 0x04000, 0, 0x00d4_0000),
    w(32, 1, true, true, 0x00d6_0000, 0x20000, 0, 0x00d6_0000),
    w(33, 1, true, true, 0x00d4_4000, 0x04000, 0, 0x00d4_4000),
    w(34, 1, true, true, 0x00d4_c000, 0x00200, 0, 0x00d4_c000),
    w(35, 1, true, true, 0x00e0_0000, 0x04000, 0, 0x00e0_0000),
    w(37, 1, true, true, 0x00e4_0000, 0x04000, 0, 0x00e4_0000),
    w(39, 1, true, true, 0x00e0_8000, 0x08000, 0, 0),
    w(40, 1, true, true, 0x00e1_c000, 0x04000, 0, 0x00e1_c000),
    w(41, 1, true, true, 0x00e1_f800, 0x04000, 0, 0),
    w(43, 1, true, true, 0x00e6_0000, 0x00058, 0, 0x00e6_0000),
];
static MMIO_PROFILE_G16S: MmioProfile = MmioProfile {
    windows: &MMIO_G16S_WINS,
    max_slots: 53,
    force_rw_pte: true,
    empty_rw_mask: 0,
};

static MMIO_G16C_WINS: [MmioWin; 25] = {
    let mut wins = MMIO_G16S_WINS;
    wins[1].instances = 8;
    wins
};
static MMIO_PROFILE_G16C: MmioProfile = MmioProfile {
    windows: &MMIO_G16C_WINS,
    max_slots: 53,
    force_rw_pte: true,
    empty_rw_mask: 0,
};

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
    empty_rw_mask: (1u64 << 2)
        | (7u64 << 5)
        | (7u64 << 25)
        | (1u64 << 35)
        | (3u64 << 38)
        | (3u64 << 42)
        | (1u64 << 45)
        | (1u64 << 48)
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

static MMIO_G17C_WINS: [MmioWin; 30] = {
    let mut wins = MMIO_G17S_WINS;
    wins[1].instances = 8;
    wins[1].stride = 0x200_0000;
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

static MMIO_G17D_WINS: [MmioWin; 32] = {
    let mut wins = [w(0, 0, false, false, 0, 0, 0, 0); 32];
    let mut i = 0;
    while i < 30 {
        wins[i] = MMIO_G17C_WINS[i];
        i += 1;
    }
    wins[11].instances = 8;
    wins[30] = w(13, 1, true, false, 0x45_0965_c000, 0x04000, 0, 0);
    wins[31] = w(59, 4, true, true, 0x0358_0000, 0x60000, 0x200000, 0);
    wins
};
static MMIO_PROFILE_G17D: MmioProfile = MmioProfile {
    windows: &MMIO_G17D_WINS,
    max_slots: 60,
    force_rw_pte: true,
    empty_rw_mask: 0,
};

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
    force_rw_pte: true,
    empty_rw_mask: (1u64 << 2)
        | (0xfu64 << 5)
        | (7u64 << 25)
        | (3u64 << 38)
        | (3u64 << 42)
        | (1u64 << 45)
        | (3u64 << 47)
        | (0xfu64 << 52)
        | (1u64 << 58),
};

static AON_PTD_EMPTY: [[u32; 3]; 0] = [];
static AON_PTD_G17G: [[u32; 3]; 1] = [[0x6730_5452, 0x001d_0001, 0x0000_1401]];
static AON_PTD_G17S: [[u32; 3]; 3] = [
    [0x6730_5452, 0x0079_0001, 0x0000_1401],
    [0x6731_5452, 0x00bc_0001, 0x0000_1401],
    [0x7230_5452, 0x00ce_0001, 0x0000_1401],
];
static AON_PTD_G17C: [[u32; 3]; 3] = [
    [0x6730_5452, 0x0058_0001, 0x0000_1401],
    [0x6731_5452, 0x00a3_0001, 0x0000_1401],
    [0x7230_5452, 0x00b8_0001, 0x0000_1401],
];
static AON_PTD_G17D: [[u32; 3]; 6] = [
    [0x6730_5452, 0x019f_0001, 0x0000_1401],
    [0x6731_5452, 0x01bb_0001, 0x0000_1401],
    [0x6732_5452, 0x00a7_0001, 0x0000_1401],
    [0x6733_5452, 0x00c3_0001, 0x0000_1401],
    [0x7230_5452, 0x0113_0001, 0x0000_1401],
    [0x7231_5452, 0x001b_0001, 0x0000_1401],
];

const fn classic_39(
    name: &'static str,
    compatible: &'static str,
    chip_id: u32,
    gpu_gen: u32,
    variant: char,
    oas_bits: u8,
    extra_flags: u32,
    default_sgx_phys: u64,
    mmio: &'static MmioProfile,
) -> ChipSpec {
    ChipSpec {
        name,
        compatible,
        chip_id,
        gpu_gen,
        gpu_variant: variant as u32,
        hal_gen: 100,
        sched_tier: TIER_CLASSIC,
        doorbell_kind: DoorbellKind::Mailbox,
        tvb_mode: TvbMode::Legacy,
        uat_mode: UatMode::PplHandoff,
        classic_abi: ClassicWireAbi::G15,
        host_block: HostBlockMode::Standard13,
        flags: CHIP_F_MAP_KERN_TO_USER | extra_flags,
        ias_bits: 39,
        oas_bits,
        first_user_asid: 1,
        last_user_asid: 63,
        max_qids: 0,
        max_tile_buffer_bytes: 32768,
        max_mesh_workgroups: 0,
        max_power_budget: 0,
        vm_start: VM_START_DEFAULT,
        vm_end: VM_END_39BIT,
        vm_kernel_min_size: VM_KERNEL_MIN_DEFAULT,
        ttb1_base: TTB1_BASE_39BIT,
        fw_host_va_base: HOST_VA_39BIT,
        sparse_ro_offset: 0,
        secondary_root_offset: 0,
        hostport_tag_base: 0,
        hostport_qid_shift: 0,
        ksmfe_kick_base: 0,
        kick_validate_off: 0,
        default_sgx_phys,
        mmio,
        aon_ptd_records: &AON_PTD_EMPTY,
    }
}

#[allow(clippy::too_many_arguments)]
const fn classic_42(
    name: &'static str,
    compatible: &'static str,
    chip_id: u32,
    gpu_gen: u32,
    variant: char,
    hal_gen: u32,
    classic_abi: ClassicWireAbi,
    host_block: HostBlockMode,
    max_tile: u32,
    extra_flags: u32,
    default_sgx_phys: u64,
    mmio: &'static MmioProfile,
) -> ChipSpec {
    ChipSpec {
        name,
        compatible,
        chip_id,
        gpu_gen,
        gpu_variant: variant as u32,
        hal_gen,
        sched_tier: TIER_CLASSIC,
        doorbell_kind: DoorbellKind::Mailbox,
        tvb_mode: TvbMode::Uma,
        uat_mode: UatMode::PplHandoff,
        classic_abi,
        host_block,
        flags: CHIP_F_SCRATCHRAM_RING
            | CHIP_F_RAY_TRAVERSAL
            | CHIP_F_CLEAN_TABLES
            | CHIP_F_COPROC_BUFFERS
            | extra_flags,
        ias_bits: 42,
        oas_bits: 42,
        first_user_asid: 1,
        last_user_asid: 63,
        max_qids: 0,
        max_tile_buffer_bytes: max_tile,
        max_mesh_workgroups: 1024,
        max_power_budget: 0,
        vm_start: VM_START_DEFAULT,
        vm_end: VM_END_42BIT,
        vm_kernel_min_size: VM_KERNEL_MIN_DEFAULT,
        ttb1_base: TTB1_BASE_42BIT,
        fw_host_va_base: HOST_VA_42BIT,
        sparse_ro_offset: 0,
        secondary_root_offset: 0,
        hostport_tag_base: 0,
        hostport_qid_shift: 0,
        ksmfe_kick_base: 0,
        kick_validate_off: 0,
        default_sgx_phys,
        mmio,
        aon_ptd_records: &AON_PTD_EMPTY,
    }
}

#[allow(clippy::too_many_arguments)]
const fn sksm_spec(
    name: &'static str,
    compatible: &'static str,
    chip_id: u32,
    gpu_gen: u32,
    variant: char,
    hal_gen: u32,
    sched_tier: u32,
    flags: u32,
    first_asid: u32,
    last_asid: u32,
    sparse_ro: u64,
    sec_root_off: u64,
    tag_base: u64,
    qid_shift: u32,
    max_power_budget: u32,
    default_sgx_phys: u64,
    mmio: &'static MmioProfile,
    aon_ptd_records: &'static [[u32; 3]],
) -> ChipSpec {
    let is_hal400 = hal_gen >= 400;
    ChipSpec {
        name,
        compatible,
        chip_id,
        gpu_gen,
        gpu_variant: variant as u32,
        hal_gen,
        sched_tier,
        doorbell_kind: if is_hal400 {
            DoorbellKind::KsmfeDirect
        } else {
            DoorbellKind::HostPort
        },
        tvb_mode: TvbMode::Uma,
        uat_mode: if is_hal400 {
            UatMode::NoPeerRoots
        } else {
            UatMode::PublishedRoots
        },
        classic_abi: ClassicWireAbi::None,
        host_block: HostBlockMode::None,
        flags,
        ias_bits: 42,
        oas_bits: 42,
        first_user_asid: first_asid,
        last_user_asid: last_asid,
        max_qids: MAX_QIDS,
        max_tile_buffer_bytes: 65536,
        max_mesh_workgroups: if hal_gen >= 300 { 2048 } else { 1024 },
        max_power_budget,
        vm_start: VM_START_DEFAULT,
        vm_end: VM_END_42BIT,
        vm_kernel_min_size: VM_KERNEL_MIN_DEFAULT,
        ttb1_base: TTB1_BASE_42BIT,
        fw_host_va_base: HOST_VA_42BIT,
        sparse_ro_offset: sparse_ro,
        secondary_root_offset: sec_root_off,
        hostport_tag_base: tag_base,
        hostport_qid_shift: qid_shift,
        ksmfe_kick_base: if is_hal400 {
            regs::SKSM_HAL400_KICK_BASE
        } else {
            0
        },
        kick_validate_off: if is_hal400 {
            regs::SKSM_HAL400_VALIDATE_OFF
        } else {
            regs::KSM_REG_RUN_SET_LO
        },
        default_sgx_phys,
        mmio,
        aon_ptd_records,
    }
}

pub(crate) static CHIPS: [ChipSpec; 20] = [
    classic_39(
        "Apple G13G (M1)",
        "apple,agx-t8103",
        0x8103,
        13,
        'G',
        40,
        CHIP_F_PACKED_PARAMS,
        0x02_0400_0000,
        &MMIO_PROFILE_G13G,
    ),
    classic_39(
        "Apple G13S (M1 Pro)",
        "apple,agx-t6000",
        0x6000,
        13,
        'S',
        42,
        0,
        0x02_0400_0000,
        &MMIO_PROFILE_G13G,
    ),
    classic_39(
        "Apple G13C (M1 Max)",
        "apple,agx-t6001",
        0x6001,
        13,
        'C',
        42,
        0,
        0x02_0400_0000,
        &MMIO_PROFILE_G13G,
    ),
    classic_39(
        "Apple G13D (M1 Ultra)",
        "apple,agx-t6002",
        0x6002,
        13,
        'D',
        42,
        0,
        0x02_0400_0000,
        &MMIO_PROFILE_G13G,
    ),
    classic_39(
        "Apple G14G (M2)",
        "apple,agx-t8112",
        0x8112,
        14,
        'G',
        40,
        CHIP_F_PACKED_PARAMS,
        0x02_0400_0000,
        &MMIO_PROFILE_G14G,
    ),
    classic_39(
        "Apple G14S (M2 Pro)",
        "apple,agx-t6020",
        0x6020,
        14,
        'S',
        42,
        0,
        0x02_0400_0000,
        &MMIO_PROFILE_G14X,
    ),
    classic_39(
        "Apple G14C (M2 Max)",
        "apple,agx-t6021",
        0x6021,
        14,
        'C',
        42,
        0,
        0x02_0400_0000,
        &MMIO_PROFILE_G14X,
    ),
    classic_39(
        "Apple G14D (M2 Ultra)",
        "apple,agx-t6022",
        0x6022,
        14,
        'D',
        42,
        0,
        0x02_0400_0000,
        &MMIO_PROFILE_G14X,
    ),
    classic_42(
        "Apple G15G (M3)",
        "apple,agx-t8122",
        0x8122,
        15,
        'G',
        100,
        ClassicWireAbi::G15,
        HostBlockMode::Standard13,
        49152,
        CHIP_F_CLASSIC_G15_PWR,
        0x02_9000_0000,
        &MMIO_PROFILE_G15G,
    ),
    classic_42(
        "Apple G15S (M3 Pro)",
        "apple,agx-t6030",
        0x6030,
        15,
        'S',
        100,
        ClassicWireAbi::G15,
        HostBlockMode::MultiCluster3,
        49152,
        0,
        0x02_9000_0000,
        &MMIO_PROFILE_G15X,
    ),
    classic_42(
        "Apple G15C (M3 Max)",
        "apple,agx-t6031",
        0x6031,
        15,
        'C',
        100,
        ClassicWireAbi::G15,
        HostBlockMode::MultiCluster3,
        49152,
        0,
        0x02_9000_0000,
        &MMIO_PROFILE_G15X,
    ),
    classic_42(
        "Apple G16G (M4)",
        "apple,agx-t8132",
        0x8132,
        16,
        'G',
        200,
        ClassicWireAbi::G16,
        HostBlockMode::Standard13,
        65536,
        CHIP_F_AXI2AF | CHIP_F_PMP_GPU_PREP,
        0x03_0000_0000,
        &MMIO_PROFILE_G16G,
    ),
    sksm_spec(
        "Apple G16S (M4 Pro)",
        "apple,agx-t6040",
        0x6040,
        16,
        'S',
        200,
        TIER_HAL200,
        CHIP_F_RAY_TRAVERSAL | CHIP_F_CLEAN_TABLES | CHIP_F_PAGE_TLBI | CHIP_F_COPROC_BUFFERS,
        5,
        62,
        0,
        0,
        regs::SKSM_TAG_HAL200,
        regs::SKSM_SHIFT_HAL200,
        0,
        0x02_8800_0000,
        &MMIO_PROFILE_G16S,
        &AON_PTD_EMPTY,
    ),
    sksm_spec(
        "Apple G16C (M4 Max)",
        "apple,agx-t6041",
        0x6041,
        16,
        'C',
        200,
        TIER_HAL200,
        CHIP_F_RAY_TRAVERSAL | CHIP_F_CLEAN_TABLES | CHIP_F_PAGE_TLBI | CHIP_F_COPROC_BUFFERS,
        5,
        62,
        0,
        0,
        regs::SKSM_TAG_HAL200,
        regs::SKSM_SHIFT_HAL200,
        0,
        0x02_8800_0000,
        &MMIO_PROFILE_G16C,
        &AON_PTD_EMPTY,
    ),
    sksm_spec(
        "Apple G17P (A18 Pro)",
        "apple,agx-t8140",
        0x8140,
        17,
        'P',
        200,
        TIER_HAL200,
        CHIP_F_DUAL_ASC
            | CHIP_F_RAY_TRAVERSAL
            | CHIP_F_FABRIC_BRIDGE
            | CHIP_F_COPROC_BUFFERS
            | CHIP_F_SKSM_AWAIT_ACK
            | CHIP_F_ABI_FIXED_26_6,
        5,
        62,
        0,
        0x40000,
        regs::SKSM_TAG_HAL200,
        regs::SKSM_SHIFT_HAL200,
        0,
        0x04_8000_0000,
        &MMIO_PROFILE_G17P,
        &AON_PTD_EMPTY,
    ),
    sksm_spec(
        "Apple G17G (M5)",
        "apple,agx-t8142",
        0x8142,
        17,
        'G',
        300,
        TIER_HAL300,
        CHIP_F_DUAL_ASC
            | CHIP_F_RAY_TRAVERSAL
            | CHIP_F_SHARED_RO_SPARSE
            | CHIP_F_PERSISTENT_GATING
            | CHIP_F_TYPED_DEPS
            | CHIP_F_M5_FW_PREP
            | CHIP_F_COPROC_BUFFERS
            | CHIP_F_SKSM_AWAIT_ACK,
        5,
        62,
        SPARSE_RO_OFFSET_G17,
        0x40000,
        regs::SKSM_TAG_HAL300_G,
        regs::SKSM_SHIFT_HAL300,
        0x0001_8244,
        0x05_8000_0000,
        &MMIO_PROFILE_G17G,
        &AON_PTD_G17G,
    ),
    sksm_spec(
        "Apple G17S (M5 Pro)",
        "apple,agx-g17s",
        0x6050,
        17,
        'S',
        300,
        TIER_HAL300,
        CHIP_F_DUAL_ASC
            | CHIP_F_RAY_TRAVERSAL
            | CHIP_F_SHARED_RO_SPARSE
            | CHIP_F_PERSISTENT_GATING
            | CHIP_F_TYPED_DEPS
            | CHIP_F_CLEAN_TABLES
            | CHIP_F_M5_FW_PREP
            | CHIP_F_COPROC_BUFFERS
            | CHIP_F_G17_PIPE2_RENDER
            | CHIP_F_SKSM_AWAIT_ACK
            | CHIP_F_REFINE_BY_HW_ID
            | CHIP_F_M5_COMPUTE_RESOURCES,
        5,
        62,
        SPARSE_RO_OFFSET_G17,
        0x40000,
        regs::SKSM_TAG_HAL300_X,
        regs::SKSM_SHIFT_HAL300,
        0x0001_8244,
        0x23_0000_0000,
        &MMIO_PROFILE_G17S,
        &AON_PTD_G17S,
    ),
    sksm_spec(
        "Apple G17C (M5 Max)",
        "apple,agx-g17c",
        0x6051,
        17,
        'C',
        300,
        TIER_HAL300,
        CHIP_F_DUAL_ASC
            | CHIP_F_RAY_TRAVERSAL
            | CHIP_F_SHARED_RO_SPARSE
            | CHIP_F_PERSISTENT_GATING
            | CHIP_F_TYPED_DEPS
            | CHIP_F_CLEAN_TABLES
            | CHIP_F_PAGE_TLBI
            | CHIP_F_M5_FW_PREP
            | CHIP_F_COPROC_BUFFERS
            | CHIP_F_G17_PIPE2_RENDER
            | CHIP_F_SKSM_AWAIT_ACK,
        5,
        62,
        SPARSE_RO_OFFSET_G17,
        0x40000,
        regs::SKSM_TAG_HAL300_X,
        regs::SKSM_SHIFT_HAL300,
        0x0002_fe02,
        0x23_0000_0000,
        &MMIO_PROFILE_G17C,
        &AON_PTD_G17C,
    ),
    sksm_spec(
        "Apple G17D (M5 Ultra)",
        "apple,agx-g17d",
        0x6052,
        17,
        'D',
        300,
        TIER_HAL300,
        CHIP_F_DUAL_ASC
            | CHIP_F_RAY_TRAVERSAL
            | CHIP_F_SHARED_RO_SPARSE
            | CHIP_F_PERSISTENT_GATING
            | CHIP_F_TYPED_DEPS
            | CHIP_F_CLEAN_TABLES
            | CHIP_F_PAGE_TLBI
            | CHIP_F_M5_FW_PREP
            | CHIP_F_COPROC_BUFFERS
            | CHIP_F_G17_PIPE2_RENDER
            | CHIP_F_SKSM_AWAIT_ACK,
        5,
        62,
        SPARSE_RO_OFFSET_G17,
        0x40000,
        regs::SKSM_TAG_HAL300_X,
        regs::SKSM_SHIFT_HAL300,
        0x0006_0000,
        0x23_0000_0000,
        &MMIO_PROFILE_G17D,
        &AON_PTD_G17D,
    ),
    sksm_spec(
        "Apple G18G (M6)",
        "apple,agx-t8152",
        0x8152,
        18,
        'G',
        400,
        TIER_HAL400,
        CHIP_F_DUAL_ASC
            | CHIP_F_RAY_TRAVERSAL
            | CHIP_F_SHARED_RO_SPARSE
            | CHIP_F_PERSISTENT_GATING
            | CHIP_F_TYPED_DEPS
            | CHIP_F_COPROC_BUFFERS
            | CHIP_F_SKSM_AWAIT_ACK,
        3,
        63,
        SPARSE_RO_OFFSET_G17,
        0x40000,
        0,
        0,
        0x0001_8244,
        0x05_8000_0000,
        &MMIO_PROFILE_G18G,
        &AON_PTD_G17G,
    ),
];

pub(crate) fn lookup_by_id(chip_id: u32) -> Option<&'static ChipSpec> {
    CHIPS.iter().find(|c| c.chip_id == chip_id)
}

/// Refine a shared multi-variant DT compatible (such as `gpu,t6050`) to its exact
/// architectural variant (`S`/`C`/`D`) using live SGX hardware ID registers.
fn refine_by_hw_id(
    spec: &'static ChipSpec,
    family: u32,
    hw_variant: u32,
    num_dies: u32,
) -> &'static ChipSpec {
    if !spec.has_flag(CHIP_F_REFINE_BY_HW_ID) {
        return spec;
    }
    let target_variant: u32 = if num_dies >= 2 || hw_variant == 6 {
        'D' as u32
    } else if hw_variant == 4 {
        'C' as u32
    } else {
        return spec;
    };
    let expected_gen = if family == 0x0b { 17 } else { spec.gpu_gen };
    CHIPS
        .iter()
        .find(|c| {
            c.gpu_gen == expected_gen
                && c.hal_gen == spec.hal_gen
                && c.gpu_variant == target_variant
        })
        .unwrap_or(spec)
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct Topology {
    pub(crate) gpu_revision: u32,
    pub(crate) id_version_raw: u32,
    pub(crate) id_counts_raw: u32,
    pub(crate) num_dies: u32,
    pub(crate) num_clusters_total: u32,
    pub(crate) num_cores_per_cluster: u32,
    pub(crate) num_frags_per_cluster: u32,
    pub(crate) num_gps_per_cluster: u32,
    pub(crate) num_cores_total: u32,
    pub(crate) core_masks: [u64; MAX_CLUSTERS],
    pub(crate) total_system_ram: u64,
    pub(crate) memory_limit: u64,
    pub(crate) client_memory_limit: u64,
    pub(crate) timestamp_freq_hz: u64,
    pub(crate) ts_mult: u32,
    pub(crate) ts_shift: u32,
    pub(crate) runtime_caps: u64,
}

impl Topology {
    pub(crate) fn discover(
        spec: &mut &'static ChipSpec,
        sgx_base: *mut u8,
        sgx_size: u64,
        mem_limit_pct: u32,
        soft_faults: bool,
    ) -> Self {
        let mut t = Self {
            gpu_revision: 0,
            id_version_raw: 0,
            id_counts_raw: 0,
            num_dies: 1,
            num_clusters_total: 1,
            num_cores_per_cluster: 8,
            num_frags_per_cluster: 1,
            num_gps_per_cluster: 1,
            num_cores_total: 0,
            core_masks: [0; MAX_CLUSTERS],
            total_system_ram: 0,
            memory_limit: 0,
            client_memory_limit: 0,
            timestamp_freq_hz: shim::timer_freq(),
            ts_mult: 1,
            ts_shift: 0,
            runtime_caps: uapi::drm_aurora_cap_flags_DRM_AURORA_CAP_HIGH_PRIORITY as u64,
        };

        if !sgx_base.is_null() && sgx_size >= 0x00e0_2000 {
            let rd = |off: usize| -> u32 {
                // SAFETY: caller verified `sgx_base` maps at least `sgx_size` >= 0xe02000.
                unsafe { core::ptr::read_volatile(sgx_base.add(off).cast::<u32>()) }
            };
            let id_ver = rd(regs::SGX_ID_VERSION);
            let counts = rd(regs::SGX_ID_COUNTS_1);
            let family = (id_ver >> 24) & 0xff;
            let variant = (id_ver >> 16) & 0xff;
            let cores_per_cl = counts & 0xff;
            let cl_per_die = (counts >> 8) & 0xff;
            let dies = (counts >> 16) & 0xf;

            t.id_version_raw = id_ver;
            t.id_counts_raw = counts;
            t.gpu_revision = (id_ver >> 8) & 0xff;

            if cores_per_cl != 0 {
                t.num_cores_per_cluster = cores_per_cl;
            }
            if dies != 0 {
                t.num_dies = dies.clamp(1, MAX_DIES);
            }
            if cl_per_die != 0 {
                t.num_clusters_total = (cl_per_die * t.num_dies).clamp(1, MAX_CLUSTERS as u32);
            }

            *spec = refine_by_hw_id(*spec, family, variant, t.num_dies);

            let total_slots = t.num_clusters_total * t.num_cores_per_cluster;
            let mut raw = [0u32; 3];
            if spec.gpu_gen == 13 || (spec.gpu_gen == 14 && spec.gpu_variant == 'G' as u32) {
                raw[0] = rd(regs::SGX_CORE_MASK_G13_0);
                if total_slots > 32 {
                    raw[1] = rd(regs::SGX_CORE_MASK_G13_1);
                }
            } else {
                raw[0] = rd(regs::SGX_CORE_MASK_G14X_0);
                if total_slots > 32 {
                    raw[1] = rd(regs::SGX_CORE_MASK_G14X_1);
                }
                if total_slots > 64 {
                    raw[2] = rd(regs::SGX_CORE_MASK_G14X_2);
                }
            }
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
        let pct = mem_limit_pct.clamp(10, 95) as u64;
        t.memory_limit = (t.total_system_ram / 100) * pct;
        t.client_memory_limit = t.memory_limit;

        if soft_faults {
            t.runtime_caps |= uapi::drm_aurora_cap_flags_DRM_AURORA_CAP_SOFT_FAULTS as u64;
        }
        if spec.has_flag(CHIP_F_RAY_TRAVERSAL) {
            t.runtime_caps |= uapi::drm_aurora_cap_flags_DRM_AURORA_CAP_RAY_TRAVERSAL as u64;
        }

        /* Precompute (mult, shift) for lockless tick -> ns conversion */
        let freq = if t.timestamp_freq_hz != 0 {
            t.timestamp_freq_hz
        } else {
            24_000_000
        };
        let mut shift = 32u32;
        let mut mult = 1u64;
        while shift > 0 {
            mult = (1_000_000_000u64 << shift) / freq;
            if mult <= u32::MAX as u64 {
                break;
            }
            shift -= 1;
        }
        t.ts_mult = mult as u32;
        t.ts_shift = shift;
        t
    }

    #[inline]
    pub(crate) fn read_time(&self) -> (u64, u64) {
        let ticks = shim::timer_counter();
        let ns = (((ticks as u128) * (self.ts_mult as u128)) >> self.ts_shift) as u64;
        (ticks, ns)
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
            num_frags_per_cluster: self.num_frags_per_cluster,
            num_gps_per_cluster: self.num_gps_per_cluster,
            num_cores_total: self.num_cores_total,
            core_masks: self.core_masks,
            vm_page_size: PAGE_SIZE as u32,
            max_tile_buffer_bytes: spec.max_tile_buffer_bytes,
            vm_start: spec.vm_start,
            vm_end: spec.vm_end,
            vm_kernel_min_size: spec.vm_kernel_min_size,
            sparse_ro_offset: spec.sparse_ro_offset,
            max_queues: MAX_QUEUES_PER_FILE,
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
            feat_incompat: 0,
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
#[derive(Copy, Clone, Debug)]
pub(crate) struct OppTable {
    pub(crate) count: usize,
    pub(crate) lanes: usize,
    pub(crate) freq_mhz: [u32; MAX_OPPS],
    pub(crate) main_aux_freq_mhz: [u32; MAX_OPPS],
    pub(crate) volt_mv: [u32; MAX_OPPS],
    pub(crate) sram_mv: [u32; MAX_OPPS],
    pub(crate) volt1_mv: [u32; MAX_OPPS],
    pub(crate) sram1_mv: [u32; MAX_OPPS],
    pub(crate) aux_count: usize,
    pub(crate) aux_lanes: usize,
    pub(crate) aux_sram_floor_mv: u32,
    pub(crate) aux_freq_mhz: [u32; 16],
    pub(crate) aux_volt0_mv: [u32; 16],
    pub(crate) aux_volt1_mv: [u32; 16],
}

impl OppTable {
    pub(crate) fn load(dev: *mut bindings::device, is_classic: bool, sram_floor_mv: u32) -> Self {
        const DEF_FREQ: [u32; 9] = [0, 338, 444, 618, 796, 924, 1056, 1200, 1380];
        const DEF_VOLT: [u32; 9] = [600, 600, 620, 650, 690, 730, 780, 840, 900];
        const DEF_SRAM: [u32; 9] = [720, 720, 720, 720, 720, 750, 800, 860, 920];

        let mut opp = Self {
            count: 0,
            lanes: 1,
            freq_mhz: [0; MAX_OPPS],
            main_aux_freq_mhz: [0; MAX_OPPS],
            volt_mv: [0; MAX_OPPS],
            sram_mv: [0; MAX_OPPS],
            volt1_mv: [0; MAX_OPPS],
            sram1_mv: [0; MAX_OPPS],
            aux_count: 0,
            aux_lanes: 1,
            aux_sram_floor_mv: 0,
            aux_freq_mhz: [0; 16],
            aux_volt0_mv: [0; 16],
            aux_volt1_mv: [0; 16],
        };

        /* Classic 27.2 (G15/G16): prefer preserved bootloader ADT `/arm-io/sgx` first so
         * equal-voltage (aux, main) pairs (14->9 rows on G15S/M3 Pro, 16->10/11 rows on G16G/M4)
         * are collapsed into exact monotonic firmware DVFS rows with calibrated core/SRAM mV. */
        if is_classic {
            let mut adt_f = [0u32; MAX_OPPS];
            let mut adt_af = [0u32; MAX_OPPS];
            let mut adt_v = [0u32; MAX_OPPS];
            let mut adt_s = [0u32; MAX_OPPS];
            let adt_n = shim::adt_read_gpu_opps(&mut adt_f, &mut adt_af, &mut adt_v, &mut adt_s);
            if adt_n >= 2 {
                let n = adt_n.min(11).min(MAX_OPPS);
                for i in 0..n {
                    opp.freq_mhz[i] = adt_f[i];
                    opp.main_aux_freq_mhz[i] = adt_af[i];
                    opp.volt_mv[i] = adt_v[i].clamp(100, 1100);
                    opp.sram_mv[i] = adt_s[i].max(opp.volt_mv[i]).min(1100);
                    opp.volt1_mv[i] = opp.volt_mv[i];
                    opp.sram1_mv[i] = opp.sram_mv[i];
                }
                opp.count = n;
                return opp;
            }
        }

        let (aux_n, aux_lanes, aux_floor) = shim::of_read_aux_opps(
            dev,
            &mut opp.aux_freq_mhz,
            &mut opp.aux_volt0_mv,
            &mut opp.aux_volt1_mv,
        );
        if aux_n >= 2 {
            opp.aux_count = aux_n.min(16);
            opp.aux_lanes = aux_lanes;
            opp.aux_sram_floor_mv = aux_floor;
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

        if raw_n >= 2 {
            /* Preserve exact DT order when state 0 is already 0 MHz (e.g. T8140 16-OPP / M5 14-OPP) */
            let has_off = raw_f[0] == 0;
            if has_off {
                let n = raw_n.min(MAX_OPPS);
                for i in 0..n {
                    opp.freq_mhz[i] = raw_f[i];
                    opp.volt_mv[i] = raw_v[i].clamp(100, 1100);
                    opp.sram_mv[i] = raw_s[i].max(opp.volt_mv[i]).max(sram_floor_mv).min(1100);
                    opp.volt1_mv[i] = raw_v1[i].clamp(100, 1100);
                    opp.sram1_mv[i] = raw_s1[i].max(opp.volt1_mv[i]).max(sram_floor_mv).min(1100);
                }
                opp.count = n;
                return opp;
            }

            /* Otherwise prepend state 0 (off) and sort active states ascending */
            let mut n = 1usize;
            for i in 0..raw_n {
                if n >= MAX_OPPS {
                    break;
                }
                if raw_f[i] == 0 || raw_f[i] > 3000 {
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
                return opp;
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
            return opp;
        }

        opp.count = DEF_FREQ.len();
        for i in 0..DEF_FREQ.len() {
            opp.freq_mhz[i] = DEF_FREQ[i];
            opp.volt_mv[i] = DEF_VOLT[i];
            opp.sram_mv[i] = DEF_SRAM[i].max(sram_floor_mv);
            opp.volt1_mv[i] = DEF_VOLT[i];
            opp.sram1_mv[i] = DEF_SRAM[i].max(sram_floor_mv);
        }
        opp
    }
}
