// SPDX-License-Identifier: GPL-2.0-only

//! Data-driven firmware ABI profiles, LayoutBand offset relocator, and
//! compile-time-verified wire structures (zero proc-macro codegen).

use crate::chip::ChipSpec;
use crate::shim;
use kernel::bindings;
use kernel::uapi;

/* Verified InitData root version words */
pub(crate) const ROOT_VER_CLASSIC_G16G_27_2: u64 = 0x0c8a_836f_0392_04b8;
pub(crate) const ROOT_VER_CLASSIC_G15_27_2: u64 = 0x0c8a_836f_0394_04b8;
pub(crate) const ROOT_VER_HAL200_26_6: u64 = 0x0c8a_a322_0396_04c0;
pub(crate) const ROOT_VER_HAL300_27_0: u64 = 0x0c8e_0339_8728_04c0;
pub(crate) const ROOT_VER_HAL300_27_2: u64 = 0x0c8e_4339_8728_04c0;
/// The common 26A428 interface's (stock `COMMON26_INITDATA_VERSION_WORD`,
/// g17/fw/m5/initdata.rs:1144).
pub(crate) const ROOT_VER_COMMON26_27_0: u64 = 0x0c8b_4339_83a0_04c0;
/// Its 26B123 build's, bit 45 set (stock `COMMON26B123_INITDATA_VERSION_WORD`, :2474-2475).
pub(crate) const ROOT_VER_COMMON26_27_2: u64 = 0x0c8b_6339_83a0_04c0;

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
}

static PROFILE_CLASSIC_27_2: AbiProfile = AbiProfile {
    abi_id: FwAbiId::V27_2,
    major: 27,
    minor: 2,
    patch: 0,
    initdata_root_size: 0x4000,
};

static PROFILE_HAL200_26_6_2: AbiProfile = AbiProfile {
    abi_id: FwAbiId::V26_6_2,
    major: 26,
    minor: 6,
    patch: 2,
    initdata_root_size: 0xc000,
};

pub(crate) static PROFILE_HAL300_27_0: AbiProfile = AbiProfile {
    abi_id: FwAbiId::V27_0,
    major: 27,
    minor: 0,
    patch: 0,
    initdata_root_size: 0xc000,
};

pub(crate) static PROFILE_HAL300_27_2: AbiProfile = AbiProfile {
    abi_id: FwAbiId::V27_2,
    major: 27,
    minor: 2,
    patch: 0,
    initdata_root_size: 0xc000,
};

pub(crate) static PROFILE_HAL300_27_3: AbiProfile = AbiProfile {
    abi_id: FwAbiId::V27_3,
    major: 27,
    minor: 3,
    patch: 0,
    initdata_root_size: 0xc000,
};

/// The G18G firmware builds aura vouches for in `/chosen` `aurora,g18g-gpu-firmware-profile`,
/// which it writes only after hashing both loaded TEXT images: 26A428 (macOS 27.0 and 27.0.1) and
/// 26B123 (27.2) (stock `G18G_FIRMWARE_PROFILES`, g18/probe.rs:140-152).
const G18G_FIRMWARE_RECEIPTS: [(&[u8], &AbiProfile); 2] = [
    (b"G18G-RTKit-3514.0.15.release\0", &PROFILE_HAL300_27_0),
    (b"G18G-RTKit-3514.41.1.release\0", &PROFILE_HAL300_27_2),
];

/// The T8152's firmware build, from aura's receipt: `None` when there is none or it names another
/// build (stock g18/probe.rs:316-334).
pub(crate) fn g18g_receipt() -> Option<&'static AbiProfile> {
    let chosen = kernel::of::chosen()?;
    let receipt: kernel::prelude::KVec<u8> = chosen
        .get_property(c"aurora,g18g-gpu-firmware-profile")
        .ok()?;
    G18G_FIRMWARE_RECEIPTS
        .iter()
        .find(|(name, _)| receipt.as_slice() == *name)
        .map(|(_, profile)| *profile)
}

/// Profile of the booted firmware. Classic parts run 27.2 and G17P runs 26.6.2; on M5 the
/// device tree's `apple,firmware-version` names the build (27.0 when it is absent), on the T8152
/// aura's receipt does.
pub(crate) fn select_profile(spec: &ChipSpec, dev: *mut bindings::device) -> &'static AbiProfile {
    match spec.sched_tier {
        uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_CLASSIC => &PROFILE_CLASSIC_27_2,
        uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL200 => &PROFILE_HAL200_26_6_2,
        /* The T8152's build is the receipt's; the probe refuses a GPU without one. */
        _ if spec.chip_id == 0x8152 => g18g_receipt().unwrap_or(&PROFILE_HAL300_27_0),
        _ => {
            let mut ver = [0u32; 3];
            if shim::of_read_u32_array(dev, c"apple,firmware-version", &mut ver) != 0 {
                return &PROFILE_HAL300_27_0;
            }
            match (ver[0], ver[1]) {
                (27, 0 | 1) => &PROFILE_HAL300_27_0,
                (maj, min) if maj > 27 || (maj == 27 && min > 2) => &PROFILE_HAL300_27_3,
                _ => &PROFILE_HAL300_27_2,
            }
        }
    }
}

pub(crate) const fn root_version_word(spec: &ChipSpec, prof: &AbiProfile) -> u64 {
    match spec.sched_tier {
        uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_CLASSIC => {
            if spec.is_classic_g16() {
                ROOT_VER_CLASSIC_G16G_27_2
            } else {
                ROOT_VER_CLASSIC_G15_27_2
            }
        }
        uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL200 => ROOT_VER_HAL200_26_6,
        _ => match (spec.m5, prof.abi_id) {
            (Some(board), FwAbiId::V27_0) if board.common26 => ROOT_VER_COMMON26_27_0,
            (Some(board), _) if board.common26 => ROOT_VER_COMMON26_27_2,
            (_, FwAbiId::V27_0) => ROOT_VER_HAL300_27_0,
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
#[inline]
pub(crate) fn put_u16(buf: &mut [u8], off: usize, val: u16) {
    buf[off..off + 2].copy_from_slice(&val.to_le_bytes());
}

#[inline]
pub(crate) fn put_u32(buf: &mut [u8], off: usize, val: u32) {
    buf[off..off + 4].copy_from_slice(&val.to_le_bytes());
}

#[inline]
pub(crate) fn put_u64(buf: &mut [u8], off: usize, val: u64) {
    buf[off..off + 8].copy_from_slice(&val.to_le_bytes());
}

#[inline]
pub(crate) fn fill_words(buf: &mut [u8], words: &[(usize, u32, usize)]) {
    for &(off, val, rep) in words {
        for i in 0..rep {
            put_u32(buf, off + i * 4, val);
        }
    }
}
