// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Tier 3 (G13/G14) firmware 27.2 render command, scene, and parameter-buffer encoders
//! with no kernel or MMIO dependencies.
//!
//! The TA (vertex) and 3D (fragment) data masters consume distinct records. This module
//! encodes the wire format for G13 (T8103/T6000/T6001), G14G (T8112), and G14X
//! (T6020/T6021/T6022) on firmware 27.2 using only plain data inputs and the layout tables
//! in [`super::v27_2_abi`].

use super::v27_2_abi as abi;
use super::v27_2_abi::{RenderCommand, RenderLayout};

/// Tiling control flag disabling multi-cluster tiling for single-cluster render layouts.
pub(crate) const TILECTL_DISABLE_CLUSTERING: u32 = 1 << 0;

/// G14G scene words the driver sets: the user buffer and the statistics.
pub(crate) const SCENE_USER_BUFFER: usize = 0x18;
pub(crate) const SCENE_STATISTICS: usize = 0x30;
/// The G14G scene word StartFragment names (+0x2c).
pub(crate) const SCENE_FRAGMENT_WORD: usize = 0x3c;
/// G14G TA job parameters 1 and tiling parameters, which StartVertex names at +0xc and +0x4.
pub(crate) const VERTEX_JOB_PARAMETERS1: usize = 0x38;
pub(crate) const VERTEX_TILING: usize = 0x3bc;
/// G14G 3D job parameters 1 and 2, which StartFragment names at +0xc and +0x4.
pub(crate) const FRAGMENT_JOB_PARAMETERS1: usize = 0x80;
pub(crate) const FRAGMENT_JOB_PARAMETERS2: usize = 0x3c8;
/// G14G 3D job parameters 3 (13.5 offset).
pub(crate) const FRAGMENT_JOB_PARAMETERS3: usize = 0x4b8;

/// Sub-allocations inside a render command slot buffer.
pub(crate) const INITBUF_AT: usize = 0xf00;
pub(crate) const OWN_BARRIER_AT: usize = 0xf40;
pub(crate) const FS_BARRIER_AT: usize = 0xf80;
pub(crate) const OWN_BARRIER_SIZE: usize = 0x40;

const _: () = assert!(FS_BARRIER_AT + OWN_BARRIER_SIZE <= abi::COMMAND_STRIDE);

/// 13.5 offset of the sampler array (encoder_params), where the 27.2 +0x10 band starts.
const FRAG_SAMPLERS13: usize = 0x8ac;
/// 13.5 offset of RunFragment.meta.
const FRAG_META13: usize = 0x8d0;
/// 13.5 offset of RunFragment.meta.event_seq (0x8d0 + 0x28).
const FRAG_EVENT_SEQ13: usize = 0x8f8;
/// 27.2 fragment stream size.
const FRAG_STREAM: u32 = abi::FRAGMENT_STREAM_BYTES as u32;
/// The 13.5 auxiliary framebuffer word (`AuxFBInfo::unk3`), G14X register 0x15049.
const AUX_FB_UNK3: u64 = 0x10_0000;

/// `ISP_ZLSCTL` (`0x15319`) depth/stencil transfer and compression control bits (G13..G18).
const ZLS_Z_COMPRESS_LOAD: u64 = 1 << 2;
const ZLS_S_COMPRESS_LOAD: u64 = 1 << 4;
const ZLS_Z_COMPRESS_STORE: u64 = 1 << 6;
const ZLS_S_COMPRESS_STORE: u64 = 1 << 8;
const ZLS_S_LOAD: u64 = 1 << 14;
const ZLS_Z_LOAD: u64 = 1 << 15;
const ZLS_S_STORE: u64 = 1 << 18;
const ZLS_Z_STORE: u64 = 1 << 19;

/// Derive the partial-render `ISP_ZLSCTL` word for `JobParameters3` (`+0x650` on G13/G14G,
/// `+0x938` on G14X and Classic G15/G16).
///
/// Unsplit renders read `ISP_ZLSCTL` from `JobParameters1` (`+0xd8`) or the main fragment
/// register list (`0x15319`), preserving `LOAD_OP_CLEAR` and `STORE_OP_DONT_CARE`. When a
/// tiler-heap overflow splits a render into partial passes, firmware preserves attached
/// depth/stencil planes across segments using `JobParameters3`: force load+store and align
/// compression enable bits with each attached plane's compression base, leaving absent
/// planes (`base == 0`) untouched.
#[inline]
pub(crate) const fn partial_zls_control_raw(
    zls_control: u64,
    depth_base: u64,
    depth_compression_base: u64,
    stencil_base: u64,
    stencil_compression_base: u64,
) -> u64 {
    let mut ctrl = zls_control;
    if depth_base != 0 {
        ctrl |= ZLS_Z_STORE | ZLS_Z_LOAD;
        if depth_compression_base != 0 {
            ctrl |= ZLS_Z_COMPRESS_STORE | ZLS_Z_COMPRESS_LOAD;
        } else {
            ctrl &= !(ZLS_Z_COMPRESS_STORE | ZLS_Z_COMPRESS_LOAD);
        }
    }
    if stencil_base != 0 {
        ctrl |= ZLS_S_STORE | ZLS_S_LOAD;
        if stencil_compression_base != 0 {
            ctrl |= ZLS_S_COMPRESS_STORE | ZLS_S_COMPRESS_LOAD;
        } else {
            ctrl &= !(ZLS_S_COMPRESS_STORE | ZLS_S_COMPRESS_LOAD);
        }
    }
    ctrl
}

/// Derive the Tier 3 partial-render `JobParameters3` `zls_control` word from `r`.
#[inline]
pub(crate) const fn partial_zls_control(r: &RenderParams) -> u64 {
    partial_zls_control_raw(
        r.zls_control,
        r.depth.base,
        r.depth.compression_base,
        r.stencil.base,
        r.stencil.compression_base,
    )
}

/// Encoding errors returned by pure wire encoders.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum EncodeError {
    /// An input parameter is invalid (e.g., unsupported sample count, missing G14X control word,
    /// or unmapped layout offset).
    InvalidInput,
    /// The destination command, stream, or record slice is shorter than required.
    BufferTooSmall,
}

/// GPU family selector for Tier 3 (firmware 27.2) render record encoding.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum GpuFamily {
    /// G13 (T8103/T6000/T6001): 13.5 G13 JobParameters1 inside the G14G 27.2 command envelope.
    G13,
    /// G14G (T8112): 13.5 G14 JobParameters1 inside the G14G 27.2 command envelope.
    G14,
    /// G14X (T6020/T6021/T6022): G14S register-list command layout.
    G14X,
}

/// Firmware queue addresses and completion stamp slot for a single data master.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct QueueInfo {
    pub(crate) queue: u64,
    pub(crate) stamp: u64,
    pub(crate) fw_stamp: u64,
    pub(crate) slot: u32,
}

/// Inputs shared by the vertex and fragment records of a render submission.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct Common {
    pub(crate) cmd_va: u64,
    pub(crate) stream_va: u64,
    pub(crate) tracking: u64,
    pub(crate) timestamps: u64,
    pub(crate) context: u32,
    pub(crate) sequence: u64,
    pub(crate) stamp_value: u32,
}

/// USC helper program descriptor (binary USC offset | 1, data pointer, config word).
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct HelperProgram {
    pub(crate) binary: u32,
    pub(crate) data: u64,
    pub(crate) config: u32,
}

/// USC stage descriptor (background or end-of-tile program).
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct UscStage {
    pub(crate) resource_spec: u64,
    pub(crate) usc: u32,
}

/// Depth or stencil load/store buffer descriptor.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct ZlsBuffer {
    pub(crate) base: u64,
    pub(crate) stride: u32,
    pub(crate) compression_base: u64,
    pub(crate) compression_stride: u32,
}

/// 13.5 `TilingParameters` wire block (0x30 active bytes + 0x70 zero padding = 0xa0 bytes,
/// sitting at `0x3bc..0x45c` right before `tpc` at `0x45c`).
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
#[repr(C)]
pub(crate) struct TilingParams {
    pub(crate) rgn_size: u32,
    pub(crate) unk_4: u32,
    pub(crate) ppp_ctrl: u32,
    pub(crate) x_max: u16,
    pub(crate) y_max: u16,
    pub(crate) te_screen: u32,
    pub(crate) te_mtile1: u32,
    pub(crate) te_mtile2: u32,
    pub(crate) tiles_per_mtile: u32,
    pub(crate) tpc_stride: u32,
    pub(crate) unk_24: u32,
    pub(crate) unk_28: u32,
    pub(crate) helper_cfg: u32,
    pub(crate) pad: [u8; 0x70],
}

const _: () = assert!(core::mem::size_of::<TilingParams>() == 0xa0);

impl Default for TilingParams {
    fn default() -> Self {
        Self {
            rgn_size: 0,
            unk_4: 0,
            ppp_ctrl: 0,
            x_max: 0,
            y_max: 0,
            te_screen: 0,
            te_mtile1: 0,
            te_mtile2: 0,
            tiles_per_mtile: 0,
            tpc_stride: 0,
            unk_24: 0,
            unk_28: 0,
            helper_cfg: 0,
            pad: [0; 0x70],
        }
    }
}

/// Derived tiling geometry for a render pass.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct TileInfo {
    pub(crate) params: TilingParams,
    pub(crate) utile_width: u32,
    pub(crate) utile_height: u32,
    pub(crate) tiles_x: u32,
    pub(crate) tiles_y: u32,
    pub(crate) tiles: u32,
    pub(crate) tiles_per_mtile_x: u32,
    pub(crate) tiles_per_mtile_y: u32,
    pub(crate) utiles_per_mtile_x: u32,
    pub(crate) utiles_per_mtile_y: u32,
    pub(crate) tpc_size: usize,
    pub(crate) meta1_blocks: u32,
    pub(crate) meta1_layer_stride: u32,
}

/// GPU virtual addresses owned by one render scene and its parameter buffer slot.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct SceneRefs {
    pub(crate) slot: u32,
    pub(crate) user_buffer: u64,
    pub(crate) statistics: u64,
    pub(crate) kernel_buffer: u64,
    pub(crate) tvb_tilemap: u64,
    pub(crate) cluster_tilemaps: u64,
    pub(crate) tpc: u64,
    pub(crate) tvb_heapmeta: u64,
    pub(crate) tvb_layermeta: u64,
    pub(crate) cluster_layermeta: u64,
    pub(crate) preempt_buf1: u64,
    pub(crate) preempt_buf2: u64,
    pub(crate) preempt_buf3: u64,
    pub(crate) meta1: u64,
    pub(crate) meta2: u64,
    pub(crate) meta3: u64,
    pub(crate) meta4: u64,
}

/// Parameter-buffer info record inputs written into the 27.2 `RENDER_INFO_BYTES` buffer.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct PbInfoParams {
    pub(crate) slot: u32,
    pub(crate) page_list: u64,
    pub(crate) page_list_size: u32,
    pub(crate) max_blocks: u32,
    pub(crate) block_list: u64,
    pub(crate) block_control: u64,
    pub(crate) block_size: u32,
    pub(crate) counter: u64,
    pub(crate) max_pages: u32,
    pub(crate) max_linear_pages: u32,
}

/// UAPI-independent render submission parameters consumed by the TA and 3D encoders.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct RenderParams {
    pub(crate) width: u16,
    pub(crate) height: u16,
    pub(crate) layers: u16,
    pub(crate) samples: u8,
    pub(crate) sample_size: u8,
    pub(crate) utile_width: u16,
    pub(crate) utile_height: u16,
    pub(crate) flags: u32,
    pub(crate) vdm_base: u64,
    pub(crate) multisample_control: u64,
    pub(crate) scissor_base: u64,
    pub(crate) depth_bias_base: u64,
    pub(crate) occlusion_query_base: u64,
    pub(crate) zls_control: u64,
    pub(crate) depth_dimensions: u32,
    pub(crate) depth_clear: u32,
    pub(crate) stencil_clear: u32,
    pub(crate) merge_upper_x: u32,
    pub(crate) merge_upper_y: u32,
    pub(crate) sampler_heap: u64,
    pub(crate) sampler_count: u16,
    pub(crate) vertex_helper: HelperProgram,
    pub(crate) fragment_helper: HelperProgram,
    pub(crate) background: UscStage,
    pub(crate) end_of_tile: UscStage,
    pub(crate) partial_background: UscStage,
    pub(crate) partial_end_of_tile: UscStage,
    pub(crate) depth: ZlsBuffer,
    pub(crate) stencil: ZlsBuffer,
}

/// Prepared per-render addresses and hardware configuration shared by TA and 3D encoding.
#[derive(Clone, Copy, Debug)]
pub(crate) struct RenderPrep {
    pub(crate) scene: SceneRefs,
    pub(crate) tile: TileInfo,
    pub(crate) scene27_va: u64,
    pub(crate) control_word_va: Option<u64>,
    pub(crate) info_va: u64,
    pub(crate) aux_fb_va: u64,
    pub(crate) usc_base: u64,
    pub(crate) family: GpuFamily,
    pub(crate) layout: &'static RenderLayout,
    pub(crate) tiling_control: u32,
    pub(crate) core_masks: [u32; 2],
}

/// Encoded MCache attachment table copied into StartVertex (+0x80) and StartFragment (+0xa0).
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct Attachments {
    pub(crate) bytes: [u8; 0x100],
    pub(crate) count: u8,
}

pub(crate) static EMPTY_ATTACHMENTS: Attachments = Attachments {
    bytes: [0; 0x100],
    count: 0,
};

impl Default for Attachments {
    fn default() -> Self {
        Self {
            bytes: [0; 0x100],
            count: 0,
        }
    }
}

/// Parameter-buffer maintenance command submitted before a render when its binding changes.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum BufferOp {
    Rebuild,
    Grow,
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

const fn align_up(a: u32, b: u32) -> u32 {
    (a + b - 1) & !(b - 1)
}

/// Encodes a firmware opcode-4 stamp dependency barrier record (64 bytes).
///
/// The caller must zero `record[..OWN_BARRIER_SIZE]` before calling so reserved
/// words remain zeroed across command-pool slot reuse.
pub(crate) fn encode_barrier(
    record: &mut [u8],
    wait_fw_stamp: u64,
    wait_target: u32,
    wait_slot: u32,
    own_target: u32,
) -> Result<(), EncodeError> {
    if record.len() < OWN_BARRIER_SIZE {
        return Err(EncodeError::BufferTooSmall);
    }
    put32(record, 0x00, 4);
    put64(record, 0x04, wait_fw_stamp);
    put64(record, 0x0c, wait_fw_stamp);
    put32(record, 0x14, wait_target);
    put32(record, 0x20, wait_slot);
    put32(record, 0x24, own_target);
    Ok(())
}

/// Encodes the G14 stamp dependency queued on the fragment queue immediately before RunFragment.
pub(crate) fn encode_own_barrier(
    record: &mut [u8],
    ta: &QueueInfo,
    ta_target: u32,
    fs_target: u32,
) -> Result<(), EncodeError> {
    encode_barrier(record, ta.fw_stamp, ta_target, ta.slot, fs_target)
}

/// Encodes a parameter-buffer Rebuild (op 6) or Grow (op 5) record.
#[inline(never)]
pub(crate) fn encode_buffer_op(
    rec: &mut [u8],
    c: &Common,
    slot: u32,
    info_va: u64,
    op: BufferOp,
) -> Result<(), EncodeError> {
    if rec.len() < 0x20 {
        return Err(EncodeError::BufferTooSmall);
    }
    put32(
        rec,
        0x00,
        match op {
            BufferOp::Rebuild => 6,
            BufferOp::Grow => 5,
        },
    );
    put32(rec, 0x04, c.context);
    put32(rec, 0x08, slot);
    // Rebuild is a range operation with zero count. Grow uses the published block producer.
    let info = match op {
        BufferOp::Rebuild => 0x14,
        BufferOp::Grow => 0x0c,
    };
    put64(rec, info, info_va);
    put32(rec, info + 8, c.stamp_value);
    Ok(())
}

/// Encodes the 27.2 scene object (`layout.scene_bytes`), relocating the user buffer,
/// statistics, and (on G14X) the TA/3D control-word pointers.
pub(crate) fn encode_scene27(
    scene27: &mut [u8],
    layout: &RenderLayout,
    user_buffer: u64,
    statistics: u64,
    control_word_va: Option<u64>,
) -> Result<(), EncodeError> {
    if scene27.len() < layout.scene_bytes {
        return Err(EncodeError::BufferTooSmall);
    }
    let user_off = layout
        .scene_at(SCENE_USER_BUFFER)
        .ok_or(EncodeError::InvalidInput)?;
    let stats_off = layout
        .scene_at(SCENE_STATISTICS)
        .ok_or(EncodeError::InvalidInput)?;
    put64(scene27, user_off, user_buffer);
    put64(scene27, stats_off, statistics);
    if !layout.scene_control_words.is_empty() {
        let word_va = control_word_va.ok_or(EncodeError::InvalidInput)?;
        for &at in layout.scene_control_words {
            if at + 8 > scene27.len() {
                return Err(EncodeError::BufferTooSmall);
            }
            put64(scene27, at, word_va);
        }
    }
    Ok(())
}

/// Encodes the 27.2 parameter-buffer info record (`abi::RENDER_INFO_BYTES`), mapping every
/// G14G offset through `layout.info_at`.
#[inline(never)]
pub(crate) fn encode_pb_info(
    record: &mut [u8],
    layout: &RenderLayout,
    p: &PbInfoParams,
) -> Result<(), EncodeError> {
    if record.len() < abi::RENDER_INFO_BYTES {
        return Err(EncodeError::BufferTooSmall);
    }
    let at = |offset: usize| layout.info_at(offset).ok_or(EncodeError::InvalidInput);
    put32(record, at(0x08)?, p.slot);
    put64(record, at(0x18)?, p.page_list);
    put64(record, at(0x20)?, p.page_list);
    put32(record, at(0x28)?, p.page_list_size);
    put32(record, at(0x30)?, p.max_blocks);
    put64(record, at(0x3c)?, p.block_list);
    put64(record, at(0x44)?, p.block_control);
    put32(record, at(0x4c)?, u32::MAX);
    put32(record, at(0x50)?, p.block_size);
    put64(record, at(0x5c)?, p.counter);
    put32(record, at(0x74)?, p.max_pages);
    put32(record, at(0x78)?, p.max_linear_pages);
    Ok(())
}

/// Header shared by every 27.2 command record: type, sequence, context, tracking.
fn header(b: &mut [u8], kind: u32, c: &Common) {
    put32(b, 0x00, kind);
    put64(b, 0x04, c.sequence);
    put32(b, 0x0c, c.context);
    put64(b, 0x10, c.tracking);
}

/// Writes a 27.2 Timestamp microsequence operation (start or end).
#[allow(clippy::too_many_arguments)]
fn timestamp_op(
    s: &mut [u8],
    at: usize,
    start: bool,
    q: &QueueInfo,
    command_time: u64,
    ts_pointers: u64,
    internal0: u64,
    internal1: u64,
    user: u64,
) {
    put32(s, at, if start { 0x8000_0003 } else { 3 });
    put64(s, at + 0x04, command_time);
    put64(s, at + 0x0c, ts_pointers);
    put64(
        s,
        at + 0x14,
        if start { ts_pointers } else { ts_pointers + 8 },
    );
    put64(s, at + 0x1c, q.queue);
    put64(s, at + 0x24, user);
    put64(s, at + 0x2c, internal0);
    put64(s, at + 0x34, internal1);
}

/// Verified 13.5 G14 / G13 vertex `JobParameters1` field offsets inside a 27.2 RunVertex
/// record (starting at `VERTEX_JOB_PARAMETERS1 = 0x38`).
struct VertexJp1Offsets {
    tvb_tilemap: usize,
    tpc: usize,
    tvb_heapmeta: usize,
    iogpu_unk_54: usize,
    iogpu_unk_56: usize,
    utile_config: usize,
    ppp_multisamplectl: usize,
    tvb_layermeta: usize,
    preempt_buf1: usize,
    preempt_buf2: usize,
    unk_80: usize,
    preempt_buf3: usize,
    vdm_ctrl_stream_base: usize,
    usc_exec_base_ta: usize,
    unk_f8: usize,
    helper_program: usize,
    helper_arg: usize,
    unk_118: usize,
}

const VTX_JP1_G14: VertexJp1Offsets = VertexJp1Offsets {
    tvb_tilemap: 0x48,
    tpc: 0x50,
    tvb_heapmeta: 0x58,
    iogpu_unk_54: 0x60,
    iogpu_unk_56: 0x68,
    utile_config: 0x70,
    ppp_multisamplectl: 0x78,
    tvb_layermeta: 0x80,
    preempt_buf1: 0x88,
    preempt_buf2: 0x90,
    unk_80: 0x98,
    preempt_buf3: 0xa0,
    vdm_ctrl_stream_base: 0xa8,
    usc_exec_base_ta: 0xe0,
    unk_f8: 0xe8,
    helper_program: 0xf0,
    helper_arg: 0xf8,
    unk_118: 0x108,
};

const VTX_JP1_G13: VertexJp1Offsets = VertexJp1Offsets {
    tvb_tilemap: 0x48,
    tpc: 0x58,
    tvb_heapmeta: 0x60,
    iogpu_unk_54: 0x68,
    iogpu_unk_56: 0x70,
    utile_config: 0x80,
    ppp_multisamplectl: 0x88,
    tvb_layermeta: 0x90,
    preempt_buf1: 0xa8,
    preempt_buf2: 0xb0,
    unk_80: 0xb8,
    preempt_buf3: 0xc0,
    vdm_ctrl_stream_base: 0xc8,
    usc_exec_base_ta: 0x118,
    unk_f8: 0x130,
    helper_program: 0x138,
    helper_arg: 0x140,
    unk_118: 0x150,
};

const VTX_JP1_G13_CLUSTER_TILEMAPS: usize = 0x50;
const VTX_JP1_G13_CLUSTER_META1: usize = 0x78;
const VTX_JP1_G13_CLUSTER_LAYERMETA: usize = 0x98;
const VTX_JP1_G13_CORE_MASK: usize = 0xa0;
const VTX_JP1_G13_CLUSTER_META2: usize = 0xd0;
const VTX_JP1_G13_CLUSTER_META3: usize = 0xd8;
const VTX_JP1_G13_TILING_CONTROL: usize = 0xe0;
const VTX_JP1_G13_CLUSTER_META4: usize = 0x120;
const VTX_JP1_G13_UNK_F0: usize = 0x128;
/// Vertex `JobParameters2.preempt_buf1` at 0x488 + 0x1c.
const VTX_JP2_PREEMPT_BUF1: usize = 0x4a4;

fn write_vertex_jp1(
    cmd: &mut [u8],
    o: &VertexJp1Offsets,
    r: &RenderParams,
    p: &RenderPrep,
    utile_config: u32,
) {
    let scene = &p.scene;
    put64(cmd, VERTEX_JOB_PARAMETERS1, 0x200);
    put32(cmd, VERTEX_JOB_PARAMETERS1 + 0x08, 0x1e3c_e508);
    put32(cmd, VERTEX_JOB_PARAMETERS1 + 0x0c, 0x1e3c_e508);
    put64(cmd, o.tvb_tilemap, scene.tvb_tilemap);
    put64(cmd, o.tpc, scene.tpc);
    put64(cmd, o.tvb_heapmeta, scene.tvb_heapmeta | 0x8000_0000_0000_0000);
    put64(cmd, o.iogpu_unk_54, 0x3a_0012_006b_0003);
    put64(cmd, o.iogpu_unk_56, 1);
    put32(cmd, o.utile_config, utile_config);
    put64(cmd, o.ppp_multisamplectl, r.multisample_control);
    put64(cmd, o.tvb_layermeta, scene.tvb_layermeta);
    put64(cmd, o.preempt_buf1, scene.preempt_buf1);
    put64(cmd, o.preempt_buf2, scene.preempt_buf2);
    put64(cmd, o.unk_80, 1);
    put64(cmd, o.preempt_buf3, scene.preempt_buf3 | 0x4_0000_0000_0000);
    put64(cmd, o.vdm_ctrl_stream_base, r.vdm_base);
    put64(cmd, o.usc_exec_base_ta, p.usc_base);
    put64(cmd, o.unk_f8, 0x8c60);
    put32(cmd, o.helper_program, r.vertex_helper.binary);
    put64(cmd, o.helper_arg, r.vertex_helper.data);
    put32(cmd, o.unk_118, 0x1c);
}

fn write_tiling_params(cmd: &mut [u8], at: usize, t: &TilingParams) {
    put32(cmd, at, t.rgn_size);
    put32(cmd, at + 0x04, t.unk_4);
    put32(cmd, at + 0x08, t.ppp_ctrl);
    put16(cmd, at + 0x0c, t.x_max);
    put16(cmd, at + 0x0e, t.y_max);
    put32(cmd, at + 0x10, t.te_screen);
    put32(cmd, at + 0x14, t.te_mtile1);
    put32(cmd, at + 0x18, t.te_mtile2);
    put32(cmd, at + 0x1c, t.tiles_per_mtile);
    put32(cmd, at + 0x20, t.tpc_stride);
    put32(cmd, at + 0x24, t.unk_24);
    put32(cmd, at + 0x28, t.unk_28);
    put32(cmd, at + 0x2c, t.helper_cfg);
    cmd[at + 0x30..at + 0xa0].fill(0);
}

/// Encodes the tiler (vertex) command and its microsequence stream.
///
/// The fragment completion stamp is the tiler's wakeup target. Command and Start record words
/// are written at their G14G offsets and mapped through `p.layout.vertex`; a G14X command
/// carries the register list in place of the G14G job parameters 1 and tiling parameters.
#[inline(never)]
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_vertex(
    cmd: &mut [u8],
    stream: &mut [u8],
    c: &Common,
    q: &QueueInfo,
    vertex_state: u64,
    r: &RenderParams,
    p: &RenderPrep,
    frag_stamp: u32,
    frag_slot: u32,
    timestamps: [u64; 2],
    attachments: &Attachments,
) -> Result<(), EncodeError> {
    let l: &RenderCommand = &p.layout.vertex;
    if cmd.len() < l.bytes || stream.len() < abi::VERTEX_STREAM_BYTES {
        return Err(EncodeError::BufferTooSmall);
    }
    let at = |offset: usize| l.at(offset).ok_or(EncodeError::InvalidInput);
    let va = |offset: usize| at(offset).map(|o| c.cmd_va + o as u64);
    header(cmd, 0, c);
    let scene = &p.scene;
    let (info_va, scene_va) = (p.info_va, p.scene27_va);
    // StartVertex and FinalizeVertex point past the state header word.
    let vertex_state = vertex_state + l.statistics;
    let samples_log2 = match r.samples {
        1 => 0u32,
        2 => 1,
        4 => 2,
        _ => return Err(EncodeError::InvalidInput),
    };
    let utile_config =
        ((p.tile.utile_width / 16) << 12) | ((p.tile.utile_height / 16) << 14) | samples_log2;
    put32(cmd, at(0x18)?, scene.slot);
    put64(cmd, at(0x20)?, info_va);
    put64(cmd, at(0x28)?, scene_va);
    put64(cmd, at(0x30)?, scene.kernel_buffer);

    match l.registers {
        None if p.family == GpuFamily::G13 => {
            let meta1 = if scene.meta1 != 0 {
                scene.meta1 | (u64::from(p.tile.meta1_layer_stride) << 50)
            } else {
                0
            };
            let meta4 = if scene.meta4 != 0 {
                scene.meta4 | 0x3000_0000_0000_0000
            } else {
                0
            };
            write_vertex_jp1(cmd, &VTX_JP1_G13, r, p, utile_config);
            put64(cmd, VTX_JP1_G13_CLUSTER_TILEMAPS, scene.cluster_tilemaps);
            put64(cmd, VTX_JP1_G13_CLUSTER_META1, meta1);
            put64(cmd, VTX_JP1_G13_CLUSTER_LAYERMETA, scene.cluster_layermeta);
            put32(cmd, VTX_JP1_G13_CORE_MASK, p.core_masks[0]);
            put32(cmd, VTX_JP1_G13_CORE_MASK + 4, p.core_masks[1]);
            put64(cmd, VTX_JP1_G13_CLUSTER_META2, scene.meta2);
            put64(cmd, VTX_JP1_G13_CLUSTER_META3, scene.meta3);
            put32(cmd, VTX_JP1_G13_TILING_CONTROL, p.tiling_control);
            put64(cmd, VTX_JP1_G13_CLUSTER_META4, meta4);
            put64(
                cmd,
                VTX_JP1_G13_UNK_F0,
                0x1c + u64::from(align_up(p.tile.meta1_blocks, 4)),
            );
        }
        None => write_vertex_jp1(cmd, &VTX_JP1_G14, r, p, utile_config),
        Some(list) => encode_vertex_registers(cmd, c.cmd_va, list, r, p, utile_config)?,
    }
    if l.registers.is_none() {
        // Tiling parameters at 0x3bc (13.5 block), + the new word at +0x30.
        write_tiling_params(cmd, VERTEX_TILING, &p.tile.params);
        put32(cmd, VERTEX_TILING + 0x30, scene.slot);
    }

    put64(cmd, at(0x45c)?, scene.tpc);
    put64(cmd, at(0x464)?, p.tile.tpc_size as u64);
    let mseq = at(0x46c)?;
    const STREAM: u32 = abi::VERTEX_STREAM_BYTES as u32;
    put64(cmd, mseq, c.stream_va);
    put32(cmd, mseq + 8, STREAM);
    put32(cmd, at(0x478)?, frag_slot);
    put32(cmd, at(0x47c)?, frag_stamp);
    put64(cmd, at(VTX_JP2_PREEMPT_BUF1)?, scene.preempt_buf1);
    put32(cmd, at(0x544)?, u32::MAX);
    put64(cmd, at(0x558)?, r.sampler_heap);
    put32(cmd, at(0x560)?, u32::from(r.sampler_count));
    put32(
        cmd,
        at(0x564)?,
        abi::compute_sampler_max(u32::from(r.sampler_count)),
    );
    // Allow a synchronous parameter-buffer request.
    put32(cmd, at(0x570)?, 1);
    // Vertex shader scratch flag: 13.5 uses_scratch is 8 bytes past sync_grow (0x570 -> 0x578).
    put32(cmd, at(0x578)?, u32::from(r.flags & 1 != 0));
    // Job meta at 0x580.
    put64(cmd, at(0x584)?, q.stamp);
    put64(cmd, at(0x58c)?, q.fw_stamp);
    put32(cmd, at(0x594)?, c.stamp_value);
    put32(cmd, at(0x598)?, q.slot);
    // flush_stamps: the firmware's per-queue completion walk stops at a command whose meta
    // leaves this clear, so the host stamp is never written and later commands never retire.
    put32(cmd, at(0x5a0)?, 1);
    put64(cmd, at(0x5a4)?, 0); // uuid
    let command_time = va(0x5cc)?;
    let ts = va(0x5d4)?;
    put64(cmd, at(0x5d4)?, c.timestamps);
    put64(cmd, at(0x5dc)?, c.timestamps + 8);
    put64(cmd, at(0x5e4)?, timestamps[0]);
    put64(cmd, at(0x5ec)?, timestamps[1]);
    let user = abi::user_timestamp_pointer(va(0x5e4)?, timestamps);
    let internal0 = va(0x61c)?;
    let internal1 = va(0x538)?;
    let flag = va(0x568)?;
    let unk_pointee = va(0x480)?;
    let unk_buf_0 = va(0x5b4)?;

    // Stream: StartVertex (0x19c, G14X 0x1a4), Timestamp, wait for the vertex pipe, Timestamp,
    // FinalizeVertex (0x9c), end.
    let s = stream;
    let sv = |offset: usize| l.start_at(offset).ok_or(EncodeError::InvalidInput);
    put32(s, 0x00, 5);
    match l.registers {
        None => {
            put64(s, 0x04, c.cmd_va + VERTEX_TILING as u64);
            put64(s, 0x0c, c.cmd_va + VERTEX_JOB_PARAMETERS1 as u64);
        }
        Some(list) => put64(s, abi::START_REGISTERS, c.cmd_va + list as u64),
    }
    put64(s, sv(0x14)?, info_va);
    put64(s, sv(0x1c)?, scene_va);
    put64(s, sv(0x24)?, vertex_state);
    put64(s, sv(0x2c)?, q.queue);
    put64(s, sv(0x34)?, flag);
    put32(s, sv(0x3c)?, c.context);
    put32(s, sv(0x40)?, 1);
    put32(s, sv(0x48)?, scene.slot);
    put64(s, sv(0x5c)?, unk_pointee);
    put64(s, sv(0x64)?, unk_buf_0);
    let list = sv(0x80)?;
    s[list..list + 0x100].copy_from_slice(&attachments.bytes);
    put32(s, sv(0x180)?, u32::from(attachments.count));
    put64(s, sv(0x188)?, c.sequence);
    put32(s, sv(0x190)?, q.slot);
    put32(
        s,
        sv(0x194)?,
        u32::from((p.tiling_control & TILECTL_DISABLE_CLUSTERING) != 0),
    );
    let [first, wait, second, fin] = l.stream();
    timestamp_op(
        s,
        first,
        true,
        q,
        command_time,
        ts,
        internal0,
        internal1,
        user,
    );
    put32(s, wait, l.wait_for_idle);
    timestamp_op(
        s,
        second,
        false,
        q,
        command_time,
        ts,
        internal0,
        internal1,
        user,
    );
    put32(s, fin, 6);
    put64(s, fin + 0x04, scene_va);
    put64(s, fin + 0x0c, info_va);
    put64(s, fin + 0x14, vertex_state);
    put64(s, fin + 0x1c, q.queue);
    put64(s, fin + 0x24, flag);
    put32(s, fin + 0x2c, c.context);
    put64(s, fin + 0x34, unk_pointee);
    put64(s, fin + 0x48, q.fw_stamp);
    put32(s, fin + 0x50, c.stamp_value);
    put32(s, fin + 0x78, (-(fin as i32)) as u32);
    put64(s, fin + 0x8d, va(0x60c)?);
    put32(s, fin + abi::FINALIZE_VERTEX_RECORD, abi::STREAM_END);
    debug_assert!(fin + abi::FINALIZE_VERTEX_RECORD + 4 <= STREAM as usize);
    Ok(())
}

/// Writes the G14X TA register list at `list`, in the order of [`abi::G14X_VERTEX_REGISTERS`].
fn encode_vertex_registers(
    cmd: &mut [u8],
    cmd_va: u64,
    list: usize,
    r: &RenderParams,
    p: &RenderPrep,
    utile_config: u32,
) -> Result<(), EncodeError> {
    let scene = &p.scene;
    let t = &p.tile.params;
    let tilemap = scene.tvb_tilemap;
    let cluster_tilemaps = scene.cluster_tilemaps;
    let heapmeta = scene.tvb_heapmeta | 0x8000_0000_0000_0000;
    let layermeta = scene.tvb_layermeta;
    let cluster_layermeta = scene.cluster_layermeta;
    let preempt1 = scene.preempt_buf1;
    let preempt2 = scene.preempt_buf2;
    let meta4 = scene.meta4;
    let user_buffer = abi::user_buffer_register(scene.user_buffer);
    let control_word = abi::control_word_register(
        p.control_word_va.ok_or(EncodeError::InvalidInput)?,
    );
    let values: [u64; abi::G14X_VERTEX_REGISTERS.len()] = [
        0x200,                                  // 0x10141, G14G job parameters 1 +0x0
        tilemap,                                // 0x1c039
        tilemap,                                // 0x1c9c8
        cluster_tilemaps,                       // 0x1c041
        cluster_tilemaps,                       // 0x1c9d0
        scene.tpc,                              // 0x1c0a1, TE_TPC_ADDR
        heapmeta,                               // 0x1c031
        heapmeta,                               // 0x1c9c0
        0x3a_0012_006b_0003,                    // 0x1c051, 13.5 iogpu_unk_54
        1,                                      // 0x1c061, 13.5 iogpu_unk_56
        u64::from(utile_config),                // 0x10149
        r.multisample_control,                  // 0x10139, PPP_MULTISAMPLECTL
        preempt1,                               // 0x10111
        preempt1,                               // 0x1c9b0
        preempt2,                               // 0x10119
        preempt2,                               // 0x1c9b8
        1,                                      // 0x1c958, G14G job parameters 1 +0x80
        scene.preempt_buf3 | 0x4_0000_0000_0000, // 0x1c950
        0,                                      // 0x1c930
        r.vdm_base,                             // 0x1c880, VDM_CTRL_STREAM_BASE
        0,                                      // 0x1c898
        scene.meta2,                            // 0x1c948
        scene.meta3,                            // 0x1c888
        u64::from(p.tiling_control),            // 0x1c890
        4,                                      // 0x1c918, 13.5 G14X tiling_control_2
        layermeta,                              // 0x1c079
        layermeta,                              // 0x1c9d8
        cluster_layermeta,                      // 0x1c089
        cluster_layermeta,                      // 0x1c9e0
        meta4,                                  // 0x16c41
        meta4,                                  // 0x1ca40
        0x1c + u64::from(align_up(p.tile.meta1_blocks, 4)), // 0x1c9a8, 13.5 G14X vtx_unk_f0
        scene.meta1,                            // 0x1c920
        0,                                      // 0x10151
        0,                                      // 0x1c199
        0,                                      // 0x1c1a1
        0,                                      // 0x1c1a9
        0,                                      // 0x1c1b1
        0,                                      // 0x1c1b9
        p.usc_base,                             // 0x10061, USC_EXEC_BASE_TA
        u64::from(r.vertex_helper.binary),      // 0x11801
        r.vertex_helper.data,                   // 0x11809
        u64::from(r.vertex_helper.config),      // 0x11f71
        u64::from(scene.slot),                  // 0x1c830, G14G tiling parameters +0x30
        user_buffer,                            // 0x1ca30, the scene's user buffer
        user_buffer,                            // 0x16c39
        control_word,                           // 0x1c910, the scene's control word, enabled
        u64::from(t.rgn_size),                  // 0x1c0b1, TE_PSG
        u64::from(t.rgn_size),                  // 0x1c850
        u64::from(t.unk_4),                     // 0x10131
        u64::from(t.ppp_ctrl),                  // 0x10121, PPP_CTRL
        u64::from(t.x_max) | (u64::from(t.y_max) << 16), // 0x10129, PPP_SCREEN
        u64::from(t.te_screen),                 // 0x101b9, TE_SCREEN
        u64::from(t.te_mtile1),                 // 0x1c069, TE_MTILE1
        u64::from(t.te_mtile2),                 // 0x1c071, TE_MTILE2
        u64::from(t.tiles_per_mtile),           // 0x1c081, TE_MTILE
        u64::from(t.tpc_stride),                // 0x1c0a9, TE_TPC
        u64::from(t.unk_24),                    // 0x10171
        u64::from(t.unk_28),                    // 0x10169
        0x1c,                                   // 0x12099, G14G job parameters 1 +0x118
        u64::from(t.unk_28 & 0x4fff),           // 0x1c9e8, 0x10169's value under mask 0x4fff
        0,                                      // 0x1ca10, uuid (0) | submission word (0)
        0,                                      // 0x14a1, as 0x1ca10
    ];
    let array = cmd
        .get_mut(list..list + abi::REGISTER_LIST_BYTES)
        .ok_or(EncodeError::BufferTooSmall)?;
    if abi::encode_registers(
        array,
        cmd_va + list as u64,
        &abi::G14X_VERTEX_REGISTERS,
        &values,
    ) {
        Ok(())
    } else {
        Err(EncodeError::InvalidInput)
    }
}

/// Translates 13.5 RunFragment offsets into G14G 27.2 offsets around the wider sampler and
/// metadata tail.
pub(crate) const fn frag_at(offset: usize) -> usize {
    if offset < FRAG_SAMPLERS13 {
        offset
    } else if offset < FRAG_META13 {
        offset + 0x10
    } else if offset < FRAG_EVENT_SEQ13 {
        offset + 0x14
    } else {
        offset + 0x18
    }
}

/// Verified 13.5 fragment `JobParameters1` offsets after the common `0x80..0xd8` prefix.
struct FragJp1TailOffsets {
    z_load: usize,
    z_store: usize,
    s_load: usize,
    s_store: usize,
    z_load_stride: usize,
    z_store_stride: usize,
    s_load_stride: usize,
    s_store_stride: usize,
    z_load_comp: usize,
    z_load_comp_stride: usize,
    z_store_comp: usize,
    z_store_comp_stride: usize,
    s_load_comp: usize,
    s_load_comp_stride: usize,
    s_store_comp: usize,
    s_store_comp_stride: usize,
    tvb_tilemap: usize,
    tvb_layermeta: usize,
    mtile_stride_dwords: usize,
    tvb_heapmeta: usize,
    tile_config: usize,
    aux_fb: usize,
    usc_exec_base_isp: usize,
    unk_140: usize,
    helper_program: usize,
    helper_arg: usize,
    unk_158: usize,
}

const FRAG_JP1_G14: FragJp1TailOffsets = FragJp1TailOffsets {
    z_load: 0xf0,
    z_store: 0xf8,
    s_load: 0x100,
    s_store: 0x108,
    z_load_stride: 0x130,
    z_store_stride: 0x138,
    s_load_stride: 0x140,
    s_store_stride: 0x148,
    z_load_comp: 0x150,
    z_load_comp_stride: 0x158,
    z_store_comp: 0x160,
    z_store_comp_stride: 0x168,
    s_load_comp: 0x170,
    s_load_comp_stride: 0x178,
    s_store_comp: 0x180,
    s_store_comp_stride: 0x188,
    tvb_tilemap: 0x190,
    tvb_layermeta: 0x198,
    mtile_stride_dwords: 0x1a0,
    tvb_heapmeta: 0x1a8,
    tile_config: 0x1b0,
    aux_fb: 0x1b8,
    usc_exec_base_isp: 0x1f0,
    unk_140: 0x1f8,
    helper_program: 0x200,
    helper_arg: 0x208,
    unk_158: 0x210,
};

const FRAG_JP1_G13: FragJp1TailOffsets = FragJp1TailOffsets {
    z_load: 0xe0,
    z_store: 0xe8,
    s_load: 0xf0,
    s_store: 0xf8,
    z_load_stride: 0x100,
    z_store_stride: 0x108,
    s_load_stride: 0x110,
    s_store_stride: 0x118,
    z_load_comp: 0x120,
    z_load_comp_stride: 0x128,
    z_store_comp: 0x130,
    z_store_comp_stride: 0x138,
    s_load_comp: 0x140,
    s_load_comp_stride: 0x148,
    s_store_comp: 0x150,
    s_store_comp_stride: 0x158,
    tvb_tilemap: 0x160,
    tvb_layermeta: 0x168,
    mtile_stride_dwords: 0x170,
    tvb_heapmeta: 0x178,
    tile_config: 0x180,
    aux_fb: 0x188,
    usc_exec_base_isp: 0x1c0,
    unk_140: 0x1c8,
    helper_program: 0x1d0,
    helper_arg: 0x1d8,
    unk_158: 0x1e0,
};

/// The fragment configuration both the G14G job parameters and the G14X registers carry.
struct FragmentTile {
    utile_config: u32,
    tile_config: u64,
    tib_blocks: u32,
    isp_ctl: u32,
    rgn_size: u64,
}

/// Encodes the fragment (3D) command and its microsequence stream.
///
/// Command words are written at their 13.5 offsets, translated to the G14G 27.2 command
/// ([`frag_at`]) and mapped through `p.layout.fragment`; a G14X command carries the register
/// list in place of the G14G job parameters 1 and 2.
#[inline(never)]
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_fragment(
    cmd: &mut [u8],
    stream: &mut [u8],
    c: &Common,
    q: &QueueInfo,
    fragment_state: u64,
    r: &RenderParams,
    p: &RenderPrep,
    timestamps: [u64; 2],
    attachments: &Attachments,
) -> Result<(), EncodeError> {
    let l: &RenderCommand = &p.layout.fragment;
    if cmd.len() < l.bytes || stream.len() < FRAG_STREAM as usize {
        return Err(EncodeError::BufferTooSmall);
    }
    let fragment_state = fragment_state + l.statistics;
    let scene = &p.scene;
    let samples_log2 = match r.samples {
        1 => 0u32,
        2 => 1,
        4 => 2,
        _ => return Err(EncodeError::InvalidInput),
    };
    let utile_config =
        ((p.tile.utile_width / 16) << 12) | ((p.tile.utile_height / 16) << 14) | samples_log2;
    let mut tile_config: u64 = 0x280;
    if r.layers > 1 {
        tile_config |= 1;
    }
    if r.flags & 2 != 0 {
        tile_config |= 0x10000;
    }
    let pixels_per_utile = u32::from(r.utile_width) * u32::from(r.utile_height);
    let tib_blocks = (u32::from(r.sample_size) * (pixels_per_utile << samples_log2)).div_ceil(2048);
    let isp_ctl = 0xc000u32 | (r.flags & (1 << 18)); // depth bias is integer
    let rgn_size = u64::from(p.tile.params.rgn_size);
    let (info_va, scene_va) = (p.info_va, p.scene27_va);

    let at = |o: usize| l.at(o).ok_or(EncodeError::InvalidInput);
    let fat = |o13: usize| at(frag_at(o13));
    let va = |o: usize| at(o).map(|a| c.cmd_va + a as u64);
    let w32 = |b: &mut [u8], o13: usize, v: u32| -> Result<(), EncodeError> {
        put32(b, fat(o13)?, v);
        Ok(())
    };
    let w64 = |b: &mut [u8], o13: usize, v: u64| -> Result<(), EncodeError> {
        put64(b, fat(o13)?, v);
        Ok(())
    };
    let w16 = |b: &mut [u8], o13: usize, v: u16| -> Result<(), EncodeError> {
        put16(b, fat(o13)?, v);
        Ok(())
    };

    // Header: 0x10 stays 0; microsequence at 0x14/0x1c; tracking slot at 0x20.
    put32(cmd, 0x00, 1);
    put64(cmd, 0x04, c.sequence);
    put32(cmd, 0x0c, c.context);
    let mseq = at(0x14)?;
    put64(cmd, mseq, c.stream_va);
    put32(cmd, mseq + 8, FRAG_STREAM);
    put64(cmd, at(0x20)?, c.tracking);
    put64(cmd, at(0x28)?, info_va);
    put64(cmd, at(0x30)?, scene_va);
    w64(cmd, 0x38, scene.kernel_buffer)?;
    w64(cmd, 0x40, scene.tvb_tilemap)?;
    w64(cmd, 0x48, r.multisample_control)?;
    w32(cmd, 0x50, u32::from(r.samples))?;
    w16(cmd, 0x54, p.tile.tiles_per_mtile_y as u16)?;
    w16(cmd, 0x56, p.tile.tiles_per_mtile_x as u16)?;
    w32(cmd, 0x68, r.merge_upper_x)?;
    w32(cmd, 0x6c, r.merge_upper_y)?;
    w64(cmd, 0x78, u64::from(p.tile.tiles))?;

    let g13 = p.family == GpuFamily::G13;
    if let Some(list) = l.registers {
        let tile = FragmentTile {
            utile_config,
            tile_config,
            tib_blocks,
            isp_ctl,
            rgn_size,
        };
        encode_fragment_registers(cmd, c.cmd_va, list, r, p, &tile)?;
        // Job parameters 3 keep their auxiliary framebuffer description (0x6d8).
        let base = 0x6d8;
        w32(cmd, base, isp_ctl)?;
        w32(cmd, base + 8, u32::from(r.width))?;
        w32(cmd, base + 0x0c, u32::from(r.height))?;
        w64(cmd, base + 0x10, AUX_FB_UNK3)?;
    } else {
        // Common JobParameters1 prefix (0x80..0xd8).
        w32(cmd, 0x80, utile_config)?;
        w64(cmd, 0x88, r.background.resource_spec)?;
        w64(cmd, 0x90, u64::from(r.background.usc))?;
        w64(cmd, 0x98, r.multisample_control)?;
        w64(cmd, 0xa0, r.scissor_base)?;
        w64(cmd, 0xa8, r.depth_bias_base)?;
        for base in [0xb0, 0x6d8] {
            w32(cmd, base, isp_ctl)?;
            w32(cmd, base + 8, u32::from(r.width))?;
            w32(cmd, base + 0x0c, u32::from(r.height))?;
            w64(cmd, base + 0x10, AUX_FB_UNK3)?;
        }
        w64(cmd, 0xc8, u64::from(r.depth_dimensions))?;
        w64(cmd, 0xd0, r.occlusion_query_base)?;
        w64(cmd, 0xd8, r.zls_control)?;

        let tail = if g13 {
            &FRAG_JP1_G13
        } else {
            w64(cmd, 0xe0, 0x404_0404)?; // unk_58_g14_0
            &FRAG_JP1_G14
        };
        for (o, v) in [
            (tail.z_load, r.depth.base),
            (tail.z_store, r.depth.base),
            (tail.s_load, r.stencil.base),
            (tail.s_store, r.stencil.base),
            (tail.z_load_stride, u64::from(r.depth.stride)),
            (tail.z_store_stride, u64::from(r.depth.stride)),
            (tail.s_load_stride, u64::from(r.stencil.stride)),
            (tail.s_store_stride, u64::from(r.stencil.stride)),
            (tail.z_load_comp, r.depth.compression_base),
            (tail.z_load_comp_stride, u64::from(r.depth.compression_stride)),
            (tail.z_store_comp, r.depth.compression_base),
            (tail.z_store_comp_stride, u64::from(r.depth.compression_stride)),
            (tail.s_load_comp, r.stencil.compression_base),
            (tail.s_load_comp_stride, u64::from(r.stencil.compression_stride)),
            (tail.s_store_comp, r.stencil.compression_base),
            (tail.s_store_comp_stride, u64::from(r.stencil.compression_stride)),
            (tail.tvb_tilemap, scene.tvb_tilemap),
            (tail.tvb_layermeta, scene.tvb_layermeta),
            (tail.mtile_stride_dwords, (4 * rgn_size) << 24),
            (tail.tvb_heapmeta, scene.tvb_heapmeta),
            (tail.tile_config, tile_config),
            (tail.aux_fb, p.aux_fb_va),
            (tail.usc_exec_base_isp, p.usc_base),
            (tail.unk_140, 0x8c60),
            (tail.helper_arg, r.fragment_helper.data),
            (tail.unk_158, 0x1c),
        ] {
            w64(cmd, o, v)?;
        }
        w32(cmd, tail.helper_program, r.fragment_helper.binary)?;

        // Job parameters 2 (0x3c8..0x4b8), + the new JP2+0x44 = buffer slot (cmd+0x40c).
        w32(cmd, 0x3c8, r.end_of_tile.resource_spec as u32)?;
        w32(cmd, 0x3cc, r.end_of_tile.usc)?;
        w32(cmd, 0x3d8, r.merge_upper_x)?;
        w32(cmd, 0x3dc, r.merge_upper_y)?;
        w16(cmd, 0x3e8, p.tile.utiles_per_mtile_y as u16)?;
        w16(cmd, 0x3ea, p.tile.utiles_per_mtile_x as u16)?;
        w32(
            cmd,
            0x3f0,
            ((p.tile.tiles_y - 1) << 12) | (p.tile.tiles_x - 1),
        )?;
        w32(cmd, 0x3f4, tib_blocks)?;
        w32(cmd, 0x3f8, r.depth_clear)?;
        w32(
            cmd,
            0x3fc,
            if g13 {
                r.stencil_clear | 0x400
            } else {
                r.stencil_clear
            },
        )?;
        w32(cmd, 0x404, 1)?; // unk_3c
        w32(cmd, 0x408, r.fragment_helper.config)?;
        put32(cmd, at(0x40c)?, scene.slot);
    }

    // Job parameters 3 (13.5 fill starting at 0x4b8).
    for (o, v) in [
        (0x4b8, r.depth_bias_base),
        (0x4c8, r.scissor_base),
        (0x4d8, r.occlusion_query_base),
        (0x610, r.partial_background.resource_spec),
        (0x618, u64::from(r.partial_background.usc)),
        (0x640, r.partial_background.resource_spec),
        (0x648, u64::from(r.partial_background.usc)),
        (0x650, partial_zls_control(r)),
        (0x658, if g13 { 0 } else { 0x404_0404 }),
        (0x660, r.depth.base),
        (0x668, u64::from(r.depth.stride)),
        (0x670, u64::from(r.depth.compression_stride)),
        (0x678, r.depth.base),
        (0x680, r.depth.base),
        (0x688, r.depth.compression_base),
        (0x690, r.stencil.base),
        (0x698, u64::from(r.stencil.stride)),
        (0x6a0, u64::from(r.stencil.compression_stride)),
        (0x6a8, r.stencil.base),
        (0x6b0, r.stencil.base),
        (0x6b8, r.stencil.compression_base),
        (0x6f0, tile_config),
        (0x768, u64::from(r.depth_dimensions)),
    ] {
        w64(cmd, o, v)?;
    }
    w32(cmd, 0x6d0, tib_blocks)?;
    for base in [0x700usize, 0x720] {
        w32(cmd, base + 0x0c, r.partial_end_of_tile.resource_spec as u32)?;
        w32(cmd, base + 0x14, r.partial_end_of_tile.usc)?;
    }
    w32(cmd, 0x740, r.depth_clear)?;
    w32(cmd, 0x744, r.stencil_clear)?;
    w32(cmd, 0x748, u32::from(r.sample_size))?;

    // EncoderParams + JobMeta + timestamps tail.
    put64(cmd, at(0x8bc)?, r.sampler_heap);
    put32(cmd, at(0x8c4)?, u32::from(r.sampler_count));
    put32(
        cmd,
        at(0x8c8)?,
        abi::compute_sampler_max(u32::from(r.sampler_count)),
    );
    w32(cmd, 0x8a8, u32::MAX)?; // encoder_params.unk_mask
    w32(cmd, 0x8bc, u32::from(r.flags & 2 != 0))?; // process_empty_tiles
    w32(cmd, 0x8c0, 1)?; // no_clear_pipeline_textures
    w64(cmd, FRAG_META13 + 0x04, q.stamp)?;
    w64(cmd, FRAG_META13 + 0x0c, q.fw_stamp)?;
    w32(cmd, FRAG_META13 + 0x14, c.stamp_value)?;
    w32(cmd, FRAG_META13 + 0x18, q.slot)?;
    // flush_stamps (0x904): required for the firmware's per-queue completion walk.
    put32(cmd, at(0x904)?, 1);
    w64(cmd, 0x910, 1)?; // unk_buf_10
    w64(cmd, 0x920, c.timestamps)?; // timestamp_pointers.start_addr
    w64(cmd, 0x928, c.timestamps + 8)?; // timestamp_pointers.end_addr
    put64(cmd, at(0x948)?, timestamps[0]);
    put64(cmd, at(0x950)?, timestamps[1]);

    let command_time = va(0x930)?;
    let ts = va(0x938)?;
    let user = abi::user_timestamp_pointer(va(0x948)?, timestamps);
    let internal0 = va(0x980)?;
    let internal1 = va(0x89c)?;
    let busy = va(0x888)?;
    let unk_pointee = va(0x8d8)?;
    let flag = va(0x8dc)?;
    let flag758 = va(0x770)?;
    let unk_buf_0 = va(0x918)?;
    let scene_word = p
        .layout
        .scene_at(SCENE_FRAGMENT_WORD)
        .ok_or(EncodeError::InvalidInput)? as u64;

    // op 7 StartFragment (0x1b4, G14X 0x1bc).
    let s = stream;
    let sf = |offset: usize| l.start_at(offset).ok_or(EncodeError::InvalidInput);
    put32(s, 0x00, 7);
    match l.registers {
        None => {
            put64(s, 0x04, c.cmd_va + FRAGMENT_JOB_PARAMETERS2 as u64);
            put64(s, 0x0c, c.cmd_va + FRAGMENT_JOB_PARAMETERS1 as u64);
        }
        Some(list) => put64(s, abi::START_REGISTERS, c.cmd_va + list as u64),
    }
    put64(s, sf(0x14)?, scene_va);
    put64(s, sf(0x1c)?, fragment_state);
    put64(s, sf(0x24)?, busy);
    put64(s, sf(0x2c)?, scene_va + scene_word);
    put64(s, sf(0x34)?, unk_pointee);
    put64(s, sf(0x3c)?, flag);
    put64(s, sf(0x44)?, q.queue);
    put64(s, sf(0x4c)?, c.cmd_va);
    put32(s, sf(0x54)?, c.context);
    put32(s, sf(0x58)?, 1);
    put32(s, sf(0x60)?, scene.slot);
    put32(s, sf(0x64)?, 0); // sync_grow
    put32(s, sf(0x68)?, 0); // event_seq
    put32(s, sf(0x6c)?, 0); // evctl_index
    put64(s, sf(0x74)?, flag758);
    put64(s, sf(0x7c)?, unk_buf_0);
    put64(s, sf(0x98)?, 0); // uuid
    let list = sf(0xa0)?;
    s[list..list + 0x100].copy_from_slice(&attachments.bytes);
    put32(s, sf(0x1a0)?, u32::from(attachments.count));
    put64(s, sf(0x1a8)?, c.sequence);
    put32(s, sf(0x1b0)?, q.slot);
    let [first, wait, second, fin] = l.stream();
    timestamp_op(
        s,
        first,
        true,
        q,
        command_time,
        ts,
        internal0,
        internal1,
        user,
    );
    put32(s, wait, l.wait_for_idle);
    timestamp_op(
        s,
        second,
        false,
        q,
        command_time,
        ts,
        internal0,
        internal1,
        user,
    );
    // op 8 FinalizeFragment (0xbc).
    put32(s, fin, 8);
    put64(s, fin + 0x04, 0); // uuid
    put64(s, fin + 0x0c, q.fw_stamp);
    put32(s, fin + 0x14, c.stamp_value);
    put64(s, fin + 0x1c, scene_va);
    put64(s, fin + 0x24, info_va);
    put32(s, fin + 0x2c, 1);
    put64(s, fin + 0x30, fragment_state);
    put64(s, fin + 0x38, unk_pointee);
    put64(s, fin + 0x40, flag);
    put64(s, fin + 0x48, busy);
    put64(s, fin + 0x50, q.queue);
    put64(s, fin + 0x58, c.cmd_va);
    put32(s, fin + 0x60, c.context);
    put64(s, fin + 0x64, flag758);
    put32(s, fin + 0x98, (-(fin as i32)) as u32);
    s[fin + 0x9c] = 0;
    put64(s, fin + 0xad, va(0x970)?);
    put32(s, fin + 0xb5, q.slot);
    put32(s, fin + abi::FINALIZE_FRAGMENT_RECORD, abi::STREAM_END);
    debug_assert!(fin + abi::FINALIZE_FRAGMENT_RECORD + 4 <= FRAG_STREAM as usize);
    Ok(())
}

/// Writes the G14X 3D register list at `list`, in the order of [`abi::G14X_FRAGMENT_REGISTERS`].
fn encode_fragment_registers(
    cmd: &mut [u8],
    cmd_va: u64,
    list: usize,
    r: &RenderParams,
    p: &RenderPrep,
    f: &FragmentTile,
) -> Result<(), EncodeError> {
    let scene = &p.scene;
    let isp_mtile_size =
        u64::from(p.tile.utiles_per_mtile_y | (p.tile.utiles_per_mtile_x << 16));
    let tile_counts = u64::from(((p.tile.tiles_y - 1) << 12) | (p.tile.tiles_x - 1));
    let aux_fb = p.aux_fb_va;
    let user_buffer = abi::user_buffer_register(scene.user_buffer);
    // 13.5 G14X `frg_tilecfg`: fixed low bits, layered renders (bit 32), bit 37, utile size
    // (utile_config bits 12..15 at 40) and last tile column and row (44, 53).
    let frg_tilecfg = 0x3_6011
        | (if r.layers > 1 { 0x1_0000_0000 } else { 0 })
        | 0x20_0000_0000
        | ((u64::from(f.utile_config) & 0xf000) << 28)
        | (u64::from(p.tile.tiles_x - 1) << 44)
        | (u64::from(p.tile.tiles_y - 1) << 53);
    let depth = &r.depth;
    let stencil = &r.stencil;
    let values: [u64; abi::G14X_FRAGMENT_REGISTERS.len()] = [
        1,                                             // 0x1739
        u64::from(f.utile_config),                     // 0x10009
        u64::from(r.end_of_tile.resource_spec as u32), // 0x15379
        u64::from(r.end_of_tile.usc),                  // 0x15381
        r.background.resource_spec,                    // 0x15369
        u64::from(r.background.usc),                   // 0x15371
        u64::from(r.merge_upper_x),                    // 0x15131
        u64::from(r.merge_upper_y),                    // 0x15139
        0,                                             // 0x100a1
        0,                                             // 0x15069
        0,                                             // 0x15071
        0,                                             // 0x16058
        r.multisample_control,                         // 0x10019
        isp_mtile_size,                                // 0x100b1, ISP_MTILE_SIZE
        isp_mtile_size,                                // 0x16030
        tile_counts,                                   // 0x100d9
        scene.tvb_heapmeta,                            // 0x16098
        r.scissor_base,                                // 0x15109, ISP_SCISSOR_BASE
        r.depth_bias_base,                             // 0x15101, ISP_DBIAS_BASE
        u64::from(f.isp_ctl),                          // 0x15021
        (u64::from(r.height) << 32) | u64::from(r.width), // 0x15211
        AUX_FB_UNK3,                                   // 0x15049
        u64::from(f.tib_blocks),                       // 0x10051
        u64::from(r.depth_dimensions),                 // 0x15321, ISP_ZLS_PIXELS
        u64::from(r.depth_clear),                      // 0x15301, ISP_BGOBJDEPTH
        u64::from(r.stencil_clear),                    // 0x15309, ISP_BGOBJVALS
        r.occlusion_query_base,                        // 0x15311, ISP_OCLQRY_BASE
        r.zls_control,                                 // 0x15319, ISP_ZLSCTL
        0x404_0404,                                    // 0x15349, G14G JP1 +0x58
        0,                                             // 0x15351
        depth.base,                                    // 0x15329, ISP_ZLOAD_BASE
        depth.base,                                    // 0x15331, ISP_ZSTORE_BASE
        stencil.base,                                  // 0x15339
        stencil.base,                                  // 0x15341
        0,                                             // 0x15231
        0,                                             // 0x15221
        0,                                             // 0x15239
        0,                                             // 0x15229
        u64::from(depth.stride),                       // 0x15401, load
        u64::from(depth.stride),                       // 0x15421, store
        u64::from(stencil.stride),                     // 0x15409, load
        u64::from(stencil.stride),                     // 0x15429, store
        depth.compression_base,                        // 0x153c1, load
        u64::from(depth.compression_stride),           // 0x15411
        depth.compression_base,                        // 0x153c9, store
        u64::from(depth.compression_stride),           // 0x15431
        stencil.compression_base,                      // 0x153d1, load
        u64::from(stencil.compression_stride),         // 0x15419
        stencil.compression_base,                      // 0x153d9, store
        u64::from(stencil.compression_stride),         // 0x15439
        scene.tvb_tilemap,                             // 0x16429
        scene.tvb_layermeta,                           // 0x16060
        (4 * f.rgn_size) << 24,                        // 0x16431
        f.tile_config,                                 // 0x10039
        0,                                             // 0x16451, ISP_RENDER_ORIGIN
        u64::from(r.fragment_helper.binary),           // 0x11821
        r.fragment_helper.data,                        // 0x11829
        u64::from(r.fragment_helper.config),           // 0x11f79
        0,                                             // 0x15359
        p.usc_base,                                    // 0x10069, USC_EXEC_BASE_ISP
        0,                                             // 0x16020
        aux_fb,                                        // 0x16461
        aux_fb,                                        // 0x16090
        0x1c,                                          // 0x120a1, G14G JP1 +0x158
        0,                                             // 0x160a8
        frg_tilecfg,                                   // 0x16068
        0,                                             // 0x160b8
        u64::from(scene.slot),                         // 0x1c838, G14G JP2 +0x44
        user_buffer,                                   // 0x1ca28, scene user buffer
        0,                                             // 0x160e0
        0,                                             // 0x1499
    ];
    let array = cmd
        .get_mut(list..list + abi::REGISTER_LIST_BYTES)
        .ok_or(EncodeError::BufferTooSmall)?;
    if abi::encode_registers(
        array,
        cmd_va + list as u64,
        &abi::G14X_FRAGMENT_REGISTERS,
        &values,
    ) {
        Ok(())
    } else {
        Err(EncodeError::InvalidInput)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn get16(b: &[u8], at: usize) -> u16 {
        u16::from_le_bytes(b[at..at + 2].try_into().unwrap())
    }
    fn get32(b: &[u8], at: usize) -> u32 {
        u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
    }
    fn get64(b: &[u8], at: usize) -> u64 {
        u64::from_le_bytes(b[at..at + 8].try_into().unwrap())
    }

    fn sample_common() -> Common {
        Common {
            cmd_va: 0xfa00_1000_0000,
            stream_va: 0xfa00_2000_0000,
            tracking: 0xfa00_3000_0000,
            timestamps: 0xfa00_4000_0000,
            context: 7,
            sequence: 0x1234_5678_9abc_def0,
            stamp_value: 0x300,
        }
    }

    fn sample_queue(slot: u32) -> QueueInfo {
        QueueInfo {
            queue: 0xfa00_5000_0000 + u64::from(slot) * 0x1000,
            stamp: 0xfa00_6000_0000 + u64::from(slot) * 0x100,
            fw_stamp: 0xfa00_7000_0000 + u64::from(slot) * 0x100,
            slot,
        }
    }

    fn sample_render() -> RenderParams {
        RenderParams {
            width: 640,
            height: 480,
            layers: 1,
            samples: 1,
            sample_size: 4,
            utile_width: 32,
            utile_height: 32,
            flags: 3, // scratch + process_empty_tiles
            vdm_base: 0x11_2233_4400,
            multisample_control: 0x5566_7788_99aa_bbcc,
            scissor_base: 0x10_0001_0000,
            depth_bias_base: 0x10_0002_0000,
            occlusion_query_base: 0x10_0003_0000,
            zls_control: 0xdead_beef_0000_0001,
            depth_dimensions: 0x01df_027f,
            depth_clear: 0x3f80_0000,
            stencil_clear: 0x5a,
            merge_upper_x: 0x4380_0000,
            merge_upper_y: 0x4370_0000,
            sampler_heap: 0x20_0000_0000,
            sampler_count: 5,
            vertex_helper: HelperProgram {
                binary: 0x101,
                data: 0x21_0000_0000,
                config: 0x44,
            },
            fragment_helper: HelperProgram {
                binary: 0x201,
                data: 0x22_0000_0000,
                config: 0x55,
            },
            background: UscStage {
                resource_spec: 0x1111_2222_3333_4444,
                usc: 0x3000,
            },
            end_of_tile: UscStage {
                resource_spec: 0x5555_6666,
                usc: 0x4000,
            },
            partial_background: UscStage {
                resource_spec: 0x7777_8888_9999_aaaa,
                usc: 0x5000,
            },
            partial_end_of_tile: UscStage {
                resource_spec: 0xbbbb_cccc,
                usc: 0x6000,
            },
            depth: ZlsBuffer {
                base: 0x30_0000_0000,
                stride: 0x1000,
                compression_base: 0x31_0000_0000,
                compression_stride: 0x200,
            },
            stencil: ZlsBuffer {
                base: 0x32_0000_0000,
                stride: 0x800,
                compression_base: 0x33_0000_0000,
                compression_stride: 0x100,
            },
        }
    }

    fn sample_prep(family: GpuFamily) -> RenderPrep {
        let layout = match family {
            GpuFamily::G13 | GpuFamily::G14 => &abi::RENDER_G14G,
            GpuFamily::G14X => &abi::RENDER_G14X,
        };
        RenderPrep {
            scene: SceneRefs {
                slot: 3,
                user_buffer: 0xfa00_8000_0000,
                statistics: 0xfa00_8100_0000,
                kernel_buffer: 0xfa00_8200_0000,
                tvb_tilemap: 0xfa00_8300_0000,
                cluster_tilemaps: 0xfa00_8400_0000,
                tpc: 0xfa00_8500_0000,
                tvb_heapmeta: 0xfa00_8600_0000,
                tvb_layermeta: 0xfa00_8700_0000,
                cluster_layermeta: 0xfa00_8800_0000,
                preempt_buf1: 0xfa00_8900_0000,
                preempt_buf2: 0xfa00_8a00_0000,
                preempt_buf3: 0xfa00_8b00_0000,
                meta1: 0xfa00_8c00_0000,
                meta2: 0xfa00_8d00_0000,
                meta3: 0xfa00_8e00_0000,
                meta4: 0xfa00_8f00_0000,
            },
            tile: TileInfo {
                params: TilingParams {
                    rgn_size: 0x20,
                    unk_4: 0x11,
                    ppp_ctrl: 0x22,
                    x_max: 639,
                    y_max: 479,
                    te_screen: 0x33,
                    te_mtile1: 0x44,
                    te_mtile2: 0x55,
                    tiles_per_mtile: 0x66,
                    tpc_stride: 0x77,
                    unk_24: 0x88,
                    unk_28: 0x9999,
                    helper_cfg: 0x44,
                    pad: [0; 0x70],
                },
                utile_width: 32,
                utile_height: 32,
                tiles_x: 20,
                tiles_y: 15,
                tiles: 300,
                tiles_per_mtile_x: 5,
                tiles_per_mtile_y: 4,
                utiles_per_mtile_x: 5,
                utiles_per_mtile_y: 4,
                tpc_size: 0x4000,
                meta1_blocks: 5,
                meta1_layer_stride: 2,
            },
            scene27_va: 0xfa00_9000_0000,
            control_word_va: (family == GpuFamily::G14X).then_some(0xfa00_9100_0000),
            info_va: 0xfa00_9200_0000,
            aux_fb_va: 0xfa00_9300_0000,
            usc_base: 0x10_0000_0000,
            family,
            layout,
            tiling_control: 0xa040 | TILECTL_DISABLE_CLUSTERING,
            core_masks: [0xffff, 0x00ff],
        }
    }

    #[test]
    fn own_barrier_and_buffer_op_wire() {
        let ta = sample_queue(11);
        let mut barrier = [0u8; OWN_BARRIER_SIZE];
        encode_own_barrier(&mut barrier, &ta, 0x200, 0x300).unwrap();
        assert_eq!(get32(&barrier, 0x00), 4);
        assert_eq!(get64(&barrier, 0x04), ta.fw_stamp);
        assert_eq!(get64(&barrier, 0x0c), ta.fw_stamp);
        assert_eq!(get32(&barrier, 0x14), 0x200);
        assert_eq!(get32(&barrier, 0x20), 11);
        assert_eq!(get32(&barrier, 0x24), 0x300);

        let c = sample_common();
        let mut rec = [0u8; 0x40];
        encode_buffer_op(&mut rec, &c, 3, 0xfa00_9200_0000, BufferOp::Rebuild).unwrap();
        assert_eq!(get32(&rec, 0x00), 6);
        assert_eq!(get32(&rec, 0x04), c.context);
        assert_eq!(get32(&rec, 0x08), 3);
        assert_eq!(get64(&rec, 0x14), 0xfa00_9200_0000);
        assert_eq!(get32(&rec, 0x1c), c.stamp_value);

        rec.fill(0);
        encode_buffer_op(&mut rec, &c, 3, 0xfa00_9200_0000, BufferOp::Grow).unwrap();
        assert_eq!(get32(&rec, 0x00), 5);
        assert_eq!(get64(&rec, 0x0c), 0xfa00_9200_0000);
        assert_eq!(get32(&rec, 0x14), c.stamp_value);
    }

    #[test]
    fn scene27_and_pb_info_g14g_and_g14x() {
        let mut s_g14g = [0u8; 0x48];
        encode_scene27(&mut s_g14g, &abi::RENDER_G14G, 0x1111, 0x2222, None).unwrap();
        assert_eq!(get64(&s_g14g, 0x18), 0x1111);
        assert_eq!(get64(&s_g14g, 0x30), 0x2222);

        let mut s_g14x = [0u8; 0x58];
        assert_eq!(
            encode_scene27(&mut s_g14x, &abi::RENDER_G14X, 0x1111, 0x2222, None),
            Err(EncodeError::InvalidInput)
        );
        encode_scene27(
            &mut s_g14x,
            &abi::RENDER_G14X,
            0x1111,
            0x2222,
            Some(0x3333),
        )
        .unwrap();
        // G14X control words sit at +0x0 and +0x8; scene words shift by +0x10.
        assert_eq!(get64(&s_g14x, 0x00), 0x3333);
        assert_eq!(get64(&s_g14x, 0x08), 0x3333);
        assert_eq!(get64(&s_g14x, 0x28), 0x1111);
        assert_eq!(get64(&s_g14x, 0x40), 0x2222);

        let info = PbInfoParams {
            slot: 3,
            page_list: 0xaa00,
            page_list_size: 0x1000,
            max_blocks: 64,
            block_list: 0xbb00,
            block_control: 0xcc00,
            block_size: 0x8000,
            counter: 42,
            max_pages: 512,
            max_linear_pages: 128,
        };
        let mut buf_g14g = [0u8; abi::RENDER_INFO_BYTES];
        encode_pb_info(&mut buf_g14g, &abi::RENDER_G14G, &info).unwrap();
        assert_eq!(get32(&buf_g14g, 0x08), 3);
        assert_eq!(get64(&buf_g14g, 0x18), 0xaa00);
        assert_eq!(get32(&buf_g14g, 0x4c), u32::MAX);
        assert_eq!(get32(&buf_g14g, 0x78), 128);

        let mut buf_g14x = [0u8; abi::RENDER_INFO_BYTES];
        encode_pb_info(&mut buf_g14x, &abi::RENDER_G14X, &info).unwrap();
        // G14X shifts info words >= 0x0c by +4.
        assert_eq!(get32(&buf_g14x, 0x08), 3);
        assert_eq!(get64(&buf_g14x, 0x1c), 0xaa00);
        assert_eq!(get32(&buf_g14x, 0x50), u32::MAX);
        assert_eq!(get32(&buf_g14x, 0x7c), 128);
    }

    #[test]
    fn vertex_g14g_and_g13_and_pr6079_samplers_and_mask() {
        let c = sample_common();
        let q = sample_queue(4);
        let r = sample_render();
        let att = Attachments::default();
        let vtx_state = 0xfa00_a000_0000;

        // G14G
        let p14 = sample_prep(GpuFamily::G14);
        let mut cmd = [0u8; 0x1000];
        let mut stream = [0u8; abi::VERTEX_STREAM_BYTES];
        encode_vertex(&mut cmd, &mut stream, &c, &q, vtx_state, &r, &p14, 0x400, 9, [0, 0], &att)
            .unwrap();
        assert_eq!(get32(&cmd, 0x00), 0);
        assert_eq!(get64(&cmd, 0x50), p14.scene.tpc);
        assert_eq!(get64(&cmd, 0xe0), p14.usc_base);
        // PR #6079 invariants: vertex unk_mask = u32::MAX and compute_sampler_max(5) = 6.
        assert_eq!(get32(&cmd, 0x544), u32::MAX);
        assert_eq!(get64(&cmd, 0x558), r.sampler_heap);
        assert_eq!(get32(&cmd, 0x560), 5);
        assert_eq!(get32(&cmd, 0x564), 6);
        assert_eq!(get32(&cmd, 0x570), 1); // sync_grow
        assert_eq!(get32(&cmd, 0x578), 1); // uses_scratch
        assert_eq!(get32(&cmd, 0x5a0), 1); // flush_stamps
        // StartVertex & FinalizeVertex point past TA state header (+4).
        assert_eq!(get64(&stream, 0x24), vtx_state + 4);
        let [_, _, _, fin] = p14.layout.vertex.stream();
        assert_eq!(get64(&stream, fin + 0x14), vtx_state + 4);
        assert_eq!(get32(&stream, fin + abi::FINALIZE_VERTEX_RECORD), abi::STREAM_END);

        // Zero samplers -> sampler_max == 0.
        let mut r0 = r;
        r0.sampler_heap = 0;
        r0.sampler_count = 0;
        cmd.fill(0);
        encode_vertex(&mut cmd, &mut stream, &c, &q, vtx_state, &r0, &p14, 0x400, 9, [0, 0], &att)
            .unwrap();
        assert_eq!(get32(&cmd, 0x560), 0);
        assert_eq!(get32(&cmd, 0x564), 0);

        // G13 single-cluster: core_mask, tiling_control, unk_f0 = 0x1c + align_up(5, 4) = 0x24.
        let mut p13 = sample_prep(GpuFamily::G13);
        cmd.fill(0);
        stream.fill(0);
        encode_vertex(&mut cmd, &mut stream, &c, &q, vtx_state, &r, &p13, 0x400, 9, [0, 0], &att)
            .unwrap();
        assert_eq!(get64(&cmd, 0x50), p13.scene.cluster_tilemaps);
        assert_eq!(get64(&cmd, 0x58), p13.scene.tpc);
        assert_eq!(get64(&cmd, 0x78), p13.scene.meta1 | (2u64 << 50));
        assert_eq!(get64(&cmd, 0x98), p13.scene.cluster_layermeta);
        assert_eq!(get32(&cmd, 0xa0), 0xffff);
        assert_eq!(get32(&cmd, 0xa4), 0x00ff);
        assert_eq!(get64(&cmd, 0xd0), p13.scene.meta2);
        assert_eq!(get64(&cmd, 0xd8), p13.scene.meta3);
        assert_eq!(get32(&cmd, 0xe0), p13.tiling_control);
        assert_eq!(get64(&cmd, 0x120), p13.scene.meta4 | 0x3000_0000_0000_0000);
        assert_eq!(get64(&cmd, 0x128), 0x1c + 8);
        assert_eq!(get64(&cmd, 0x118), p13.usc_base);
        assert_eq!(get32(&stream, 0x194), 1);

        // G13 multi-cluster: TILECTL_DISABLE_CLUSTERING cleared -> StartVertex + 0x194 == 0.
        p13.tiling_control = 0xa540;
        cmd.fill(0);
        stream.fill(0);
        encode_vertex(&mut cmd, &mut stream, &c, &q, vtx_state, &r, &p13, 0x400, 9, [0, 0], &att)
            .unwrap();
        assert_eq!(get32(&cmd, 0xe0), 0xa540);
        assert_eq!(get32(&stream, 0x194), 0);

        // Zero cluster pointers stay zero without OR'd flag bits.
        p13.scene.meta1 = 0;
        p13.scene.meta4 = 0;
        cmd.fill(0);
        encode_vertex(&mut cmd, &mut stream, &c, &q, vtx_state, &r, &p13, 0x400, 9, [0, 0], &att)
            .unwrap();
        assert_eq!(get64(&cmd, 0x78), 0);
        assert_eq!(get64(&cmd, 0x120), 0);
    }

    #[test]
    fn vertex_g14x_register_list_and_tail_shift() {
        let c = sample_common();
        let q = sample_queue(4);
        let r = sample_render();
        let p = sample_prep(GpuFamily::G14X);
        let att = Attachments::default();
        let mut cmd = [0u8; 0x1000];
        let mut stream = [0u8; abi::VERTEX_STREAM_BYTES];

        encode_vertex(
            &mut cmd,
            &mut stream,
            &c,
            &q,
            0xfa00_a000_0000,
            &r,
            &p,
            0x400,
            9,
            [0xaa, 0xbb],
            &att,
        )
        .unwrap();
        let list = p.layout.vertex.registers.unwrap();
        assert_eq!(get64(&stream, abi::START_REGISTERS), c.cmd_va + list as u64);
        assert_eq!(get64(&cmd, list + 0x700), c.cmd_va + list as u64);
        assert_eq!(get16(&cmd, list + 0x708), abi::G14X_VERTEX_REGISTERS.len() as u16);
        // PR #6079 invariants survive G14X tail relocation.
        assert_eq!(get32(&cmd, p.layout.vertex.at(0x544).unwrap()), u32::MAX);
        assert_eq!(get32(&cmd, p.layout.vertex.at(0x564).unwrap()), 6);
        // G14X register list carries unk_f0 = 0x1c + align_up(meta1_blocks=5, 4) = 0x24
        // and StartVertex +0x194 tracks TILECTL_DISABLE_CLUSTERING.
        let unk_f0_idx = abi::G14X_VERTEX_REGISTERS
            .iter()
            .position(|&reg| reg == 0x1c9a8)
            .unwrap();
        assert_eq!(get64(&cmd, list + unk_f0_idx * 12 + 4), 0x1c + 8);
        assert_eq!(get32(&stream, p.layout.vertex.start_at(0x194).unwrap()), 1);

        let mut p_mc = p;
        p_mc.tiling_control = 0x18_0340;
        stream.fill(0);
        encode_vertex(
            &mut cmd,
            &mut stream,
            &c,
            &q,
            0xfa00_a000_0000,
            &r,
            &p_mc,
            0x400,
            9,
            [0xaa, 0xbb],
            &att,
        )
        .unwrap();
        assert_eq!(get32(&stream, p_mc.layout.vertex.start_at(0x194).unwrap()), 0);
    }

    #[test]
    fn fragment_pr6136_statistics_offset_all_families() {
        let c = sample_common();
        let q = sample_queue(5);
        let r = sample_render();
        let att = Attachments::default();
        let frag_state = 0xfa00_b000_0000;

        for family in [GpuFamily::G13, GpuFamily::G14, GpuFamily::G14X] {
            let p = sample_prep(family);
            let mut cmd = [0u8; 0x1400];
            let mut stream = [0u8; abi::FRAGMENT_STREAM_BYTES];
            encode_fragment(
                &mut cmd,
                &mut stream,
                &c,
                &q,
                frag_state,
                &r,
                &p,
                [0x1111_0000, 0x1111_0008],
                &att,
            )
            .unwrap();

            let l = &p.layout.fragment;
            // PR #6136 invariant: BOTH StartFragment (+0x1c) and FinalizeFragment (+0x30)
            // MUST point to fragment_state + 8 on every Tier 3 family (G13, G14G, G14X).
            let sf_stats = l.start_at(0x1c).unwrap();
            let [first, _, _, fin] = l.stream();
            assert_eq!(get64(&stream, sf_stats), frag_state + 8);
            assert_eq!(get64(&stream, fin + 0x30), frag_state + 8);
            assert_eq!(
                get32(&stream, fin + abi::FINALIZE_FRAGMENT_RECORD),
                abi::STREAM_END
            );

            // PR #6079 invariant: sampler_max and unk_mask on all families.
            assert_eq!(get32(&cmd, l.at(0x8a8).unwrap()), u32::MAX);
            assert_eq!(get32(&cmd, l.at(0x8c4).unwrap()), 5);
            assert_eq!(get32(&cmd, l.at(0x8c8).unwrap()), 6);
            assert_eq!(get32(&cmd, l.at(0x904).unwrap()), 1); // flush_stamps

            // Redirected user timestamps -> Timestamp op +0x24 names va(0x948).
            let user_ts_va = c.cmd_va + l.at(0x948).unwrap() as u64;
            assert_eq!(get64(&stream, first + 0x24), user_ts_va);

            match family {
                GpuFamily::G13 => {
                    assert_eq!(get64(&cmd, 0xe0), r.depth.base);
                    assert_eq!(get32(&cmd, 0x3fc), r.stencil_clear | 0x400);
                    assert_eq!(get64(&cmd, 0x658), 0);
                }
                GpuFamily::G14 => {
                    assert_eq!(get64(&cmd, 0xe0), 0x404_0404);
                    assert_eq!(get64(&cmd, 0xf0), r.depth.base);
                    assert_eq!(get32(&cmd, 0x3fc), r.stencil_clear);
                    assert_eq!(get64(&cmd, 0x658), 0x404_0404);
                }
                GpuFamily::G14X => {
                    let list = l.registers.unwrap();
                    assert_eq!(get64(&stream, abi::START_REGISTERS), c.cmd_va + list as u64);
                    assert_eq!(get64(&cmd, list + 0x700), c.cmd_va + list as u64);
                    assert_eq!(
                        get16(&cmd, list + 0x708),
                        abi::G14X_FRAGMENT_REGISTERS.len() as u16
                    );
                    // StartFragment +0x2c names scene_va + 0x4c (0x3c + 0x10) on G14X.
                    assert_eq!(get64(&stream, l.start_at(0x2c).unwrap()), p.scene27_va + 0x4c);
                }
            }
        }
    }

    #[test]
    fn encode_rejects_short_buffers_and_bad_samples() {
        let c = sample_common();
        let q = sample_queue(1);
        let mut r = sample_render();
        let p = sample_prep(GpuFamily::G14);
        let att = Attachments::default();

        let mut short_cmd = [0u8; 0x100];
        let mut stream = [0u8; abi::FRAGMENT_STREAM_BYTES];
        assert_eq!(
            encode_vertex(&mut short_cmd, &mut stream, &c, &q, 0, &r, &p, 0, 0, [0, 0], &att),
            Err(EncodeError::BufferTooSmall)
        );
        assert_eq!(
            encode_fragment(&mut short_cmd, &mut stream, &c, &q, 0, &r, &p, [0, 0], &att),
            Err(EncodeError::BufferTooSmall)
        );

        let mut cmd = [0u8; 0x1400];
        r.samples = 8;
        assert_eq!(
            encode_vertex(&mut cmd, &mut stream, &c, &q, 0, &r, &p, 0, 0, [0, 0], &att),
            Err(EncodeError::InvalidInput)
        );
        assert_eq!(
            encode_fragment(&mut cmd, &mut stream, &c, &q, 0, &r, &p, [0, 0], &att),
            Err(EncodeError::InvalidInput)
        );
    }

    #[test]
    fn partial_zls_preserves_attached_planes_across_all_families() {
        const Z_COMP: u64 = ZLS_Z_COMPRESS_LOAD | ZLS_Z_COMPRESS_STORE;
        const S_COMP: u64 = ZLS_S_COMPRESS_LOAD | ZLS_S_COMPRESS_STORE;
        const Z_XFER: u64 = ZLS_Z_LOAD | ZLS_Z_STORE;
        const S_XFER: u64 = ZLS_S_LOAD | ZLS_S_STORE;
        const Z_TILE: u64 = (1 << 1) | (1 << 5);
        const S_TILE: u64 = (1 << 3) | (1 << 7);
        const Z_D16: u64 = 2 << 25;

        let c = sample_common();
        let q = sample_queue(5);
        let att = Attachments::default();
        let mut cmd = [0u8; 0x1400];
        let mut stream = [0u8; abi::FRAGMENT_STREAM_BYTES];

        let cases = [
            // CLEAR + DONT_CARE uncompressed D16 + stencil: JP3 forces load+store, clears comp.
            (Z_TILE | S_TILE | Z_D16, 0x30_0000, 0, 0x32_0000, 0,
             Z_TILE | S_TILE | Z_D16 | Z_XFER | S_XFER),
            // CLEAR + DONT_CARE compressed D32 + compressed stencil: bit 4 (not bit 3) set.
            (0, 0x30_0000, 0x31_0000, 0x32_0000, 0x33_0000,
             Z_XFER | Z_COMP | S_XFER | S_COMP),
            // Stale compress bits with zero compression_base are cleared in JP3.
            (Z_COMP | S_COMP, 0x30_0000, 0, 0x32_0000, 0, Z_XFER | S_XFER),
            // Absent depth plane must not force any depth bits.
            (0, 0, 0, 0x32_0000, 0x33_0000, S_XFER | S_COMP),
            // Absent stencil plane must not force any stencil bits.
            (Z_TILE, 0x30_0000, 0, 0, 0, Z_TILE | Z_XFER),
            // Neither plane attached: JP3 leaves zls_control untouched.
            (0, 0, 0, 0, 0, 0),
        ];

        for family in [GpuFamily::G13, GpuFamily::G14, GpuFamily::G14X] {
            let p = sample_prep(family);
            let l = &p.layout.fragment;
            for &(zls, db, dcb, sb, scb, want_jp3) in &cases {
                let mut r = sample_render();
                r.zls_control = zls;
                r.depth.base = db;
                r.depth.compression_base = dcb;
                r.stencil.base = sb;
                r.stencil.compression_base = scb;
                cmd.fill(0);
                stream.fill(0);
                encode_fragment(
                    &mut cmd, &mut stream, &c, &q, 0xfa00_b000_0000, &r, &p, [0, 0], &att,
                )
                .unwrap();

                match l.registers {
                    None => assert_eq!(get64(&cmd, 0xd8), zls),
                    Some(list) => {
                        let idx = abi::G14X_FRAGMENT_REGISTERS
                            .iter()
                            .position(|&reg| reg == 0x15319)
                            .unwrap();
                        assert_eq!(get64(&cmd, list + idx * 12 + 4), zls);
                    }
                }
                assert_eq!(get64(&cmd, l.at(0x650).unwrap()), want_jp3);
            }
        }
    }
}
