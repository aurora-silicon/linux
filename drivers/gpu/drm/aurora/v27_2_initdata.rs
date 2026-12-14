// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Tier 3 (G13/G14) firmware 27.2 root/initdata, queue header, channel sizing, and
//! operating-point table encoders with no kernel, MMIO, or hardware-FP dependencies.

use super::v27_2_abi as abi;
use super::v27_2_render::EncodeError;

/// RTKit doorbell message tags for firmware 27.2 submission and device-control rings.
pub(crate) const MSG_TX_DOORBELL: u64 = 0x8300_0000_0000_0000;
pub(crate) const MSG_FWCTL: u64 = 0x8400_0000_0000_0000;
pub(crate) const DOORBELL_DEVCTRL: u64 = 0x11;

/// Data master and priority group indices matching the 27.2 channel directory.
pub(crate) const TILER: usize = 0;
pub(crate) const FRAGMENT: usize = 1;
pub(crate) const COMPUTE: usize = 2;
pub(crate) const RENDER_GROUP: usize = 0;
pub(crate) const PRIORITY_GROUP: usize = 2;
pub(crate) const PRIORITY_ROW: usize = 2;
pub(crate) const SUBMISSION_RING: usize = 3 * PRIORITY_GROUP + COMPUTE;

/// Kick messages for compute, render, and device-control doorbells.
pub(crate) const COMPUTE_KICK: u64 = MSG_TX_DOORBELL | (4 * PRIORITY_GROUP + COMPUTE) as u64;
pub(crate) const DEVICE_CONTROL_KICK: u64 = MSG_FWCTL | DOORBELL_DEVCTRL;

pub(crate) const fn render_kick(dm: usize) -> u64 {
    MSG_TX_DOORBELL | (4 * RENDER_GROUP + dm) as u64
}

/// Firmware RX ring slots in the 34-entry channel list.
pub(crate) const EVENT_RING: usize = 13;
pub(crate) const LOG_RINGS: usize = 14;
pub(crate) const TRACE_RING: usize = 15;
pub(crate) const STATISTICS_RING: usize = 16;
pub(crate) const LOG_THREADS: usize = 9;
pub(crate) const RX_RECORD_BYTES: usize = 0x48;
pub(crate) const TX_SUBMISSION_BYTES: usize = 0x18;
pub(crate) const RING_RECORDS: u32 = 256;
pub(crate) const TRACE_RECORDS: u32 = 512;

/// Persistent queue geometry (position block +0x50 capacity and per-command record table).
pub(crate) const QUEUE_BYTES: usize = 0x2cc0;
pub(crate) const QUEUE_POSITIONS_BYTES: usize = 0x2860;
pub(crate) const QUEUE_POINTERS_BYTES: usize = 0x2860;
pub(crate) const QUEUE_SCHEDULER_BYTES: usize = 0x40;
pub(crate) const QUEUE_STAMPS_BYTES: usize = 0x18;
pub(crate) const QUEUE_CAPACITY: u32 = 0x500;
pub(crate) const QUEUE_RECORDS: usize = 0x90;
pub(crate) const QUEUE_RECORD_BYTES: usize = 0x58;

/// Shared 13.5 power table offsets inside 27.2 Globals, Power, and Controller records.
pub(crate) const GLOBALS_SHARED1: usize = 0xec;
pub(crate) const GLOBALS_SHARED2: usize = 0x1b4;
pub(crate) const SHARED1_BYTES: usize = 0xa8;
pub(crate) const SHARED2_BYTES: usize = 0x510;
pub(crate) const SHARED3_BYTES: usize = 0x50;
pub(crate) const POWER_SHARED3: usize = 0x4f0;
pub(crate) const CONTROLLER_SHARED3: usize = 0x62ac;
pub(crate) const CONTROLLER_BYTES: usize = 0x6c48;

const _: () = assert!(GLOBALS_SHARED1 + SHARED1_BYTES <= GLOBALS_SHARED2);
const _: () = assert!(GLOBALS_SHARED2 + SHARED2_BYTES <= abi::GLOBALS_BYTES);
const _: () = assert!(POWER_SHARED3 + SHARED3_BYTES <= abi::POWER_RECORD_BYTES);
const _: () = assert!(CONTROLLER_SHARED3 + SHARED3_BYTES <= CONTROLLER_BYTES);

/// 26.x / 27.2 `HwDataB` operating-point table geometry.
pub(crate) const HW_PERF_ROWS: usize = 16;
pub(crate) const HW_PERF_LANES: usize = 16;
pub(crate) const HW_PERF_ROW_STRIDE: usize = HW_PERF_LANES * 4;
pub(crate) const HW_PERF_FREQUENCY: usize = 0x10e4;
pub(crate) const HW_PERF_CORE_VOLTAGE: usize = 0x1124;
pub(crate) const HW_PERF_SRAM_VOLTAGE: usize = 0x1524;
pub(crate) const HW_PERF_SCALE: usize = 0x1964;
pub(crate) const HW_PERF_RELATIVE_A: usize = 0x19e4;
pub(crate) const HW_PERF_RELATIVE_B: usize = 0x1a24;
pub(crate) const HW_PERF_INDEX_MAP: usize = 0x1ae4;

/// 13.5/27.2 workqueue priority table rows (`0..4`).
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct PriorityRow {
    pub(crate) id: u32,
    pub(crate) level: u32,
    pub(crate) mask: u64,
    pub(crate) unk_10: u32,
    pub(crate) unk_14: u32,
    pub(crate) unk_18: u32,
}

pub(crate) const PRIORITY: [PriorityRow; 4] = [
    PriorityRow { id: 0, level: 0, mask: 0xffff_ffff_ffff_0000, unk_10: 1, unk_14: 0, unk_18: 1 },
    PriorityRow { id: 1, level: 1, mask: 0xffff_ffff_0000_0000, unk_10: 0, unk_14: 0, unk_18: 0 },
    PriorityRow { id: 2, level: 2, mask: 0xffff_0000_0000_0000, unk_10: 0, unk_14: 0, unk_18: 2 },
    PriorityRow { id: 3, level: 3, mask: 0x0000_0000_0000_0000, unk_10: 0, unk_14: 0, unk_18: 3 },
];

/// Returns the byte allocation size of channel directory entry `index` (`0..34`),
/// matching `m3_init_26::allocation(index)` used by the 27.2 root builder.
///
/// NOTE (`linux#6154` coherency rule): even indices (ring cursor/state blocks) and RX rings
/// MUST be allocated in CPU write-combined (`MT_NORMAL_NC`), ASC-uncached shared memory;
/// TX rings (`index < 26 && index % 2 == 1`) must also be ASC-uncached shared memory on
/// G13/G14 so host writes are never shadowed by stale ASC cache lines.
pub(crate) const fn channel_allocation_size(index: usize) -> Option<usize> {
    match index {
        0..=23 if index % 2 == 0 => Some(0x30),
        0..=23 => Some((RING_RECORDS as usize) * TX_SUBMISSION_BYTES),
        24 | 26 | 30 | 32 => Some(0x30),
        25 => Some(0x4000),
        27 | 33 => Some((RING_RECORDS as usize) * RX_RECORD_BYTES),
        28 => Some(LOG_THREADS * 0x30),
        29 => Some(LOG_THREADS * (RING_RECORDS as usize) * RX_RECORD_BYTES),
        31 => Some((TRACE_RECORDS as usize) * RX_RECORD_BYTES),
        _ => None,
    }
}

fn put16(b: &mut [u8], at: usize, v: u16) {
    b[at..at + 2].copy_from_slice(&v.to_le_bytes());
}

fn put32(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}

fn put64(b: &mut [u8], at: usize, v: u64) {
    b[at..at + 8].copy_from_slice(&v.to_le_bytes());
}

/// Computes the IEEE-754 binary32 bit pattern of `(num * 100.0) / den` using pure integer
/// round-to-nearest-even arithmetic (no hardware floating-point instructions).
pub(crate) fn f32_pct_bits(num: u32, den: u32) -> u32 {
    if num == 0 || den == 0 {
        return 0;
    }
    let n = u128::from(num) * 100u128;
    let d = u128::from(den);
    // Find integer floor(log2(n / d)) such that 1 <= (n / d) * 2^(-exp) < 2.
    let n_bits = 128 - n.leading_zeros() as i32;
    let d_bits = 128 - d.leading_zeros() as i32;
    let mut exp = n_bits - d_bits;
    let cmp_lhs = if exp >= 0 { n } else { n << ((-exp) as u32) };
    let cmp_rhs = if exp >= 0 { d << (exp as u32) } else { d };
    if cmp_lhs < cmp_rhs {
        exp -= 1;
    }
    // Scale so quotient represents the 24-bit significand with 1 leading bit (`1 << 23`).
    let shift = 23 - exp;
    let (scaled_n, scaled_d) = if shift >= 0 {
        (n << (shift as u32), d)
    } else {
        (n, d << ((-shift) as u32))
    };
    let mut sig = scaled_n / scaled_d;
    let rem = scaled_n % scaled_d;
    // Round to nearest, ties to even.
    let twice_rem = rem << 1;
    if twice_rem > scaled_d || (twice_rem == scaled_d && (sig & 1) != 0) {
        sig += 1;
        if sig == (1u128 << 24) {
            sig >>= 1;
            exp += 1;
        }
    }
    let biased = exp + 127;
    if biased <= 0 {
        return 0;
    }
    if biased >= 255 {
        return 0x7f80_0000;
    }
    ((biased as u32) << 23) | ((sig as u32) & 0x007f_ffff)
}

/// Sets up a firmware queue's scheduler context: no previous slot, one reference, and the
/// family's set-up marker.
pub(crate) fn init_scheduler_context(
    ctx: &mut [u8],
    layout: &abi::Layout,
) -> Result<(), EncodeError> {
    if ctx.len() < QUEUE_SCHEDULER_BYTES || layout.scheduler_marker >= ctx.len() {
        return Err(EncodeError::BufferTooSmall);
    }
    put16(ctx, 0, u16::MAX);
    ctx[5] = 1;
    ctx[layout.scheduler_marker] = 0xff;
    Ok(())
}

/// Writes a kernel-owned firmware queue header at the family's offsets: `[positions, commands,
/// stamps, first_slot, scheduler]`, the priority row, and the all-ones sentinels.
pub(crate) fn put_queue_header(
    q: &mut [u8],
    layout: &abi::Layout,
    pointers: [u64; 5],
    priority: usize,
) -> Result<(), EncodeError> {
    let row = PRIORITY.get(priority).ok_or(EncodeError::InvalidInput)?;
    if q.len() < QUEUE_RECORDS || layout.queue_scheduler + 8 > q.len() {
        return Err(EncodeError::BufferTooSmall);
    }
    let [positions, commands, stamps, first, scheduler] = pointers;
    for (offset, value) in [
        (0x00, positions),
        (0x08, commands),
        (0x10, stamps),
        (0x18, first),
        (layout.queue_scheduler, scheduler),
    ] {
        put64(q, offset, value);
    }
    for &offset in layout.queue_sentinels {
        if offset + 4 > q.len() {
            return Err(EncodeError::BufferTooSmall);
        }
        put32(q, offset, u32::MAX);
    }
    put32(q, 0x30, row.id);
    put32(q, 0x34, row.level);
    put64(q, 0x38, row.mask);
    put32(q, 0x40, row.unk_10);
    put32(q, 0x44, row.unk_14);
    Ok(())
}

/// Writes the 64-byte-aligned cache-flush ring `(state, entries)` pointer pair into the
/// 27.2 control object at `offset`.
pub(crate) fn write_flush_ring(
    bytes: &mut [u8],
    offset: usize,
    state: u64,
    entries: u64,
) -> Result<(), EncodeError> {
    if state == 0 || entries == 0 || ((state | entries) & 0x3f) != 0 {
        return Err(EncodeError::InvalidInput);
    }
    if offset + 16 > bytes.len() {
        return Err(EncodeError::BufferTooSmall);
    }
    put64(bytes, offset, state);
    put64(bytes, offset + 8, entries);
    Ok(())
}

/// Writes the boot CDM Stream Terminate block (`0x4000_0000`) at `offset`.
pub(crate) fn encode_boot_cdm_terminate(buf: &mut [u8], offset: usize) -> Result<(), EncodeError> {
    if offset + 4 > buf.len() {
        return Err(EncodeError::BufferTooSmall);
    }
    put32(buf, offset, 0x4000_0000);
    Ok(())
}

/// Writes `abi::GLOBALS_PROGRESS` (including `#6047`'s `0x9c8=750, 0x9cc=800` compute
/// watchdog values) into a 27.2 Globals record mapped through `layout.globals_at`.
pub(crate) fn encode_globals_progress(
    globals: &mut [u8],
    layout: &abi::Layout,
) -> Result<(), EncodeError> {
    if globals.len() < layout.globals_bytes {
        return Err(EncodeError::BufferTooSmall);
    }
    for (offset, value) in abi::GLOBALS_PROGRESS {
        if let Some(at) = layout.globals_at(offset) {
            if at + 4 > globals.len() {
                return Err(EncodeError::BufferTooSmall);
            }
            put32(globals, at, value);
        }
    }
    Ok(())
}

/// Auxiliary (CS/AFR) operating point row for G14X `AUX_PSTATES_CS` / `AUX_PSTATES_AFR`.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct AuxPState {
    pub(crate) freq_hz: u32,
    pub(crate) volt_mv: [u32; abi::AUX_PSTATE_LANES],
    pub(crate) lanes: usize,
}

/// Writes an auxiliary operating-point table at `at` in `HwDataB`.
pub(crate) fn put_aux_pstates(
    hw: &mut [u8],
    at: usize,
    states: &[AuxPState],
    min_sram_uv: u32,
) -> Result<(), EncodeError> {
    if states.is_empty() || states.len() > abi::AUX_PSTATE_ROWS {
        return Err(EncodeError::InvalidInput);
    }
    if at + abi::AUX_PSTATE_BYTES > hw.len() {
        return Err(EncodeError::BufferTooSmall);
    }
    let top = (states.len() - 1) as u32;
    put32(hw, at + abi::AUX_PSTATE_TOP, top);
    put32(hw, at + abi::AUX_PSTATE_CAP, top);
    let min_sram_mv = min_sram_uv / 1000;
    for (row, state) in states.iter().enumerate() {
        if state.lanes > abi::AUX_PSTATE_LANES {
            return Err(EncodeError::InvalidInput);
        }
        put32(
            hw,
            at + abi::AUX_PSTATE_FREQUENCY + 4 * row,
            state.freq_hz / 1_000_000,
        );
        for lane in 0..state.lanes {
            let mv = state.volt_mv[lane];
            let cell = 4 * (abi::AUX_PSTATE_LANES * row + lane);
            put32(hw, at + abi::AUX_PSTATE_VOLTAGE + cell, mv);
            put32(hw, at + abi::AUX_PSTATE_SRAM_VOLTAGE + cell, mv.max(min_sram_mv));
        }
    }
    Ok(())
}

/// One GPU operating point for the 27.2 `HwDataB` performance table.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct PerfState {
    pub(crate) freq_hz: u32,
    pub(crate) pwr_mw: u32,
    pub(crate) core_mv: [u32; HW_PERF_LANES],
    pub(crate) sram_mv: [u32; HW_PERF_LANES],
    pub(crate) rails: usize,
}

/// Validates and writes the 27.2 `HwDataB` operating-point table (relative power & frequency
/// f32 percentages, MHz frequencies, SRAM scale, core/SRAM voltage lanes, and identity map).
pub(crate) fn encode_hw_perf_table(
    hw: &mut [u8],
    states: &[PerfState],
    base_pstate: usize,
    sram_k_bits: u32,
    single_sram_lane: bool,
) -> Result<(), EncodeError> {
    if !(2..=HW_PERF_ROWS).contains(&states.len())
        || base_pstate == 0
        || base_pstate >= states.len()
    {
        return Err(EncodeError::InvalidInput);
    }
    if hw.len() < HW_PERF_INDEX_MAP + HW_PERF_ROWS * 4 {
        return Err(EncodeError::BufferTooSmall);
    }
    for w in states.windows(2) {
        if w[1].pwr_mw <= w[0].pwr_mw || w[1].freq_hz <= w[0].freq_hz {
            return Err(EncodeError::InvalidInput);
        }
    }
    let top = states.len() - 1;
    let pwr_base = states[0].pwr_mw;
    let pwr_span = states[top].pwr_mw - pwr_base;
    for (i, state) in states.iter().enumerate() {
        put32(
            hw,
            HW_PERF_RELATIVE_A + i * 4,
            f32_pct_bits(state.pwr_mw - pwr_base, pwr_span),
        );
    }
    let freq_base = states[base_pstate].freq_hz;
    let freq_span = states[top].freq_hz - freq_base;
    for (i, state) in states.iter().enumerate().skip(base_pstate + 1) {
        put32(
            hw,
            HW_PERF_RELATIVE_B + i * 4,
            f32_pct_bits(state.freq_hz - freq_base, freq_span),
        );
    }
    let sram_lanes = if single_sram_lane { 1 } else { HW_PERF_LANES };
    for (i, state) in states.iter().enumerate() {
        if state.rails == 0 || state.rails > HW_PERF_LANES {
            return Err(EncodeError::InvalidInput);
        }
        put32(hw, HW_PERF_FREQUENCY + i * 4, state.freq_hz / 1_000_000);
        put32(hw, HW_PERF_SCALE + i * 4, sram_k_bits);
        for lane in 0..HW_PERF_LANES {
            let rail = if lane < state.rails { lane } else { 0 };
            let row = i * HW_PERF_ROW_STRIDE + lane * 4;
            put32(hw, HW_PERF_CORE_VOLTAGE + row, state.core_mv[rail]);
            if lane < sram_lanes {
                put32(hw, HW_PERF_SRAM_VOLTAGE + row, state.sram_mv[rail]);
            }
        }
    }
    for index in 0..HW_PERF_ROWS {
        put32(hw, HW_PERF_INDEX_MAP + index * 4, index as u32);
    }
    Ok(())
}

/// Inputs for G13 (T8103/T6000/T6001) firmware 27.2 `HwDataB` inline words.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct HwDataG13Params {
    pub(crate) power_sample_period: u32,
    pub(crate) num_frags: u32,
    pub(crate) num_clusters: u32,
    pub(crate) max_num_gps: u32,
    pub(crate) total_active_cores: u32,
    pub(crate) active_mccs: Option<u64>,
    /// Multi-cluster packed core mask (left 0 on single-cluster T8103).
    pub(crate) multi_cluster_core_mask: u64,
}

/// Writes the G13 firmware 27.2 `HwDataB` inline capability/PM words.
pub(crate) fn encode_hw_data_g13_inline(
    hw: &mut [u8],
    p: &HwDataG13Params,
) -> Result<(), EncodeError> {
    if hw.len() < 0x2784 {
        return Err(EncodeError::BufferTooSmall);
    }
    for (at, v) in [
        (0xfc0usize, 1u32),
        (0xfc4, 1),
        (0xfd8, 1),
        (0xfdc, 1),
        (0xfe4, 1),
        (0xfec, 24000),
        (0xff0, 1),
        (0xff4, p.power_sample_period),
        (0xffc, 1),
        (0x1000, 1),
        (0x1004, 1),
        (0x1020, 0x1f),
        (0x1050, 1),
        (0x1054, 1),
        (0x1068, 0x31),
        (0x1088, 1),
        (0x10a4, p.num_frags * p.num_clusters),
        (0x2664, p.max_num_gps),
        (0x2668, 3),
        (0x266c, 7),
        (0x2670, 7),
        (0x2684, p.total_active_cores),
        (0x268c, 1),
        (0x26a8, 0xe_0000),
        (0x26b0, 1),
        (0x26b4, 1),
        (0x26b8, 0),
        (0x26c0, 1),
        (0x26c4, 1),
        (0x277c, 0x1_0000),
        (0x2780, 0x1_0000),
    ] {
        put32(hw, at, v);
    }
    put64(hw, 0x10a8, p.active_mccs.unwrap_or(1));
    put64(
        hw,
        0x267c,
        if p.num_clusters > 1 {
            p.multi_cluster_core_mask
        } else {
            0
        },
    );
    hw[0x26d0..0x2700].fill(0xff);
    Ok(())
}

/// Inputs for G14G/G14X firmware 27.2 `HwDataB` inline words.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct HwDataG14Params {
    pub(crate) num_clusters: u32,
    pub(crate) total_active_cores: u32,
    /// ID register +0x18 (used for G14X `g14x_kick_masks` when `layout.wide_core_mask`).
    pub(crate) id_unk18: u32,
    pub(crate) active_mccs: Option<u64>,
    /// Packed active core mask (low 64 bits on G14G; full 128 bits on G14X).
    pub(crate) wide_core_mask: u128,
}

/// Writes the G14G/G14X firmware 27.2 `HwDataB` inline words (including `#6047`'s `+0x277e = 1`
/// progress monitor), per-engine kick masks, CRE/assisted-completion flags, `hardware_words`,
/// `active_mccs`, core mask, and active core count.
pub(crate) fn encode_hw_data_g14_inline(
    hw: &mut [u8],
    layout: &abi::Layout,
    p: &HwDataG14Params,
) -> Result<(), EncodeError> {
    if hw.len() < layout.hardware_bytes {
        return Err(EncodeError::BufferTooSmall);
    }
    let at = |offset: usize| layout.hardware_at(offset).ok_or(EncodeError::InvalidInput);
    for (offset, value) in abi::HW_DATA_B_INLINE_WORDS {
        put32(hw, at(offset)?, value);
    }
    let masks = if layout.wide_core_mask {
        let m = abi::g14x_kick_masks(p.id_unk18);
        if m.contains(&0) {
            return Err(EncodeError::InvalidInput);
        }
        m
    } else {
        [
            abi::engine_mask(p.num_clusters),
            abi::engine_mask(p.total_active_cores),
            abi::engine_mask(p.total_active_cores),
        ]
    };
    for (offset, mask) in [0x2668usize, 0x266c, 0x2670].into_iter().zip(masks) {
        put32(hw, at(offset)?, mask);
    }
    for offset in [0xfc0usize, 0x26b8] {
        put32(hw, at(offset)?, 1);
    }
    put32(hw, at(0x1054)?, u32::from(layout.assisted_completion));
    for &(offset, value) in layout.hardware_words {
        if offset + 4 > hw.len() {
            return Err(EncodeError::BufferTooSmall);
        }
        put32(hw, offset, value);
    }
    if let Some(mask) = p.active_mccs {
        put64(hw, at(0x10a8)?, mask);
    }
    if layout.wide_core_mask {
        put64(hw, 0x267c, p.wide_core_mask as u64);
        put64(hw, 0x2684, (p.wide_core_mask >> 64) as u64);
    } else {
        put64(hw, 0x267c, p.wide_core_mask as u64);
    }
    put32(hw, at(0x2684)?, p.total_active_cores);
    Ok(())
}

/// Plain-data representation of `HwDataShared1` (13.5/27.2 Globals +0xec).
#[derive(Clone, Copy, Debug)]
pub(crate) struct Shared1 {
    pub(crate) table: [i32; 16],
    pub(crate) unk_44: [u8; 0x60],
    pub(crate) unk_a4: u32,
    pub(crate) unk_a8: u32,
}

/// Writes `HwDataShared1` field-for-field at `at`.
pub(crate) fn encode_shared1(
    b: &mut [u8],
    at: usize,
    s: &Shared1,
) -> Result<(), EncodeError> {
    if at + SHARED1_BYTES > b.len() {
        return Err(EncodeError::BufferTooSmall);
    }
    for (i, &v) in s.table.iter().enumerate() {
        put32(b, at + 4 * i, v as u32);
    }
    b[at + 0x40..at + 0xa0].copy_from_slice(&s.unk_44);
    put32(b, at + 0xa0, s.unk_a4);
    put32(b, at + 0xa4, s.unk_a8);
    Ok(())
}

/// Plain-data representation of `HwDataShared3` (Power +0x4f0, Controller +0x62ac).
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct Shared3 {
    pub(crate) unk_0: u32,
    pub(crate) unk_4: u32,
    pub(crate) unk_8: u32,
    pub(crate) table: [u32; 16],
    pub(crate) unk_4c: u32,
}

/// Writes `HwDataShared3` field-for-field at `at`.
pub(crate) fn encode_shared3(
    b: &mut [u8],
    at: usize,
    s: &Shared3,
) -> Result<(), EncodeError> {
    if at + SHARED3_BYTES > b.len() {
        return Err(EncodeError::BufferTooSmall);
    }
    put32(b, at, s.unk_0);
    put32(b, at + 4, s.unk_4);
    put32(b, at + 8, s.unk_8);
    for (i, &v) in s.table.iter().enumerate() {
        put32(b, at + 0x0c + 4 * i, v);
    }
    put32(b, at + 0x4c, s.unk_4c);
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn get32(b: &[u8], at: usize) -> u32 {
        u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
    }
    fn get64(b: &[u8], at: usize) -> u64 {
        u64::from_le_bytes(b[at..at + 8].try_into().unwrap())
    }

    #[test]
    fn soft_float_f32_pct_matches_ieee754_exactly() {
        for &(num, den) in &[
            (0u32, 1000u32),
            (1000, 1000),
            (500, 1000),
            (1, 3),
            (2, 3),
            (375, 1398),
            (1_398_000_000 - 396_000_000, 1_398_000_000 - 396_000_000),
            (720_000_000 - 396_000_000, 1_398_000_000 - 396_000_000),
            (12345, 67890),
            (1, 100_000),
        ] {
            let expected = if num == 0 {
                0u32
            } else {
                (((num as f64) * 100.0 / (den as f64)) as f32).to_bits()
            };
            assert_eq!(f32_pct_bits(num, den), expected, "num={num} den={den}");
        }
    }

    #[test]
    fn queue_header_and_scheduler_context_g14g_and_g14x() {
        for layout in [&abi::LAYOUT_G14G, &abi::LAYOUT_G14X] {
            let mut ctx = [0u8; QUEUE_SCHEDULER_BYTES];
            init_scheduler_context(&mut ctx, layout).unwrap();
            assert_eq!(&ctx[..2], &u16::MAX.to_le_bytes());
            assert_eq!(ctx[5], 1);
            assert_eq!(ctx[layout.scheduler_marker], 0xff);

            let mut q = [0u8; QUEUE_RECORDS];
            let ptrs = [0x1000, 0x2000, 0x3000, 0x4000, 0x5000];
            put_queue_header(&mut q, layout, ptrs, PRIORITY_ROW).unwrap();
            assert_eq!(get64(&q, 0x00), 0x1000);
            assert_eq!(get64(&q, 0x08), 0x2000);
            assert_eq!(get64(&q, 0x10), 0x3000);
            assert_eq!(get64(&q, 0x18), 0x4000);
            assert_eq!(get64(&q, layout.queue_scheduler), 0x5000);
            assert_eq!(get32(&q, 0x30), 2);
            assert_eq!(get64(&q, 0x38), 0xffff_0000_0000_0000);
            for &off in layout.queue_sentinels {
                assert_eq!(get32(&q, off), u32::MAX);
            }
        }
    }

    #[test]
    fn globals_progress_and_hw_data_b_inline_carry_pr6047() {
        for layout in [&abi::LAYOUT_G14G, &abi::LAYOUT_G14X] {
            let mut globals = [0u8; 0x1250];
            encode_globals_progress(&mut globals[..layout.globals_bytes], layout).unwrap();
            assert_eq!(get32(&globals, layout.globals_at(0x9c8).unwrap()), 750);
            assert_eq!(get32(&globals, layout.globals_at(0x9cc).unwrap()), 800);
            assert_eq!(get32(&globals, layout.globals_at(0x99c).unwrap()), 100);

            let mut hw = [0u8; 0x3000];
            let params = HwDataG14Params {
                num_clusters: if layout.wide_core_mask { 2 } else { 1 },
                total_active_cores: if layout.wide_core_mask { 16 } else { 8 },
                id_unk18: 0x0222_0881,
                active_mccs: Some(0xf),
                wide_core_mask: if layout.wide_core_mask {
                    (0x7u128 << 64) | 0xffffu128
                } else {
                    0xff
                },
            };
            encode_hw_data_g14_inline(&mut hw, layout, &params).unwrap();
            // PR #6047 progress monitor word at G14G +0x277e (G14X +0x2786).
            assert_eq!(get32(&hw, layout.hardware_at(0x277e).unwrap()), 1);
            assert_eq!(get32(&hw, layout.hardware_at(0xfec).unwrap()), 24000);
            assert_eq!(
                get32(&hw, layout.hardware_at(0x1054).unwrap()),
                u32::from(layout.assisted_completion)
            );
            assert_eq!(get64(&hw, layout.hardware_at(0x10a8).unwrap()), 0xf);
            assert_eq!(
                get32(&hw, layout.hardware_at(0x2684).unwrap()),
                params.total_active_cores
            );
        }
    }

    #[test]
    fn hw_perf_table_and_aux_pstates_and_flush_ring() {
        let mut s = [PerfState::default(); 3];
        s[0] = PerfState {
            freq_hz: 396_000_000,
            pwr_mw: 500,
            core_mv: [600; HW_PERF_LANES],
            sram_mv: [720; HW_PERF_LANES],
            rails: 1,
        };
        s[1] = PerfState {
            freq_hz: 720_000_000,
            pwr_mw: 2500,
            core_mv: [700; HW_PERF_LANES],
            sram_mv: [750; HW_PERF_LANES],
            rails: 1,
        };
        s[2] = PerfState {
            freq_hz: 1_398_000_000,
            pwr_mw: 10500,
            core_mv: [900; HW_PERF_LANES],
            sram_mv: [900; HW_PERF_LANES],
            rails: 1,
        };
        let mut hw = [0u8; 0x3000];
        encode_hw_perf_table(&mut hw, &s, 1, 0x3f82_8f5c, false).unwrap();
        assert_eq!(get32(&hw, HW_PERF_RELATIVE_A), 0);
        assert_eq!(get32(&hw, HW_PERF_RELATIVE_A + 4), 20.0f32.to_bits());
        assert_eq!(get32(&hw, HW_PERF_RELATIVE_A + 8), 100.0f32.to_bits());
        assert_eq!(get32(&hw, HW_PERF_RELATIVE_B + 4), 0);
        assert_eq!(get32(&hw, HW_PERF_RELATIVE_B + 8), 100.0f32.to_bits());
        assert_eq!(get32(&hw, HW_PERF_FREQUENCY + 8), 1398);
        assert_eq!(get32(&hw, HW_PERF_CORE_VOLTAGE + 2 * HW_PERF_ROW_STRIDE), 900);
        assert_eq!(get32(&hw, HW_PERF_INDEX_MAP + 15 * 4), 15);

        let aux = [
            AuxPState { freq_hz: 400_000_000, volt_mv: [600, 620], lanes: 2 },
            AuxPState { freq_hz: 1_000_000_000, volt_mv: [800, 820], lanes: 2 },
        ];
        put_aux_pstates(&mut hw, abi::AUX_PSTATES_CS, &aux, 720_000).unwrap();
        assert_eq!(get32(&hw, abi::AUX_PSTATES_CS + abi::AUX_PSTATE_TOP), 1);
        assert_eq!(get32(&hw, abi::AUX_PSTATES_CS + abi::AUX_PSTATE_FREQUENCY + 4), 1000);
        // Row 0 lane 0 core=600 -> sram clamped to min_sram_mv=720.
        assert_eq!(get32(&hw, abi::AUX_PSTATES_CS + abi::AUX_PSTATE_SRAM_VOLTAGE), 720);

        let mut ctrl = [0u8; 0x40];
        assert_eq!(write_flush_ring(&mut ctrl, 0, 0x1010, 0x1040), Err(EncodeError::InvalidInput));
        write_flush_ring(&mut ctrl, 0x10, 0x1000, 0x1040).unwrap();
        assert_eq!(get64(&ctrl, 0x10), 0x1000);
        assert_eq!(get64(&ctrl, 0x18), 0x1040);

        assert_eq!(channel_allocation_size(0), Some(0x30));
        assert_eq!(channel_allocation_size(1), Some(256 * 0x18));
        assert_eq!(channel_allocation_size(25), Some(0x4000));
        assert_eq!(channel_allocation_size(28), Some(9 * 0x30));
        assert_eq!(channel_allocation_size(31), Some(512 * 0x48));
        assert_eq!(channel_allocation_size(34), None);
    }
}
