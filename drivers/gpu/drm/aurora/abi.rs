// SPDX-License-Identifier: GPL-2.0-only

//! Data-driven firmware ABI profiles, LayoutBand offset relocator, and
//! compile-time-verified wire structures (zero proc-macro codegen).

use crate::chip::{self, ChipSpec, ClassicHandoff};
use crate::fw_compat::FIXED_PROFILE_MIN;
use crate::shim;
use kernel::bindings;
use kernel::prelude::*;
use kernel::uapi;

/* Verified InitData root version words */
pub(crate) const ROOT_VER_CLASSIC_G16G_27_2: u64 = 0x0c8a_836f_0392_04b8;
pub(crate) const ROOT_VER_CLASSIC_G15_27_2: u64 = 0x0c8a_836f_0394_04b8;
pub(crate) const ROOT_VER_CLASSIC_G15C_27_2: u64 = 0x0c8a_836f_0496_04b8;
pub(crate) const ROOT_VER_HAL200_26_6: u64 = 0x0c8a_a322_0396_04c0;
pub(crate) const ROOT_VER_SKSM_26B123: u64 = 0x0c8b_6339_8398_04c0;
pub(crate) const ROOT_VER_COMMON26_27_0: u64 = 0x0c8b_4339_83a0_04c0;
pub(crate) const ROOT_VER_COMMON26_27_2: u64 = 0x0c8b_6339_83a0_04c0;
pub(crate) const ROOT_VER_HAL300_27_0: u64 = 0x0c8e_0339_8728_04c0;
pub(crate) const ROOT_VER_HAL300_27_2: u64 = 0x0c8e_4339_8728_04c0;

/* Verified DevCtl opcodes */
pub(crate) const DEVCTL_TVB_GROW_REPLY: u32 = 0x08;
pub(crate) const DEVCTL_CHANNEL_ERROR_ACK: u32 = 0x09;
pub(crate) const DEVCTL_IDLE_POWER_OFF: u32 = 0x0a;
pub(crate) const DEVCTL_M5_SCHED_RELEASE: u32 = 0x13;
pub(crate) const DEVCTL_G17P_SCHED_RELEASE: u32 = 0x14;
pub(crate) const DEVCTL_M5_OPEN_PRI: u32 = 0x15;
pub(crate) const DEVCTL_HAL200_OPEN_PRI: u32 = 0x16;
pub(crate) const DEVCTL_CLASSIC_NOP: u32 = 0x19;
pub(crate) const DEVCTL_CONTEXT_KILL: u32 = 0x29;
pub(crate) const DEVCTL_SKSM_OPEN_SEC: u32 = 0x2a;
pub(crate) const DEVCTL_FREELIST_RELEASE: u32 = 0x2e;
pub(crate) const DEVCTL_IMPORT_GLOBALS: u32 = 0x35;

/* Event record tags */
pub(crate) const EVENT_TAG_STAMP: u32 = 1;
pub(crate) const EVENT_TAG_RESTART: u32 = 4;
pub(crate) const EVENT_TAG_TVB_GROW: u32 = 6;
pub(crate) const EVENT_TAG_FAULT: u32 = 7;
pub(crate) const EVENT_TAG_CTX_KILLED: u32 = 12;

/// The last engine a channel error names: 0 tiling, 1 fragment, 2 compute (stock
/// g17/fw/channels.rs `Engine`).
pub(crate) const ENGINE_COMPUTE: u32 = 2;

/// SKSM firmware event 7 (`EVENT_TAG_FAULT`), decoded as stock g17/fw/channels.rs
/// `EventRecord::decode_for` does: one layout, `[7, class, engine, qid, stamp]`, read two ways.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum SksmEvent7 {
    /// G17P (A18 Pro, 26A428): a compute command of queue `qid` faulted and stored no
    /// completion stamp; `stamp` is the value (`stamp * 0x100` on the wire) it would have stored.
    ComputeFault { qid: u32, stamp: u32 },
    /// M5: firmware stopped the command of physical queue `qid` on `engine` whose stamp would
    /// be `stamp`, with an error of `class`, and keeps the queue's error state until the host
    /// acknowledges it (`DEVCTL_CHANNEL_ERROR_ACK`). Stock reads tag 7 so for its 26B123-family
    /// DevCtl firmware (graph 25G83); M5 27.2 is a 26B123 build with that DevCtl family
    /// (`M5SchedulerStateRelease` 0x13, "M5 and 26B123 encoding"), while stock still consumes
    /// M5's tag 7 unread, which leaves the queue stuck.
    ChannelError {
        class: u32,
        engine: u32,
        qid: u32,
        stamp: u32,
    },
    /// Any other layout: logged and consumed, never acted on.
    Unknown,
}

/// 25G83 channel-error classes run from zero up to this bound.
const CHANNEL_ERROR_CLASSES: u32 = 5;

/// Decode event 7 from the words that follow its tag (stock `words[1..]`): the class is
/// `words[0]`, the engine `words[1]`, the queue `words[2]` (below 128) and the stamp `words[3]`.
/// G17P (`m5 == false`) reads stock's compute fault, whose stamp's low byte must be zero; M5
/// reads the 25G83 channel error, with stock's bounds on class and engine.
pub(crate) const fn decode_sksm_event7(words: &[u32], m5: bool) -> SksmEvent7 {
    if words.len() < 4 || words[2] >= 128 {
        return SksmEvent7::Unknown;
    }
    if m5 {
        if words[0] >= CHANNEL_ERROR_CLASSES || words[1] > ENGINE_COMPUTE {
            return SksmEvent7::Unknown;
        }
        return SksmEvent7::ChannelError {
            class: words[0],
            engine: words[1],
            qid: words[2],
            stamp: words[3],
        };
    }
    if (words[3] & 0xff) != 0 {
        return SksmEvent7::Unknown;
    }
    SksmEvent7::ComputeFault {
        qid: words[2],
        stamp: words[3],
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum FwAbiId {
    V26_6_2,
    V27_0,
    V27_2,
    V27_3,
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct AbiProfile {
    pub(crate) abi_id: FwAbiId,
    pub(crate) major: u32,
    pub(crate) minor: u32,
    pub(crate) patch: u32,
    pub(crate) initdata_root_size: usize,
    pub(crate) compute_ti_spill_launch: bool,
}

static PROFILE_CLASSIC_27_2: AbiProfile = AbiProfile {
    abi_id: FwAbiId::V27_2,
    major: FIXED_PROFILE_MIN[0],
    minor: FIXED_PROFILE_MIN[1],
    patch: FIXED_PROFILE_MIN[2],
    initdata_root_size: 0x4000,
    compute_ti_spill_launch: false,
};

// Stock FwAbi::V26B123G15S carries the spill word on G15
// (9ee3121648c4, drivers/gpu/drm/asahi/g16/hw.rs:895-902).
static PROFILE_CLASSIC_G15_27_2: AbiProfile = AbiProfile {
    compute_ti_spill_launch: true,
    ..PROFILE_CLASSIC_27_2
};

static PROFILE_HAL200_26_6_2: AbiProfile = AbiProfile {
    abi_id: FwAbiId::V26_6_2,
    major: 26,
    minor: 6,
    patch: 2,
    initdata_root_size: 0xc000,
    compute_ti_spill_launch: false,
};

static PROFILE_HAL200_27_2: AbiProfile = AbiProfile {
    abi_id: FwAbiId::V27_2,
    major: FIXED_PROFILE_MIN[0],
    minor: FIXED_PROFILE_MIN[1],
    patch: FIXED_PROFILE_MIN[2],
    initdata_root_size: 0xc000,
    compute_ti_spill_launch: false,
};

pub(crate) static PROFILE_HAL300_27_0: AbiProfile = AbiProfile {
    abi_id: FwAbiId::V27_0,
    major: 27,
    minor: 0,
    patch: 0,
    initdata_root_size: 0xc000,
    compute_ti_spill_launch: false,
};

pub(crate) static PROFILE_HAL300_27_2: AbiProfile = AbiProfile {
    abi_id: FwAbiId::V27_2,
    major: 27,
    minor: 2,
    patch: 0,
    initdata_root_size: 0xc000,
    compute_ti_spill_launch: false,
};

pub(crate) static PROFILE_HAL300_27_3: AbiProfile = AbiProfile {
    abi_id: FwAbiId::V27_3,
    major: 27,
    minor: 3,
    patch: 0,
    initdata_root_size: 0xc000,
    compute_ti_spill_launch: false,
};

/// Maps a parsed HAL300 `[major, minor, patch]` firmware version tuple to its ABI profile.
pub(crate) const fn hal300_profile_for_version(ver: [u32; 3]) -> &'static AbiProfile {
    match (ver[0], ver[1]) {
        (27, 0 | 1) => &PROFILE_HAL300_27_0,
        (maj, min) if maj > 27 || (maj == 27 && min > 2) => &PROFILE_HAL300_27_3,
        _ => &PROFILE_HAL300_27_2,
    }
}

/// Maps a `/chosen/{aurora,asahi},g18g-gpu-firmware-profile` receipt string to its ABI profile.
pub(crate) fn parse_g18g_firmware_profile(raw: &[u8]) -> Option<&'static AbiProfile> {
    let end = raw.iter().position(|&b| b == 0).unwrap_or(raw.len());
    match &raw[..end] {
        b"G18G-RTKit-3514.41.1.release" => Some(&PROFILE_HAL300_27_2),
        b"G18G-RTKit-3514.0.15.release" => Some(&PROFILE_HAL300_27_0),
        _ => None,
    }
}

fn chosen_g18g_firmware_profile() -> Option<&'static AbiProfile> {
    for prop in [c"aurora,g18g-gpu-firmware-profile", c"asahi,g18g-gpu-firmware-profile"] {
        let mut buf = [0u8; 64];
        if shim::of_read_chosen_string(prop, &mut buf) == 0 {
            if let Some(prof) = parse_g18g_firmware_profile(&buf) {
                return Some(prof);
            }
        }
    }
    None
}

/// Profile of the booted firmware. Classic parts run 27.2; SKSM parts read the booted firmware
/// release from `apple,firmware-version` or `/chosen/{aurora,asahi},os-fw-version` (defaulting to
/// 27.0 on M5 when neither is present).
pub(crate) fn select_profile(spec: &ChipSpec, version: Option<[u32; 3]>) -> &'static AbiProfile {
    match spec.sched_tier {
        uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_CLASSIC if spec.is_classic_g15() => {
            &PROFILE_CLASSIC_G15_27_2
        }
        uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_CLASSIC => &PROFILE_CLASSIC_27_2,
        uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL200 if spec.is_sksm_v26b123() => {
            &PROFILE_HAL200_27_2
        }
        uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL200 => &PROFILE_HAL200_26_6_2,
        _ if spec.is_common26_graph() => &PROFILE_HAL300_27_2,
        _ => {
            if spec.is_hal400() {
                if let Some(prof) = chosen_g18g_firmware_profile() {
                    return prof;
                }
            }
            version.map_or(
                if spec.is_hal400() {
                    &PROFILE_HAL300_27_2
                } else {
                    &PROFILE_HAL300_27_0
                },
                hal300_profile_for_version,
            )
        }
    }
}

/// The spec and ABI profile to start this GPU with, or `None` if the booted firmware has no
/// known layout here and the GPU must stay off.
///
/// `version` is the parsed release. `reported` says whether the boot loader wrote one at all: it
/// writes 0.0.0 and "unknown" for a release it does not know, and those must not pass for a
/// missing property, which keeps the default layout.
pub(crate) fn select_firmware(
    spec: &'static ChipSpec,
    version: Option<[u32; 3]>,
    reported: bool,
) -> Option<(&'static ChipSpec, &'static AbiProfile)> {
    // The parts whose layout follows the release alone. The others have a fixed layout with its
    // own handoff check, or a firmware receipt (T8152).
    if matches!(spec.chip_id, 0x6050 | 0x8140 | 0x8142) {
        match version {
            None if reported => return None,
            // Only the T6050 InitData has the 27.3 changes.
            Some([major, minor, _]) if spec.chip_id != 0x6050 && (major, minor) >= (27, 3) => {
                return None;
            }
            _ => {}
        }
    }
    let spec = version.map_or(spec, |ver| chip::select_sksm_for_fw(spec, ver));
    Some((spec, select_profile(spec, version)))
}

/// Only Classic and single-ASC SKSM have a fixed minimum release. Tier 3
/// validates its own handoff, and the multi-release paths select the ABI
/// from the booted version or a firmware receipt (which takes precedence).
pub(crate) fn firmware_predates_profile(
    spec: &ChipSpec,
    prof: &AbiProfile,
    fw_ver: [u32; 3],
) -> bool {
    (spec.is_classic() || spec.is_sksm_v26b123())
        && fw_ver < [prof.major, prof.minor, prof.patch]
}

/// Generic Stage 2 GPU handoff version DT property (emitted alongside legacy per-SoC names).
pub(crate) const GPU_HANDOFF_VERSION_PROP: &CStr = c"apple,gpu-handoff-version";

/// Minimum kernel-half firmware VA accepted for Classic Stage 2 handoff segments (16 KiB aligned).
const CLASSIC_FW_SEG_VA_MIN: u64 = 0xffff_fc00_0000_0000;
const CLASSIC_FW_SEG_ALIGN_MASK: u64 = 0x3fff;

/// Reads the Stage 2 GPU handoff version from `apple,gpu-handoff-version`, falling back to
/// `legacy_prop` when booted by an older Stage 2 that only emits the per-SoC property name.
pub(crate) fn read_handoff_version(dev: *mut bindings::device, legacy_prop: &CStr) -> Option<u32> {
    let mut ver = [0u32; 1];
    if shim::of_read_u32_array_exact(dev, GPU_HANDOFF_VERSION_PROP, &mut ver) == 0
        || shim::of_read_u32_array_exact(dev, legacy_prop, &mut ver) == 0
    {
        return Some(ver[0]);
    }
    None
}

/// Returns whether a Classic boot-loader handoff matches the expected 27.2 structural contract:
/// matching handoff version, matching major/minor firmware compat (allowing minor patch bumps),
/// three strictly ascending 16 KiB-aligned kernel-half segment VAs, and matching segment flags.
pub(crate) const fn validate_classic_handoff(
    expected: &ClassicHandoff,
    version: u32,
    compat: [u32; 3],
    vas: [u64; 3],
    flags: [u32; 3],
) -> bool {
    version == expected.version
        && match expected.compat {
            Some([major, minor]) => compat[0] == major && compat[1] == minor,
            None => true,
        }
        && vas[0] >= CLASSIC_FW_SEG_VA_MIN
        && (vas[0] & CLASSIC_FW_SEG_ALIGN_MASK) == 0
        && (vas[1] & CLASSIC_FW_SEG_ALIGN_MASK) == 0
        && (vas[2] & CLASSIC_FW_SEG_ALIGN_MASK) == 0
        && vas[0] < vas[1]
        && vas[1] < vas[2]
        && flags[0] == expected.seg_flags[0]
        && flags[1] == expected.seg_flags[1]
        && flags[2] == expected.seg_flags[2]
}

/// Validates that the device tree's firmware compatibility and handoff layout match a supported
/// ABI before powering domains or booting firmware, where the chip spec defines a handoff contract.
pub(crate) fn validate_device_handoff(spec: &ChipSpec, dev: &kernel::device::Device) -> Result {
    let Some(expected) = spec.classic.and_then(|c| c.handoff.as_ref()) else {
        return Ok(());
    };
    let Some(version) = crate::fw_compat::classic_handoff_version(dev, expected.property) else {
        return Err(ENODEV);
    };
    let dev = dev.as_raw();
    let mut compat = [0u32; 3];
    let mut vas = [0u64; 3];
    let mut flags = [0u32; 3];
    if (expected.compat.is_some()
        && shim::of_read_u32_array_exact(dev, c"apple,firmware-compat", &mut compat) != 0)
        || shim::of_read_u64_array_exact(dev, c"apple,firmware-segment-vas", &mut vas) != 0
        || shim::of_read_u32_array_exact(dev, c"apple,firmware-segment-flags", &mut flags) != 0
        || !validate_classic_handoff(expected, version, compat, vas, flags)
    {
        return Err(ENODEV);
    }
    Ok(())
}

pub(crate) const fn root_version_word(spec: &ChipSpec, prof: &AbiProfile) -> u64 {
    match spec.sched_tier {
        uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_CLASSIC => spec.classic_root_version(),
        uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL200 if spec.is_sksm_v26b123() => {
            ROOT_VER_SKSM_26B123
        }
        uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL200 => ROOT_VER_HAL200_26_6,
        _ if spec.is_common26_graph() => ROOT_VER_SKSM_26B123,
        _ if spec.is_j813_forms() => match prof.abi_id {
            FwAbiId::V27_0 => ROOT_VER_COMMON26_27_0,
            _ => ROOT_VER_COMMON26_27_2,
        },
        _ => match prof.abi_id {
            FwAbiId::V27_0 => ROOT_VER_HAL300_27_0,
            _ => ROOT_VER_HAL300_27_2,
        },
    }
}

/* =========================================================================
 * Wire-Exact Hardware Structures (Compile-Time Size & Offset Verified)
 * ========================================================================= */

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct FwUatLevel {
    pub(crate) config: [u8; 4],
    pub(crate) entries: u16,
    pub(crate) page_size: u16,
    pub(crate) unk_08: u64,
    pub(crate) pa_mask: u64,
    pub(crate) va_mask: u64,
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct FwRoot {
    pub(crate) version: u64,
    pub(crate) region_a_va: u64,
    pub(crate) reserved_10: u64,
    pub(crate) main_config_va: u64,
    pub(crate) region_c_va: u64,
    pub(crate) role: u32,
    pub(crate) flag_2c: u32,
    pub(crate) page_size: u16,
    pub(crate) page_bits: u8,
    pub(crate) num_levels: u8,
    pub(crate) levels: [FwUatLevel; 3],
    pub(crate) reserved_94: [u8; 0x14],
    pub(crate) status_a_va: u64,
    pub(crate) status_b_va: u64,
    pub(crate) power_state_va: u64,
    pub(crate) dynamic_va: u64,
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct FwRegmapEntry {
    pub(crate) phys: u64,
    pub(crate) va: u64,
    pub(crate) total_size: u32,
    pub(crate) element_size: u32,
    pub(crate) tag: u64,
    pub(crate) flag: u32,
    pub(crate) reserved: u32,
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct FwChanEntry {
    pub(crate) ptr: [u64; 4],
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct FwRingState {
    pub(crate) consumer: u32,
    pub(crate) pad0: [u32; 3],
    pub(crate) completion: u32,
    pub(crate) pad1: [u32; 3],
    pub(crate) producer: u32,
    pub(crate) pad2: [u32; 7],
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct FwDevctlRec {
    pub(crate) opcode: u32,
    pub(crate) arg0: u32,
    pub(crate) payload: [u8; 0x38],
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct FwEventRecord {
    pub(crate) tag: u32,
    pub(crate) words: [u32; 17],
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct SksmCompRecord {
    pub(crate) ctrl: u64,
    pub(crate) reserved1: u64,
    pub(crate) start_ts: u64,
    pub(crate) reserved3: u64,
    pub(crate) reserved4: u64,
    pub(crate) end_ts: u64,
    pub(crate) descriptor_va: u64,
    pub(crate) valid_witness: u64,
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct SksmWorkSlot {
    pub(crate) unk_00: u64,
    pub(crate) queue_va: u64,
    pub(crate) data_master: u32,
    pub(crate) items_end: u16,
    pub(crate) qid: u8,
    pub(crate) first: u8,
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct SksmPointerBlock {
    pub(crate) done: u32,
    pub(crate) pad0: [u8; 0x2c],
    pub(crate) fw_read: u32,
    pub(crate) pad1: [u8; 0x0c],
    pub(crate) producer: u32,
    pub(crate) pad2: [u8; 0x0c],
    pub(crate) recovery_target: u32,
    pub(crate) pad3: [u8; 0x0c],
    pub(crate) entries: u32,
    pub(crate) pad4: [u8; 0x1c],
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct SksmQueueConfig {
    pub(crate) tag: u32,
    pub(crate) reserved_04: u32,
    pub(crate) kick_ring_va: u64,
    pub(crate) kick_ring_fw_va: u64,
    pub(crate) qid: u16,
    pub(crate) install: u16,
    pub(crate) reserved_1c: u16,
    pub(crate) priority: u16,
    pub(crate) reserved_20: u16,
    pub(crate) data_master: u16,
    pub(crate) reserved_24: u16,
    pub(crate) comp_seed_valid: u32,
    pub(crate) comp_seed: u64,
    pub(crate) context_id: u16,
    pub(crate) reserved_34: u16,
    pub(crate) free_list_va: u64,
    pub(crate) free_list_gen: u64,
    pub(crate) free_list_slot: u32,
    pub(crate) scheduler_va: u64,
    pub(crate) qos_update: u32,
    pub(crate) qos_slot: u16,
    pub(crate) reserved_58: u16,
    pub(crate) owner_pid: u32,
    pub(crate) policy: u16,
    pub(crate) reserved_60: u16,
    pub(crate) context_update: u16,
    pub(crate) reserved_64: u16,
    pub(crate) unk_66: u16,
    pub(crate) reserved_68: [u8; 6],
    pub(crate) pb_va: u64,
    pub(crate) pb_token: u64,
    pub(crate) pb_slot: u32,
    pub(crate) fragment_qid: u32,
    pub(crate) reserved_86: [u8; 0xc0 - 0x86],
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct SksmKickAnnounce {
    pub(crate) tag: u32,
    pub(crate) qid: u16,
    pub(crate) count: u16,
    pub(crate) priority: u8,
    pub(crate) timestamp: u64,
    pub(crate) data_master: u32,
    pub(crate) pad: [u8; 3],
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct SksmNotification {
    pub(crate) tag: u32,
    pub(crate) qid: u16,
    pub(crate) timestamp: u64,
    pub(crate) unk_0e: u32,
    pub(crate) pad: [u8; 6],
}

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub(crate) struct FwRegPair {
    pub(crate) reg: u32,
    pub(crate) val: u64,
}

const _: () = {
    assert!(core::mem::size_of::<FwUatLevel>() == 0x20);
    assert!(core::mem::size_of::<FwRoot>() == 0xc8);
    assert!(core::mem::size_of::<FwRegmapEntry>() == 0x28);
    assert!(core::mem::size_of::<FwChanEntry>() == 0x20);
    assert!(core::mem::size_of::<FwRingState>() == 0x40);
    assert!(core::mem::size_of::<FwDevctlRec>() == 0x40);
    assert!(core::mem::size_of::<FwEventRecord>() == 0x48);
    assert!(core::mem::size_of::<SksmCompRecord>() == 0x40);
    assert!(core::mem::size_of::<SksmWorkSlot>() == 0x18);
    assert!(core::mem::size_of::<SksmPointerBlock>() == 0x80);
    assert!(core::mem::size_of::<SksmQueueConfig>() == 0xc0);
    assert!(core::mem::offset_of!(SksmQueueConfig, scheduler_va) == 0x4a);
    assert!(core::mem::offset_of!(SksmQueueConfig, fragment_qid) == 0x82);
    assert!(core::mem::size_of::<SksmKickAnnounce>() == 0x18);
    assert!(core::mem::size_of::<SksmNotification>() == 0x18);
    assert!(core::mem::size_of::<FwRegPair>() == 12);
};

/* Unaligned little-endian buffer helpers */
// The arm64 Rust target uses strict alignment. A byte slice alone can turn
// each register pair into twelve byte stores to write-combined memory.
// Check the actual destination, since encoders also take subslices. Keep
// the aligned stores word-sized with volatile. Publication still belongs
// to the caller.
#[inline]
pub(crate) fn put_u16(buf: &mut [u8], off: usize, val: u16) {
    let dst = &mut buf[off..off + 2];
    let half = dst.as_mut_ptr().cast::<u16>();
    if half.is_aligned() {
        // SAFETY: The checked slice covers one aligned, writable halfword.
        unsafe { half.write_volatile(val.to_le()) };
    } else {
        dst.copy_from_slice(&val.to_le_bytes());
    }
}

#[inline]
pub(crate) fn put_u32(buf: &mut [u8], off: usize, val: u32) {
    let dst = &mut buf[off..off + 4];
    let word = dst.as_mut_ptr().cast::<u32>();
    let half = word.cast::<u16>();
    if word.is_aligned() {
        // SAFETY: The checked slice covers one aligned, writable word.
        unsafe { word.write_volatile(val.to_le()) };
    } else if half.is_aligned() {
        // Packed command tails carry two-byte-aligned 32-bit fields.
        //
        // SAFETY: The checked slice covers two aligned, writable halfwords.
        unsafe {
            half.write_volatile((val as u16).to_le());
            half.add(1).write_volatile(((val >> 16) as u16).to_le());
        }
    } else {
        dst.copy_from_slice(&val.to_le_bytes());
    }
}

#[inline]
pub(crate) fn put_u64(buf: &mut [u8], off: usize, val: u64) {
    let dst = &mut buf[off..off + 8];
    let wide = dst.as_mut_ptr().cast::<u64>();
    let word = wide.cast::<u32>();
    let half = wide.cast::<u16>();
    if wide.is_aligned() {
        // SAFETY: The checked slice covers one aligned, writable u64.
        unsafe { wide.write_volatile(val.to_le()) };
    } else if word.is_aligned() {
        // Every other value in a page-aligned 12-byte register array
        // is only four-byte aligned.
        //
        // SAFETY: The checked slice covers two aligned, writable words.
        unsafe {
            word.write_volatile((val as u32).to_le());
            word.add(1).write_volatile(((val >> 32) as u32).to_le());
        }
    } else if half.is_aligned() {
        // Packed command tails carry two-byte-aligned 64-bit fields.
        //
        // SAFETY: The checked slice covers four aligned, writable halfwords.
        unsafe {
            half.write_volatile((val as u16).to_le());
            half.add(1).write_volatile(((val >> 16) as u16).to_le());
            half.add(2).write_volatile(((val >> 32) as u16).to_le());
            half.add(3).write_volatile(((val >> 48) as u16).to_le());
        }
    } else {
        dst.copy_from_slice(&val.to_le_bytes());
    }
}

#[inline]
pub(crate) fn get_u32(buf: &[u8], off: usize) -> u32 {
    let src = &buf[off..off + 4];
    let word = src.as_ptr().cast::<u32>();
    if word.is_aligned() {
        // SAFETY: The checked slice covers one aligned, readable word.
        u32::from_le(unsafe { word.read_volatile() })
    } else {
        u32::from_le_bytes([src[0], src[1], src[2], src[3]])
    }
}

#[cfg(CONFIG_KUNIT = "y")]
#[inline]
pub(crate) fn get_u64(buf: &[u8], off: usize) -> u64 {
    let src = &buf[off..off + 8];
    let wide = src.as_ptr().cast::<u64>();
    let word = wide.cast::<u32>();
    if wide.is_aligned() {
        // SAFETY: The checked slice covers one aligned, readable u64.
        u64::from_le(unsafe { wide.read_volatile() })
    } else if word.is_aligned() {
        // SAFETY: The checked slice covers two aligned, readable words.
        let lo = u32::from_le(unsafe { word.read_volatile() });
        let hi = u32::from_le(unsafe { word.add(1).read_volatile() });
        u64::from(lo) | (u64::from(hi) << 32)
    } else {
        u64::from_le_bytes([
            src[0], src[1], src[2], src[3], src[4], src[5], src[6], src[7],
        ])
    }
}

#[inline]
pub(crate) fn fill_words(buf: &mut [u8], words: &[(usize, u32, usize)]) {
    for &(off, val, rep) in words {
        for i in 0..rep {
            put_u32(buf, off + i * 4, val);
        }
    }
}

#[kernel::macros::kunit_tests(aurora_abi_stores)]
mod store_tests {
    use super::{get_u32, get_u64, put_u16, put_u32, put_u64};
    use crate::cmd::RegWriter;

    #[test]
    fn register_pairs_at_every_alignment() {
        let pairs = [
            (0x1234_5678, 0xfedc_ba98_7654_3210),
            (0x89ab_cdef, 0x0123_4567_89ab_cdef),
        ];
        let mut buf = [0xa5u8; 40];
        for skew in 0..8 {
            for base in 1..=4 {
                buf.fill(0xa5);
                let mut expected = [0xa5u8; 40];
                let mut writer = RegWriter::new(&mut buf[skew..], base);
                for (i, (reg, val)) in pairs.into_iter().enumerate() {
                    writer.push(reg, val);
                    let off = skew + base + i * 12;
                    expected[off..off + 4].copy_from_slice(&reg.to_le_bytes());
                    expected[off + 4..off + 12].copy_from_slice(&val.to_le_bytes());
                }
                assert_eq!(buf, expected);
            }
        }
    }

    #[test]
    fn scalar_helpers_at_every_alignment() {
        let v16 = 0xbeefu16;
        let v32 = 0x1234_5678u32;
        let v64 = 0xfedc_ba98_7654_3210u64;
        for off in 0..8 {
            let mut buf = [0xa5u8; 24];
            let mut exp = [0xa5u8; 24];
            put_u16(&mut buf, off, v16);
            exp[off..off + 2].copy_from_slice(&v16.to_le_bytes());
            assert_eq!(buf, exp);

            buf.fill(0xa5);
            exp.fill(0xa5);
            put_u32(&mut buf, off, v32);
            exp[off..off + 4].copy_from_slice(&v32.to_le_bytes());
            assert_eq!(buf, exp);
            assert_eq!(get_u32(&buf, off), v32);

            buf.fill(0xa5);
            exp.fill(0xa5);
            put_u64(&mut buf, off, v64);
            exp[off..off + 8].copy_from_slice(&v64.to_le_bytes());
            assert_eq!(buf, exp);
            assert_eq!(get_u64(&buf, off), v64);
        }
    }
}
