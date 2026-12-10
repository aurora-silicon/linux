// SPDX-License-Identifier: GPL-2.0-only

//! Wire-exact firmware command encoders for SKSM (HAL200/HAL300) and
//! Classic 27.2 (M3/M4) compute and render (TA + Fragment) submissions.

use crate::abi::{put_u16, put_u32, put_u64};
use core::sync::atomic::{AtomicU32, Ordering};
use kernel::error::{
    code::{EINVAL, ENOSPC},
    Result,
};
use kernel::uapi;

const COMPACT_USER_BASE: u64 = 0x10_0000_0000;

#[inline]
const fn compact_va(va: u64) -> u64 {
    if va >= COMPACT_USER_BASE {
        va - COMPACT_USER_BASE
    } else {
        va
    }
}

struct RegWriter<'a> {
    buf: &'a mut [u8],
    base: usize,
    count: u32,
}

impl<'a> RegWriter<'a> {
    fn new(buf: &'a mut [u8], base: usize) -> Self {
        Self {
            buf,
            base,
            count: 0,
        }
    }

    #[inline]
    fn push(&mut self, reg: u32, val: u64) {
        let off = self.base + (self.count as usize) * 12;
        put_u32(self.buf, off, reg);
        put_u64(self.buf, off + 4, val);
        self.count += 1;
    }
}

#[derive(Default)]
pub(crate) struct ComputeEncodeParams {
    pub(crate) desc_low_va: u64,
    pub(crate) desc_fw_va: u64,
    pub(crate) seq_fw_va: u64,
    pub(crate) qinfo_fw_va: u64,
    pub(crate) notifier_fw_va: u64,
    pub(crate) fw_stamp_va: u64,
    pub(crate) stats_fw_va: u64,
    pub(crate) descriptor_fw_va: u64,
    pub(crate) counter_fw_va: u64,
    pub(crate) its_fw_va: u64,
    pub(crate) aux_fw_va: u64,
    pub(crate) aux_gva: u64,
    pub(crate) context_store_gva: u64,
    pub(crate) pool_state_gva: u64,
    pub(crate) page_list_gva: u64,
    pub(crate) cdm_base_va: u64,
    pub(crate) cdm_end_va: u64,
    pub(crate) sampler_heap_va: u64,
    pub(crate) sampler_count: u32,
    pub(crate) usc_exec_base: u64,
    pub(crate) preempt_va: u64,
    pub(crate) stamp_va: u64,
    pub(crate) ts_start_va: u64,
    pub(crate) ts_end_va: u64,
    pub(crate) context_id: u32,
    pub(crate) stamp_val: u32,
    pub(crate) event_slot: u32,
    pub(crate) uma_slot: u32,
    pub(crate) compute_index: u32,
    pub(crate) is_g15s: bool,
}

/// Initialize a Classic 27.2 (26B123) scheduling context (0x38 bytes).
pub(crate) fn encode_classic_sched_ctx(dst: &mut [u8]) {
    dst[..0x38].fill(0);
    dst[0x00] = 0xff;
    dst[0x01] = 0xff;
    dst[0x05] = 0x01;
    dst[0x26] = 0x02;
    dst[0x33] = 0xff;
}

/// Initialize a Classic 27.2 engine notifier record (0x118 bytes).
pub(crate) fn encode_classic_notifier(dst: &mut [u8], threshold_va: u64, context: u32) {
    dst[..0x118].fill(0);
    put_u64(dst, 0x00, threshold_va);
    put_u32(dst, 0x10, 0x50);
    put_u32(dst, 0x24, context);
    dst[0xa8..0xb0].fill(0xff);
    put_u32(dst, 0x114, 1);
}

/// Initialize a Classic 27.2 (26B123 G16G or G15S) QueueInfo object (0x24c0 bytes).
pub(crate) fn encode_classic_qinfo(
    dst: &mut [u8],
    is_g15s: bool,
    qstate_va: u64,
    ring_va: u64,
    job_list_va: u64,
    qinfo_va: u64,
    sched_ctx_va: u64,
) {
    dst[..0x24c0].fill(0);
    let header: u64 = if is_g15s { 0x88 } else { 0x80 };
    put_u64(dst, 0x00, qstate_va);
    put_u64(dst, 0x08, ring_va);
    put_u64(dst, 0x10, job_list_va);
    put_u64(dst, 0x18, qinfo_va + header);
    put_u32(dst, 0x2c, u32::MAX);
    put_u32(dst, 0x30, 2);
    put_u32(dst, 0x34, 2);
    put_u64(dst, 0x38, 0xffff_0000_0000_0000);
    put_u32(dst, 0x44, 2);
    put_u32(dst, 0x48, u32::MAX);
    put_u64(dst, 0x78, sched_ctx_va);
    if is_g15s {
        put_u64(dst, 0x80, 4);
    }
}

/// Initialize a Classic 27.2 (26B123 G16G or G15S) PB manager record (0xc0 bytes).
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_classic_pb_manager(
    dst: &mut [u8],
    is_g15s: bool,
    param_id: u32,
    pages_fw: u64,
    pages_gpu: u64,
    blocks_fw: u64,
    ring_fw: u64,
    count_fw: u64,
    heap_blocks: u32,
) {
    dst[..0xc0].fill(0);
    let blocks = heap_blocks.clamp(1, 2048);
    let pages = blocks * 4;
    if is_g15s {
        put_u32(dst, 0x08, param_id);
        put_u64(dst, 0x1c, pages_fw);
        put_u64(dst, 0x24, pages_gpu);
        put_u32(dst, 0x2c, 0x8000);
        put_u32(dst, 0x30, pages);
        put_u32(dst, 0x34, 4096);
        put_u32(dst, 0x38, blocks);
        put_u64(dst, 0x40, blocks_fw);
        put_u64(dst, 0x48, ring_fw);
        put_u32(dst, 0x50, pages - 1);
        put_u32(dst, 0x54, 0x20000);
        put_u64(dst, 0x60, count_fw);
        put_u32(dst, 0x78, pages);
        put_u32(dst, 0x7c, pages);
    } else {
        put_u32(dst, 0x0c, param_id);
        put_u32(dst, 0x10, param_id);
        put_u64(dst, 0x20, pages_fw);
        put_u64(dst, 0x28, pages_gpu);
        put_u32(dst, 0x30, 0x8000);
        put_u32(dst, 0x34, pages);
        put_u32(dst, 0x38, 4096);
        put_u32(dst, 0x3c, blocks);
        put_u64(dst, 0x44, blocks_fw);
        put_u64(dst, 0x4c, ring_fw);
        put_u32(dst, 0x54, pages - 1);
        put_u32(dst, 0x58, 0x20000);
        put_u64(dst, 0x64, count_fw);
        put_u32(dst, 0x7c, pages);
        put_u32(dst, 0x80, pages);
    }
}

/// Encode a Classic 27.2 InitBM record (0x20 bytes).
pub(crate) fn encode_classic_initbm(
    dst: &mut [u8],
    ctx: u32,
    param_id: u32,
    pb_mgr: u64,
    target: u32,
) {
    dst[..0x20].fill(0);
    put_u32(dst, 0x00, 6);
    put_u32(dst, 0x04, ctx);
    put_u32(dst, 0x08, param_id);
    put_u64(dst, 0x14, pb_mgr);
    put_u32(dst, 0x1c, target);
}

/// Encode a Classic 27.2 Barrier record (0x40 bytes).
pub(crate) fn encode_classic_barrier(
    dst: &mut [u8],
    stamp_va: u64,
    wait: u32,
    event: u32,
    own: u32,
    hold: bool,
) {
    dst[..0x40].fill(0);
    put_u32(dst, 0x00, 4);
    put_u64(dst, 0x04, stamp_va);
    put_u64(dst, 0x0c, stamp_va);
    put_u32(dst, 0x14, wait);
    put_u32(dst, 0x20, event);
    put_u32(dst, 0x24, own);
    put_u32(dst, 0x3c, u32::from(hold));
}

/* =========================================================================
 * Wire-Exact SKSM Compute Encoders (G17P HAL200 & M5 HAL300)
 * ========================================================================= */

pub(crate) const SKSM_ITEM_RING_ENTRIES: u32 = 0x500;
pub(crate) const SKSM_COMPUTE_QOS_CLASS: u8 = 0x08;
pub(crate) const SKSM_G17P_COMPUTE_BLOCKS: usize = 21;

const SKSM_COMP_PRED_ID: u32 = 0x0100_01d7;
const SKSM_COMP_CURR_ID: u32 = 0x0200_01dc;
const SKSM_COMP_OBJ_IDS: u64 = ((SKSM_COMP_PRED_ID as u64) << 32) | (SKSM_COMP_CURR_ID as u64);

pub(crate) struct SksmComputeArgs {
    pub(crate) desc_low_va: u64,
    pub(crate) preempt_gva: u64,
    pub(crate) operand_gva: u64,
    pub(crate) usage_gva: u64,
    pub(crate) usage_fw_va: u64,
    pub(crate) cdm_base_va: u64,
    pub(crate) cdm_end_va: u64,
    pub(crate) sampler_heap_va: u64,
    pub(crate) sampler_count: u32,
    pub(crate) usc_exec_base: u64,
    pub(crate) work_state_va: u64,
    pub(crate) work_state_word: u32,
    pub(crate) free_list_slot: u32,
    pub(crate) free_list_control_va: u64,
    pub(crate) stamp_va: u64,
    pub(crate) aux_stamp_va: u64,
    pub(crate) status_va: [u64; 2],
    pub(crate) ts_start_va: u64,
    pub(crate) ts_end_va: u64,
    pub(crate) qid: u32,
    pub(crate) context_id: u32,
    /// The context's allocation generation (`Vm::asid_generation`).
    pub(crate) context_generation: u8,
    pub(crate) kick_ts: u64,
    pub(crate) kick_count: u32,
    /// M5: the kick's implicit parent takes the pipelined class (2), which the descriptor's
    /// auxiliary control (`0x0a731`) carries too (stock `g17/fw/m5/compute.rs:166-180`
    /// `kick_tuple`).
    pub(crate) parent_pipelined: bool,
    pub(crate) stamp_val: u32,
    pub(crate) num_clusters: u32,
    pub(crate) matrix_ops: bool,
    /// M5: resource-control word (`0x0d4a1`), the plan's resource flags.
    pub(crate) resource_control: u64,
    /// M5: first resource-policy word (`0x0a599`), the plan's pressure over `0x0040_0020`.
    pub(crate) resource_policy: u64,
    /// M5: the board takes the G17D host encodings (`M5Board::g17d_forms`).
    pub(crate) g17d: bool,
    /// M5: the board runs the common 26A428 interface, whose forms are the J813's (stock
    /// `Board::j813_forms`).
    pub(crate) common26: bool,
}

/// Encode wire-exact G17P HAL200 (26A428) ComputeDescriptor (0x1000-byte prefix).
pub(crate) fn encode_sksm_compute_g17p(d: &mut [u8], a: &SksmComputeArgs) {
    d[..0x1000].fill(0);
    let key = (u64::from(a.context_id) << 8) | u64::from(a.work_state_word & 0x3f);
    let pre = a.preempt_gva;
    let op = a.operand_gva;

    put_u32(d, 0x000, 3);
    put_u32(d, 0x00c, a.context_id);
    put_u64(d, 0x010, a.work_state_va);
    put_u16(d, 0x018, 39);
    put_u16(d, 0x01a, 40);
    put_u16(d, 0x01c, 40);
    put_u16(d, 0x01e, 41);

    let n_main = {
        let mut rw = RegWriter::new(d, 0x040);
        rw.push(0x1a510, pre);
        rw.push(0x1a420, a.cdm_base_va);
        rw.push(0x1a4d0, pre + 0x1480);
        rw.push(0x1a4d8, pre + 0x1488);
        rw.push(0x1a4e0, pre + 0x1490);
        rw.push(0x1a4e8, pre + 0x1498);
        rw.push(0x10071, a.usc_exec_base);
        rw.push(0x11841, 0);
        rw.push(0x11849, 0);
        rw.push(0x11f81, 0);
        rw.push(0x1a440, 0x1_5402_4201);
        rw.push(0x1a458, 0x10c0_8860);
        rw.push(0x101d9, 0x1c);
        rw.push(0x1a089, 0);
        rw.push(0x1a091, 0);
        rw.push(0x1a059, 0);
        rw.push(0x1a061, 0);
        rw.push(0x1a0b9, 0);
        rw.push(0x1a0c1, 0);
        rw.push(0x101d1, 0);
        rw.push(0x0d479, 0);
        rw.push(0x1a0e9, 8);
        rw.push(0x1a141, 0);
        rw.push(0x107a1, 0x00ff_0000);
        rw.push(0x0a599, 0x0060_0040_0020);
        rw.push(0x0d411, 0x0002_0000_0001);
        rw.push(0x1a540, SKSM_COMP_OBJ_IDS);
        rw.push(0x014a9, SKSM_COMP_OBJ_IDS);
        rw.push(0x0a351, SKSM_COMP_OBJ_IDS);
        rw.push(0x10201, key);
        rw.push(0x10428, key);
        rw.push(0x14028, u64::from(a.free_list_slot));
        rw.push(0x14070, a.usage_gva | 1);
        /* ONE_BY_SIX (A18 Pro / Neo) operand-state offsets */
        rw.push(0x10229, op + 0x12800);
        rw.push(0x140a8, op + 0x13000);
        rw.push(0x10099, op + 0x9405);
        rw.push(0x10091, op + 0x12400);
        rw.push(0x0a5c1, op + 0x0005);
        rw.push(0x0a5c9, op + 0x9000);
        rw.push(0x1a440, 0x1_5402_4209);
        rw.push(0x0a599, 0x0060_0040_0020);
        rw.count
    };
    put_u64(d, 0x040 + 0x700, a.desc_low_va + 0x040);
    put_u32(d, 0x040 + 0x708, ((n_main * 12) << 16) | n_main);

    let n_alt = {
        let mut rw = RegWriter::new(d, 0x760);
        rw.push(0x10099, op + 0x0005);
        rw.push(0x10091, op + 0x9000);
        rw.push(0x0a5c1, op + 0x9405);
        rw.push(0x0a5c9, op + 0x12400);
        rw.count
    };
    put_u64(d, 0x760 + 0x700, a.desc_low_va + 0x760);
    put_u32(d, 0x760 + 0x708, ((n_alt * 12) << 16) | n_alt);

    put_u64(d, 0xed8, pre);
    put_u64(d, 0xee0, a.cdm_end_va);
    put_u64(d, 0xf08, 0x1_5402_4201);
    put_u32(d, 0xf20, SKSM_COMP_PRED_ID);
    put_u32(d, 0xf28, u32::MAX);
    put_u64(d, 0xf2c, a.sampler_heap_va);
    put_u32(d, 0xf34, a.sampler_count);
    put_u32(
        d,
        0xf38,
        if a.sampler_count == 0 {
            0
        } else {
            a.sampler_count.saturating_add(1)
        },
    );
    put_u64(d, 0xf40, a.stamp_va);
    put_u64(d, 0xf48, a.aux_stamp_va);
    put_u32(d, 0xf50, a.stamp_val);
    put_u32(d, 0xf54, a.qid);
    put_u64(d, 0xf60, a.kick_ts);
    put_u64(d, 0xf68, u64::from(SKSM_COMP_CURR_ID));
    put_u32(d, 0xf70, a.kick_count);
    put_u64(d, 0xf7c, a.status_va[0]);
    put_u64(d, 0xf84, a.status_va[1]);
    put_u64(d, 0xf8c, a.ts_start_va);
    put_u64(d, 0xf94, a.ts_end_va);
    put_u16(d, 0xfb0, 0x1a);
    put_u64(d, 0xfb2, a.free_list_control_va);
    put_u32(d, 0xfba, 0xe0a0_0001);
    d[0xfc5] = 0x9f;
    put_u64(d, 0xfcb, a.usage_fw_va);
    d[0xfd3] = a.context_generation;
}

/// Encode wire-exact M5 HAL300 ComputeDescriptor (0x1000-byte prefix).
pub(crate) fn encode_sksm_compute_m5(d: &mut [u8], a: &SksmComputeArgs) {
    d[..0x1000].fill(0);
    let key = (u64::from(a.context_id) << 8) | u64::from(a.work_state_word & 0x3f);
    let pre = a.preempt_gva;
    let op = a.operand_gva;
    /* The board's operand state (stock `OperandState`): one bank of 0x1800 bytes per core slot,
     * then the per-cluster tails. */
    let operand = crate::chip::m5_operand(a.num_clusters);
    let region: u64 = operand.bank;
    let aux_off: u64 = operand.tail;
    /* The J813 forms' dispatch base is the normal one (stock `J813_TUPLE`), the others' the
     * qualified one; above four clusters it carries the topology term. */
    let dispatch: u64 = match (a.common26, a.num_clusters > 4) {
        (true, _) => 0x14c0_8a60,
        (false, true) => 0x10c0_88fc,
        (false, false) => 0x10c0_8860,
    };

    let m5_ordinal = a.kick_count.wrapping_add(1);
    let pred_id = if a.kick_count == 0 {
        1u32
    } else {
        a.kick_count
    };
    let curr_id = if m5_ordinal == 0 { 1u32 } else { m5_ordinal };
    /* The G17D forms (stock g17/fw/m5/compute.rs:160-178 `kick_tuple`, `QUALIFIED_TUPLE`; with
     * them its kicks complete, with J714's they never do): the preemption state at +0x1480 and
     * an auxiliary control of 0; a single compute channel's identity 1/1, a submit sequence of 0
     * and the queue's own count of earlier compute kicks as the completion ordinal (g17/queue/
     * compute.rs:3376-3422). */
    let (obj_ids, pred_id, curr_id, submit_seq, ordinal, preempt_state, aux_control) = if a.g17d {
        (
            0x0000_0001_0000_0001u64,
            1,
            1,
            0,
            a.kick_count,
            0x1480u64,
            0,
        )
    } else if a.common26 {
        /* The J813 forms (stock g17/fw/m5/compute.rs:73-90, 152-176 `counted_forms`,
         * `J813_TUPLE`; g17/queue/compute.rs:3376-3415): a single compute channel's identity
         * 1/1, the queue's ordinal one-based as the submit sequence and its count of earlier
         * compute kicks as the completion ordinal, the preemption state at +0x1480 and an
         * auxiliary control of 0. */
        (
            0x0000_0001_0000_0001u64,
            1,
            1,
            u64::from(a.kick_count) + 1,
            a.kick_count,
            0x1480u64,
            0,
        )
    } else {
        (
            (u64::from(pred_id) << 32) | u64::from(curr_id),
            pred_id,
            curr_id,
            u64::from(m5_ordinal),
            m5_ordinal,
            0x1b80,
            u64::from(a.parent_pipelined),
        )
    };

    let ckpt_add: u16 = if a.matrix_ops { 2 } else { 0 };
    put_u32(d, 0x000, 3);
    put_u64(d, 0x004, submit_seq);
    put_u32(d, 0x00c, a.context_id);
    put_u64(d, 0x010, a.work_state_va);
    put_u16(d, 0x018, 37 + ckpt_add);
    put_u16(d, 0x01a, 39 + ckpt_add);
    put_u16(d, 0x01c, 39 + ckpt_add);
    put_u16(d, 0x01e, 40 + ckpt_add);

    let n_main = {
        let mut rw = RegWriter::new(d, 0x040);
        if a.matrix_ops {
            rw.push(0x17f1, 1);
        }
        rw.push(0x1a510, pre);
        rw.push(0x1a420, a.cdm_base_va);
        rw.push(0x1a4d0, pre + preempt_state);
        rw.push(0x1a4d8, pre + preempt_state + 8);
        rw.push(0x1a4e0, pre + preempt_state + 16);
        rw.push(0x1a4e8, pre + preempt_state + 24);
        rw.push(0x1a440, 0x1_5402_4201);
        rw.push(0x0d4a1, a.resource_control);
        rw.push(0x0d411, 0x0002_0000_0001);
        rw.push(0x0a599, a.resource_policy);
        rw.push(0x1a458, dispatch);
        rw.push(0x101d9, 0x1c);
        rw.push(0x1a089, 0);
        rw.push(0x1a091, 0);
        rw.push(0x1a059, 0);
        rw.push(0x1a061, 0);
        rw.push(0x1a0b9, 0);
        rw.push(0x1a0c1, 0);
        rw.push(0x101d1, 0);
        rw.push(0x0d479, 0);
        rw.push(0x1a0e9, 8);
        rw.push(0x1a141, 0);
        rw.push(0x107a1, 0x00ff_0000 | (u64::from(a.matrix_ops) << 25));
        rw.push(0x1a540, obj_ids);
        rw.push(0x014a9, obj_ids);
        rw.push(0x0a351, obj_ids);
        rw.push(0x0a731, aux_control);
        rw.push(0x10201, key);
        rw.push(0x10428, key);
        rw.push(0x14028, u64::from(a.free_list_slot));
        rw.push(0x14070, a.usage_gva | 1);
        rw.push(0x10229, op + region * 2 + 0x800);
        rw.push(0x140a8, op + aux_off);
        if a.matrix_ops {
            rw.push(0x17e9, 1);
        }
        rw.push(0x10099, op + region + 0x405);
        rw.push(0x10091, op + region * 2 + 0x400);
        rw.push(0x0a5c1, op + 5);
        rw.push(0x0a5c9, op + region);
        rw.push(0x0a731, 0);
        rw.push(0x1a440, 0x1_5402_4209);
        rw.push(0x0a599, 0x0060_0040_0020);
        rw.count
    };
    put_u64(d, 0x040 + 0x700, a.desc_low_va + 0x040);
    put_u32(d, 0x040 + 0x708, n_main);

    let n_alt = {
        let mut rw = RegWriter::new(d, 0x760);
        rw.push(0x10099, op + 5);
        rw.push(0x10091, op + region);
        rw.push(0x0a5c1, op + region + 0x405);
        rw.push(0x0a5c9, op + region * 2 + 0x400);
        rw.count
    };
    put_u64(d, 0x760 + 0x700, a.desc_low_va + 0x760);
    put_u32(d, 0x760 + 0x708, n_alt);

    put_u64(d, 0xed8, pre);
    put_u64(d, 0xee0, a.cdm_end_va);
    put_u64(d, 0xf08, 0x1_5402_4201);
    put_u32(d, 0xf20, pred_id);
    put_u32(d, 0xf28, u32::MAX);
    put_u64(d, 0xf40, a.stamp_va);
    put_u64(d, 0xf48, a.aux_stamp_va);
    put_u32(d, 0xf50, a.stamp_val);
    put_u32(d, 0xf54, a.qid);
    put_u64(d, 0xf60, a.kick_ts);
    put_u64(d, 0xf68, u64::from(curr_id));
    put_u32(d, 0xf70, ordinal);
    put_u64(d, 0xf7c, a.status_va[0]);
    put_u64(d, 0xf84, a.status_va[1]);
    put_u64(d, 0xf8c, a.ts_start_va);
    put_u64(d, 0xf94, a.ts_end_va);

    /* M5 tail from +0xfac: the shared control and its enable byte, the event metadata, the usage
     * object and the completion identity. The common 26A428 firmware reads them six bytes later,
     * and its forms carry the J813's metadata and identity (stock g17/fw/m5/compute.rs:80-88
     * `completion_forms`, :524-537 `COMMON26_TAIL_INSERT`, :716-727). */
    let (t, metadata, identity) = if a.common26 {
        (
            6,
            [0, 0, 0x55, 0x01, 0, 0, 0, 0, 0, 0, 0x85, 0, 0, 0, 0, 0],
            0x0400_0000_0000_0002,
        )
    } else {
        (0, [0; 16], 1)
    };
    put_u64(d, 0xfac + t, a.free_list_control_va);
    d[0xfb4 + t] = u8::from(a.free_list_control_va != 0);
    d[0xfb5 + t..0xfc5 + t].copy_from_slice(&metadata);
    put_u64(d, 0xfc5 + t, a.usage_fw_va);
    put_u64(d, 0xfcd + t, identity);
}

/// Bytes of a HAL400 compute command (stock `G18_COMPUTE_COMMAND_BYTES`, g18/fw/compute.rs:16).
pub(crate) const HAL400_COMPUTE_BYTES: usize = 0x1020;

/// The HAL400 compute command's control word (`0x1a440`, and `+0xf08`) for stock's inputs: no
/// CS mode, `a10aac` 1, `a6d0` 1, `d540` 0 (g18/fw/compute.rs:283-313).
const HAL400_COMPUTE_CONTROL: u64 = 0x1_5402_4231;

/// Encode the HAL400 compute command (`HAL400_COMPUTE_BYTES`) of a dispatch, as stock encodes
/// one without a resource plan (`encode_g18_compute_command`, g18/fw/compute.rs:163-236, 264-446):
/// its inputs as `prepare_application_compute_attempt` and `G18ComputeMemory::prepare` set them
/// with the default knobs (g18/initdata/application_compute.rs:48-73, 486-507;
/// g18/runtime/compute.rs:206-244). Those are the SMA pair (16, 6), no SMA units, the native
/// `d514` (0xffffffff), the first `0xa731` 0, the preemption pointers at +0x1b80 of the
/// preemption object and the buffer compute mode (`0x10c08860`). The channel at `operand_gva`
/// holds the board's two operand banks (`operand`, its `M5Board::operand`), each padded by 64
/// bytes a cluster to 1 KiB, then the control block (stock `G18ComputeChannelLayout`,
/// g18/fw/compute_memory.rs:30-63).
pub(crate) fn encode_sksm_compute_hal400(
    d: &mut [u8],
    a: &SksmComputeArgs,
    operand: crate::chip::M5Operand,
) {
    d[..HAL400_COMPUTE_BYTES].fill(0);
    let bank_bytes = (operand.bank + u64::from(a.num_clusters) * 64 + 0x3ff) & !0x3ff;
    let pre = a.preempt_gva;
    let key = (u64::from(a.context_id) << 8) | u64::from(a.work_state_word & 0x3f);
    let identity = 0x0000_0001_0000_0001u64;
    let first = (a.operand_gva + bank_bytes) & 0x7ff_ffff_fc00;
    let second = a.operand_gva & 0x7ff_ffff_fc00;
    let control = a.operand_gva + bank_bytes * 2;

    put_u32(d, 0x000, 3);
    put_u64(d, 0x004, u64::from(a.kick_count) + 1);
    put_u32(d, 0x00c, a.context_id);
    put_u64(d, 0x010, a.work_state_va);

    let main = {
        let mut rw = RegWriter::new(d, 0x040);
        rw.push(0x1a510, pre);
        rw.push(0x1a420, a.cdm_base_va);
        rw.push(0x1a4d0, pre + 0x1b80);
        rw.push(0x1a4d8, pre + 0x1b88);
        rw.push(0x1a4e0, pre + 0x1b90);
        rw.push(0x1a4e8, pre + 0x1b98);
        rw.push(0x1a440, HAL400_COMPUTE_CONTROL);
        rw.push(0x0a5e1, 16 | (6 << 16));
        rw.push(0x1a458, 0x10c0_8860);
        rw.push(0x101d9, 0x1c);
        rw.push(0x0a111, 0xffff_0000_0000);
        rw.push(0x0a131, 0x70_0000_0000);
        rw.push(0x0a151, 0x71_0000_0000);
        for reg in [
            0x1a079, 0x1a081, 0x1a049, 0x1a051, 0x1a0a9, 0x1a0b1, 0x101d1,
        ] {
            rw.push(reg, 0);
        }
        rw.push(0x1a0d9, 8);
        rw.push(0x1a109, 1);
        rw.push(0x107a1, 0x00ff_0000);
        rw.push(0x1a540, identity);
        rw.push(0x11209, identity);
        rw.push(0x0a351, identity);
        rw.push(0x0a731, 0);
        rw.push(0x10201, key);
        rw.push(0x10428, key);
        rw.push(0x10241, i64::from(a.free_list_slot as i32) as u64);
        rw.push(0x0a611, 0);
        rw.push(0x10229, (control & 0x7ff_ffff_ffc0) | (1 << 60));
        rw.push(0x10099, first | 5);
        rw.push(0x10091, first + operand.bank);
        rw.push(0x0a5c1, second | 5);
        rw.push(0x0a5c9, second + operand.bank);
        let main = rw.count;
        rw.push(0x0a731, 0);
        rw.push(0x1a440, HAL400_COMPUTE_CONTROL | 8);
        put_u16(d, 0x018, main as u16);
        main
    };
    let total = main + 2;
    put_u16(d, 0x01a, total as u16);
    put_u16(d, 0x01c, total as u16);
    put_u64(d, 0x040 + 0x700, a.desc_low_va + 0x040);
    put_u16(d, 0x040 + 0x708, total as u16);

    let secondary = {
        let mut rw = RegWriter::new(d, 0x760);
        rw.push(0x10099, second | 5);
        rw.push(0x10091, second + operand.bank);
        rw.push(0x0a5c1, first | 5);
        rw.push(0x0a5c9, first + operand.bank);
        rw.count
    };
    put_u64(d, 0x760 + 0x700, a.desc_low_va + 0x760);
    put_u16(d, 0x760 + 0x708, secondary as u16);

    put_u64(d, 0xed8, pre);
    put_u64(d, 0xee0, a.cdm_end_va);
    put_u64(d, 0xf08, HAL400_COMPUTE_CONTROL);
    put_u32(d, 0xf20, 1);
    put_u32(d, 0xf28, u32::MAX);
    put_u64(d, 0xf40, a.stamp_va);
    put_u64(d, 0xf48, a.aux_stamp_va);
    put_u32(d, 0xf50, a.stamp_val);
    put_u32(d, 0xf54, a.qid);
    /* The kick's queue timestamp, as stock names it: its completion of the stamp is the entry's
     * stamp, `stamp >> 8` with 256 entries from base 1 (g18/fw/compute.rs:141-157). */
    put_u64(d, 0xf60, a.kick_ts);
    put_u64(d, 0xf68, 1);
    put_u64(d, 0xf7c, a.ts_start_va);
    put_u64(d, 0xf84, a.ts_end_va);
    put_u64(d, 0xfac, a.free_list_control_va);
    put_u64(d, 0x1006, 0x00ff_0000);
}

/// Encode 0x200-byte SKSM KickEntry for a compute submission.
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_sksm_kick_entry(
    dst: &mut [u8],
    qid: u32,
    prio: u8,
    ts: u64,
    parent_ts: u64,
    parent_pipelined: bool,
    extra_deps: &[(u32, u64, u64)],
    desc_fw_va: u64,
    desc_low_va: u64,
    queue_va: u64,
    qos_slot: u32,
    context_id: u32,
    is_m5: bool,
    g17d: bool,
    common26: bool,
    matrix_ops: bool,
    hal400: bool,
) {
    dst[..0x200].fill(0);
    let mut header = (ts << 2) | (u64::from(qid) << 42) | ((u64::from(prio)) << 59);
    if is_m5 && matrix_ops {
        header |= 1u64 << 63;
    }
    put_u64(dst, 0x000, header);
    put_u64(dst, 0x010, desc_fw_va);
    put_u64(dst, 0x018, queue_va);

    let mut dep_count: u32 = 0;
    let mut dep_types: u64 = 0;
    for &(dep_qid, dep_ts, m5_class) in extra_deps.iter().take(30) {
        put_u64(
            dst,
            0x028 + (dep_count as usize) * 8,
            dep_ts | (u64::from(dep_qid) << 40),
        );
        if is_m5 {
            dep_types |= (m5_class & 3) << (dep_count * 2);
        }
        dep_count += 1;
    }
    /* Implicit same-queue parent always last. On M5 it holds the kick until the parent has
     * completed (class 1), or pipelines it (class 2) when nothing of the queue is left to hold for
     * (stock `g17/fw/m5/compute.rs:54-60` `parent_dependency`). */
    put_u64(
        dst,
        0x028 + (dep_count as usize) * 8,
        parent_ts | (u64::from(qid) << 40),
    );
    if is_m5 {
        /* With the G17D and J813 forms the implicit parent always takes the completion class
         * (stock g17/fw/m5/compute.rs:54-78 `parent_dependency`, `counted_forms`). */
        let ptype: u64 = if parent_pipelined && !g17d && !common26 {
            2
        } else {
            1
        };
        dep_types |= ptype << (dep_count * 2);
    }
    dep_count += 1;

    let dep_mask = (1u64 << dep_count) - 1;
    let dep_ctrl = dep_mask
        | (u64::from(qos_slot) << 32)
        | (u64::from(SKSM_COMPUTE_QOS_CLASS) << 40)
        | (0xffffu64 << 48);
    put_u64(dst, 0x020, dep_ctrl);

    if is_m5 && common26 && !hal400 {
        /* The J813 forms: event 64 + the context, without the gate (stock
         * g17/fw/m5/compute.rs:106-125 `kick_event_mask`). */
        put_u64(dst, 0x130, 1u64 << (context_id & 63));
    } else if hal400 {
        /* HAL400: event 64 x 2 + the context (stock's CL event mask, g18/queue/probe.rs:340). */
        put_u64(dst, 0x138, 1u64 << (context_id & 63));
    } else if is_m5 {
        /* The context's pool event, 64 x 2 + the context, and with the G17D forms the
         * entry-signal gate, event 254 (stock g17/fw/m5/compute.rs:106-133 `kick_event_mask`). */
        put_u64(dst, 0x138, 1u64 << (context_id & 63));
        if g17d {
            put_u64(dst, 0x140, 1u64 << 62);
        }
    } else {
        put_u64(dst, 0x138, 4);
    }

    /* The first list's tag is the command's main register count: 36 for the HAL400 command
     * (stock `G18ComputeRegisterSummary::main_count`, g18/queue/probe.rs:342). */
    let ckpt0: u64 = if hal400 {
        36
    } else if is_m5 {
        if matrix_ops {
            39
        } else {
            37
        }
    } else {
        39
    };
    let r0 = ((desc_low_va + 0x040) >> 5) | (ckpt0 << 43);
    let r1 = ((desc_low_va + 0x760) >> 5) | (4u64 << 43);
    put_u64(dst, 0x150, r0);
    put_u64(dst, 0x158, r1);
    put_u64(dst, 0x178, 0x003f_ffff_ffff_ffff);
    if is_m5 {
        put_u64(dst, 0x180, dep_types);
    }
}

/// Initialize a 0x80-byte SKSM PointerBlock (26A428 layout: producer @ +0x40, recovery @ +0x50).
pub(crate) fn encode_sksm_pointer_block(dst: &mut [u8]) {
    dst[..0x80].fill(0);
    put_u32(dst, 0x50, u32::MAX);
    put_u32(dst, 0x60, SKSM_ITEM_RING_ENTRIES);
}

/// Firmware scheduling profile of a SKSM queue (stock g17/fw/queue.rs:26-78 `Policy`): the
/// priority class every record naming the queue repeats (its queue record, QueueConfig, kick
/// entry and announce, the outer work ring `prio * 3 + dm`, the doorbell and the render
/// registration), the policy word of its queue record and QueueConfig, and its QoS class and
/// share.
#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) struct SksmPolicy {
    pub(crate) prio: u8,
    pub(crate) policy: u16,
    pub(crate) qos_class: u8,
    pub(crate) qos_share: u32,
}

impl SksmPolicy {
    /// The profile of a queue of UAPI `priority`: class `REALTIME - priority` (HIGH 1, MEDIUM 2,
    /// LOW 3) as stock's file.rs:2104 passes it, with the policy and QoS of G17P
    /// (hw/t8140.rs:416-434) or M5 (g17/fw/m5/queue.rs:8-16). REALTIME has no profile.
    pub(crate) fn of(priority: u32, is_m5: bool) -> Result<Self> {
        let prio = match priority {
            uapi::drm_aurora_queue_priority_DRM_AURORA_PRIORITY_LOW => 3,
            uapi::drm_aurora_queue_priority_DRM_AURORA_PRIORITY_MEDIUM => 2,
            uapi::drm_aurora_queue_priority_DRM_AURORA_PRIORITY_HIGH => 1,
            _ => return Err(EINVAL),
        };
        Ok(if is_m5 {
            let (policy, qos_class) = if prio == 2 { (2, 4) } else { (0, 20) };
            Self {
                prio,
                policy,
                qos_class,
                qos_share: 8192,
            }
        } else {
            Self {
                prio,
                policy: 2,
                qos_class: 0x0f,
                qos_share: 0x2000,
            }
        })
    }
}

/// Initialize a G17P (0xc0 B) or M5 (0x80 B) QueueRecord. A HAL400 queue's is the M5 one as
/// stock resets it, with no profile or owner: the priority word 4 and both sentinels
/// (`G18QueueProbe::new`, g18/queue/probe.rs:128-139).
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_sksm_queue_record(
    dst: &mut [u8],
    is_m5: bool,
    hal400: bool,
    pointers_va: u64,
    items_va: u64,
    job_list_va: u64,
    scheduler_va: u64,
    policy: &SksmPolicy,
    owner_pid: u32,
) {
    let len = if is_m5 { 0x80 } else { 0xc0 };
    dst[..len].fill(0);
    put_u64(dst, 0x00, pointers_va);
    put_u64(dst, 0x08, items_va);
    put_u32(dst, 0x24, u32::MAX);
    if hal400 {
        put_u32(dst, 0x28, 4);
        put_u32(dst, 0x40, u32::MAX);
        put_sksm_queue_record_context(dst, is_m5, job_list_va, scheduler_va);
        return;
    }
    put_sksm_queue_record_policy(dst, is_m5, policy);
    if is_m5 {
        put_u32(dst, 0x40, u32::MAX);
    } else {
        put_u16(dst, 0x36, u16::MAX);
        put_u32(dst, 0x44, u32::MAX);
    }
    put_sksm_queue_record_context(dst, is_m5, job_list_va, scheduler_va);
    put_sksm_queue_record_owner(dst, is_m5, owner_pid);
}

/// The QueueRecord's context: its work list head (+0x10) and scheduler page (M5 +0x70, G17P
/// +0x9c), which a reused queue takes from its new owner (stock `set_compute_owner`,
/// g17/fw/m5/queue.rs:74-96, g17/fw/queue.rs:356-366).
pub(crate) fn put_sksm_queue_record_context(
    dst: &mut [u8],
    is_m5: bool,
    job_list_va: u64,
    scheduler_va: u64,
) {
    put_u64(dst, 0x10, job_list_va);
    put_u64(dst, if is_m5 { 0x70 } else { 0x9c }, scheduler_va);
}

/// The QueueRecord's owning process: +0x44 on M5, +0x48 on G17P (stock g17/fw/m5/queue.rs:34,
/// g17/fw/queue.rs:262).
pub(crate) fn put_sksm_queue_record_owner(dst: &mut [u8], is_m5: bool, owner_pid: u32) {
    put_u32(dst, if is_m5 { 0x44 } else { 0x48 }, owner_pid);
}

/// The words of a QueueRecord that follow its profile: the priority class (twice) and policy,
/// and on M5 the scheduling words after them (stock g17/fw/queue.rs:368-378 `set_policy`,
/// g17/fw/m5/queue.rs:40-96). An idle retained queue taken at another class gets them again,
/// and on M5 its firmware-owned word at +0x40 is invalidated.
pub(crate) fn put_sksm_queue_record_policy(dst: &mut [u8], is_m5: bool, policy: &SksmPolicy) {
    let mut held = [0u8; 4];
    held.copy_from_slice(&dst[0x28..0x2c]);
    let class_changed = u32::from_le_bytes(held) != u32::from(policy.prio);
    put_u32(dst, 0x28, u32::from(policy.prio));
    put_u32(dst, 0x2c, u32::from(policy.prio));
    if is_m5 {
        let (words, sentinel): ([u8; 6], u16) = match (policy.prio, policy.policy) {
            (1, 0) => ([0, 0, 0, 0, 0xff, 0xff], u16::MAX),
            (2, 2) => ([0; 6], u16::MAX),
            _ => ([0; 6], 0),
        };
        dst[0x30..0x36].copy_from_slice(&words);
        put_u16(dst, 0x36, sentinel);
        put_u32(dst, 0x38, 0);
        put_u32(dst, 0x3c, u32::from(policy.policy));
        if class_changed {
            put_u32(dst, 0x40, u32::MAX);
        }
    } else {
        put_u32(dst, 0x40, u32::from(policy.policy));
    }
}

/// Encode a SKSM QueueConfig (tag = 0x0f) for Compute (dm=2), TA (dm=0), or FS (dm=1) in a 0xc0-byte
/// record: 0x86 bytes, or HAL400's 0x98.
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_sksm_queue_config(
    dst: &mut [u8],
    kick_ring_va: u64,
    kick_ring_fw_va: u64,
    qid: u32,
    install: bool,
    prio: u8,
    dm: u16,
    policy: u16,
    context_id: u32,
    fl_va: u64,
    fl_gen: u64,
    fl_slot: u32,
    scheduler_va: u64,
    qos_slot: u32,
    qos_update: bool,
    owner_pid: u32,
    pb_va: u64,
    pb_token: u64,
    pb_slot: u32,
    fragment_qid: u32,
    comp_seed: Option<u64>,
    context_update: bool,
    hal400: bool,
) {
    /* HAL400 adds 12 bytes at +0x6e (stock: "M6 adds 12 bytes at config +0x6e", 0x98 bytes,
     * g18/queue/probe.rs:7, 153-168). */
    let m6 = if hal400 { 12 } else { 0 };
    dst[..0xc0].fill(0);
    put_u32(dst, 0x00, 0x0f);
    put_u64(dst, 0x08, kick_ring_va);
    put_u64(dst, 0x10, kick_ring_fw_va);
    put_u16(dst, 0x18, qid as u16);
    put_u16(dst, 0x1a, u16::from(install));
    put_u16(dst, 0x1e, u16::from(prio));
    put_u16(dst, 0x22, dm);
    if let Some(seed) = comp_seed {
        put_u32(dst, 0x26, 1);
        put_u64(dst, 0x2a, seed);
    }
    put_u16(dst, 0x32, context_id as u16);
    put_u64(dst, 0x36, fl_va);
    put_u64(dst, 0x3e, fl_gen);
    put_u32(dst, 0x46, fl_slot);
    put_u64(dst, 0x4a, scheduler_va);
    put_u32(dst, 0x52, u32::from(qos_update));
    put_u16(dst, 0x56, qos_slot as u16);
    put_u32(dst, 0x5a, owner_pid);
    put_u16(dst, 0x5e, policy);
    put_u16(dst, 0x62, u16::from(context_update));
    /* HAL400 names the process's identity with a context update only (stock's job
     * configuration, g18/queue/probe.rs:362-369). */
    put_u16(dst, 0x66, u16::from(context_update || !hal400));
    put_u64(dst, 0x6e + m6, pb_va);
    put_u64(dst, 0x76 + m6, pb_token);
    put_u32(dst, 0x7e + m6, pb_slot);
    put_u32(dst, 0x82 + m6, fragment_qid);
}

/// Encode a 0x18-byte SKSM KickAnnounce (tag = 0x0e).
pub(crate) fn encode_sksm_kick_announce(dst: &mut [u8], qid: u32, prio: u8, dm: u32, ts: u64) {
    dst[..0x40].fill(0);
    put_u32(dst, 0x00, 0x0e);
    put_u16(dst, 0x04, qid as u16);
    put_u16(dst, 0x06, 1);
    dst[0x08] = prio;
    put_u64(dst, 0x09, ts);
    put_u32(dst, 0x11, dm);
}

/// Encode a 0x18-byte SKSM KickPredecessor / M5 Notification (tag = 0x10).
pub(crate) fn encode_sksm_kick_predecessor(dst: &mut [u8], qid: u32, ts: u64) {
    dst[..0x40].fill(0);
    put_u32(dst, 0x00, 0x10);
    put_u16(dst, 0x04, qid as u16);
    put_u64(dst, 0x06, ts);
    put_u32(dst, 0x0e, 0xfe);
}

/// Encode a 0x200-byte G17P QueueContextItem.
pub(crate) fn encode_sksm_queue_context_item(
    dst: &mut [u8],
    desc_fw_va: u64,
    queue_va: u64,
    qid: u32,
) {
    dst[..0x200].fill(0);
    put_u64(dst, 0x000, 0x1000_1000_0000_0004);
    put_u64(dst, 0x010, desc_fw_va);
    put_u64(dst, 0x018, queue_va);
    put_u64(dst, 0x020, 0xffff_0801_0000_0001);
    put_u64(dst, 0x028, u64::from(qid) << 40);
    put_u64(dst, 0x138, 4);
    put_u64(dst, 0x150, 0x0001_1003_8001_a002);
    put_u64(dst, 0x158, 0x0000_2003_8001_a03b);
    put_u64(dst, 0x178, 0x003f_ffff_ffff_ffff);
}

/// Initialize G17P compute or render FreeListControl (0x68 B) and FreeListState (+0x00 = 1).
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_sksm_freelist_g17p(
    ctrl: &mut [u8],
    state: &mut [u8],
    slot: u32,
    page_list_va: u64,
    run_list_va: u64,
    state_va: u64,
    blocks: u32,
    is_render: bool,
) {
    ctrl[..0x80].fill(0);
    let pages = blocks * 0x100;
    put_u64(ctrl, 0x00, if is_render { state_va } else { 2 });
    put_u32(ctrl, 0x08, slot);
    put_u32(ctrl, 0x10, 2);
    put_u64(ctrl, 0x14, page_list_va);
    put_u32(ctrl, 0x1c, 0x4_0000);
    put_u32(ctrl, 0x24, pages);
    put_u32(ctrl, 0x2c, pages);
    put_u64(ctrl, 0x30, run_list_va);
    put_u32(ctrl, 0x40, 4);
    put_u32(ctrl, 0x48, blocks * 8);
    put_u64(ctrl, 0x4c, state_va);
    if !is_render {
        put_u32(ctrl, 0x5c, 1);
    }
    put_u32(ctrl, 0x60, if is_render { 3 } else { 1 });

    state[..0x40].fill(0);
    if !is_render {
        put_u64(state, 0x00, 1);
    }
}

/// Initialize M5 (G17S) compute or render FreeListControl (0x100 B).
/// On G17S, both compute and render pools use 8-byte freelist entries and 4 MiB blocks;
/// compute pools set `(+0x7c = 1, +0x80 = 1)` while render pools set `(+0x7c = 0, +0x80 = 4)`.
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_sksm_freelist_m5(
    ctrl: &mut [u8],
    slot: u32,
    dir_va: u64,
    freelist_va: u64,
    submitted_va: u64,
    blocks: u32,
    dir_entries: u32,
    block_bytes: usize,
    _freelist_bytes: usize,
    is_render: bool,
) {
    ctrl[..0x100].fill(0);
    let pages = blocks * ((block_bytes >> 12) as u32);
    put_u32(ctrl, 0x00, 1);
    put_u32(ctrl, 0x08, slot);
    put_u32(ctrl, 0x0c, 2);
    put_u32(ctrl, 0x10, 2);
    put_u64(ctrl, 0x14, dir_va);
    put_u32(ctrl, 0x1c, dir_entries);
    put_u32(ctrl, 0x24, pages);
    put_u32(ctrl, 0x2c, pages);
    put_u64(ctrl, 0x30, freelist_va);
    put_u32(ctrl, 0x38, blocks);
    put_u32(ctrl, 0x3c, blocks);
    put_u32(ctrl, 0x40, (block_bytes >> 12) as u32);
    put_u64(ctrl, 0x50, freelist_va);
    put_u32(ctrl, 0x60, 0);
    put_u32(ctrl, 0x68, blocks);
    put_u64(ctrl, 0x6c, submitted_va);
    if is_render {
        put_u32(ctrl, 0x7c, 0);
        put_u32(ctrl, 0x80, 4);
    } else {
        put_u32(ctrl, 0x7c, 1);
        put_u32(ctrl, 0x80, 1);
    }
}

/// Initialize the free-list control (0x100 B) of a pool on the common 26A428 interface, in the
/// G17P form macOS 27.0 leaves on the J813: run cursor +0x48 (eight qwords per 0x40-byte slot),
/// state +0x4c, completed +0x54, class +0x60 (stock `encode_j813_state`,
/// g17/fw/m5/pool.rs:283-306).
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_sksm_freelist_common26(
    ctrl: &mut [u8],
    slot: u32,
    dir_va: u64,
    freelist_va: u64,
    submitted_va: u64,
    blocks: u32,
    dir_entries: u32,
    block_bytes: usize,
    is_render: bool,
) {
    ctrl[..0x100].fill(0);
    let pages = blocks * ((block_bytes >> 12) as u32);
    put_u32(ctrl, 0x00, if is_render { 1 } else { 3 });
    put_u32(ctrl, 0x08, slot);
    put_u32(ctrl, 0x10, 1);
    put_u64(ctrl, 0x14, dir_va);
    put_u32(ctrl, 0x1c, dir_entries);
    put_u32(ctrl, 0x24, pages);
    put_u32(ctrl, 0x2c, pages);
    put_u64(ctrl, 0x30, freelist_va);
    put_u32(ctrl, 0x48, blocks * 8);
    put_u64(ctrl, 0x4c, submitted_va);
    put_u32(ctrl, 0x5c, u32::from(!is_render));
    put_u32(ctrl, 0x60, if is_render { 2 } else { 1 });
}

/// Encode a pool's page-pool row on the common 26A428 interface: the first four words of the
/// M5 descriptor, 0x20 bytes (stock `initial_uma_descriptor` and `set_m5_uma`,
/// g17/fw/m5/pool.rs:244-256, g17/initdata.rs:670-690).
pub(crate) fn encode_sksm_page_pool_common26(
    row: &mut [u8],
    dir_va: u64,
    blocks: usize,
    dir_entries: u32,
    block_bytes: usize,
) {
    let pages = (blocks as u64) * ((block_bytes as u64) >> 12);
    row[..0x20].fill(0);
    put_u64(row, 0x00, dir_va >> 7);
    put_u64(row, 0x08, pages << 32);
    put_u64(row, 0x10, pages | (u64::from(dir_entries) << 32));
}

/// Encode an M5 (G17S) compute or render `PagePoolDescriptor` row (0x40 B) in the G17S block
/// format as a fresh pool has it (stock `g17/fw/m5/pool.rs` `initial_uma_descriptor`). Firmware
/// moves its allocation cursors and counts in the row as it hands out blocks.
pub(crate) fn encode_sksm_page_pool_m5(
    row: &mut [u8],
    dir_va: u64,
    freelist_va: u64,
    blocks: usize,
    dir_entries: u32,
    block_bytes: usize,
) {
    let pages = (blocks as u64) * ((block_bytes as u64) >> 12);
    row[..0x40].fill(0);
    put_u64(row, 0x00, dir_va >> 7);
    put_u64(row, 0x08, pages << 32);
    put_u64(row, 0x10, pages | (u64::from(dir_entries) << 32));
    put_u64(
        row,
        0x20,
        (freelist_va >> 6) | (((block_bytes as u64) >> 12) << 44),
    );
    put_u64(row, 0x28, blocks as u64);
    put_u64(row, 0x38, blocks as u64);
}

/// Bytes of a HAL400 pool's firmware state (stock `G18_POOL_STATE_BYTES`, g18/fw/uma.rs:14).
pub(crate) const HAL400_POOL_STATE_BYTES: usize = 0xa0;
/// Bytes of a HAL400 pool's UMA descriptor, one slot of the UMA table: sixteen words (stock
/// `G18_UMA_DESCRIPTOR_BYTES`, g18/fw/uma.rs:13).
pub(crate) const HAL400_UMA_DESCRIPTOR_BYTES: usize = 0x80;
/// A HAL400 compute pool's backing: four blocks of 2 MiB (stock `new_application_compute`,
/// g18/buffer/pool.rs:98-107).
pub(crate) const HAL400_POOL_BLOCKS: usize = 4;
pub(crate) const HAL400_POOL_BLOCK_BYTES: usize = 0x20_0000;
/// Where a HAL400 pool's block list and blocks sit from its directory, and the blocks' stride, a
/// block and then a 1 MiB hole (stock `DIRECTORY_BASE`, `BLOCK_LIST_BASE`, `BLOCK_DATA_BASE` and
/// the block stride of a pool with a low bias, g18/buffer/pool.rs:30-33, 307).
pub(crate) const HAL400_POOL_LIST_OFF: u64 = 0x200_0000;
pub(crate) const HAL400_POOL_BLOCKS_OFF: u64 = 0x300_0000;
pub(crate) const HAL400_POOL_BLOCK_STRIDE: u64 = 0x30_0000;
/// The page of a HAL400 pool's directory and block list (stock page shift 14).
pub(crate) const HAL400_POOL_PAGE: usize = 0x4000;
/// Bytes of a HAL400 GPU's UMA table: 256 descriptors, as the 26A428 firmware asks for (stock
/// `UMA_TABLE_SIZE`, g18/initdata/mod.rs:72-74, 301; the slots `UMA_TABLE_SLOTS`,
/// g18/buffer/pool.rs:41-42). The other SKSM GPUs' page-pool table is one page.
pub(crate) const HAL400_UMA_TABLE_BYTES: usize = 0x8000;
/// The pool's address inventory, 2 GiB (stock `new_layout`, g18/buffer/pool.rs:182).
const HAL400_POOL_MAX_BYTES: u64 = 0x8000_0000;
/// The chunk counters of a HAL400 compute pool's backing, in their original order (stock
/// `new_application_compute`, g18/buffer/pool.rs:103-104).
const HAL400_POOL_CHUNK_COUNTERS: [u32; 2] = [0, 260];

/// A HAL400 (M6) USC pool in stock g18's UMA form (g18/fw/uma.rs, g18/buffer/pool.rs), over
/// `clusters` clusters of `width` USCs each, all enabled. Its directory gives each USC `stride`
/// bytes from one KiB before its first page ends; only the page at each USC's stride and the
/// final page are backed, the rest of its reservation is left unmapped (stock
/// `g18_uma_geometry` with 1 KiB chunks and page-aligned directories, `g18_uma_sparse_directory`,
/// g18/fw/uma.rs:86-176). The block list holds a word per block, and the blocks follow it.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct Hal400Pool {
    pub(crate) clusters: u32,
    pub(crate) width: u32,
    /// Directory bytes of each USC.
    pub(crate) stride: u64,
}

impl Hal400Pool {
    pub(crate) const fn new(clusters: u32, width: u32) -> Self {
        let uscs = clusters * width;
        let units = (HAL400_POOL_MAX_BYTES >> 16) as u32;
        let per_usc = units.div_ceil(if uscs == 0 { 1 } else { uscs });
        let page = HAL400_POOL_PAGE as u64;
        Self {
            clusters,
            width,
            stride: (per_usc as u64 * 512).next_multiple_of(page),
        }
    }

    #[inline]
    pub(crate) const fn uscs(&self) -> u32 {
        self.clusters * self.width
    }

    /// The directory's backed pages: one at each USC's stride and the final one.
    #[inline]
    pub(crate) const fn dir_pages(&self) -> usize {
        self.uscs() as usize + 1
    }

    /// Bytes of GPU VA the directory reserves.
    #[inline]
    pub(crate) const fn dir_reservation(&self) -> u64 {
        self.stride * self.uscs() as u64 + HAL400_POOL_PAGE as u64
    }

    /// Bytes of GPU VA the pool spans: from its directory to its last block's end.
    #[inline]
    pub(crate) const fn span(&self) -> u64 {
        HAL400_POOL_BLOCKS_OFF
            + (HAL400_POOL_BLOCKS as u64 - 1) * HAL400_POOL_BLOCK_STRIDE
            + HAL400_POOL_BLOCK_BYTES as u64
    }

    /// GPU VA of block `block` of the pool at `gva`.
    #[inline]
    pub(crate) const fn block_va(gva: u64, block: usize) -> u64 {
        gva + HAL400_POOL_BLOCKS_OFF + block as u64 * HAL400_POOL_BLOCK_STRIDE
    }

    /// The block list's word for the block at `block_va`: its MiB (stock `g18_uma_block_entry`
    /// with no metadata, g18/fw/uma.rs:275-281).
    #[inline]
    pub(crate) const fn block_entry(block_va: u64) -> u32 {
        (block_va >> 20) as u32
    }

    /// The descriptors' four device words: each cluster's cores in a 16-bit lane (stock
    /// `j873_sma_device_words` and `pack_g18_sma_masks`, g18/initdata/mod.rs:124-145,
    /// g18/fw/uma.rs:183-200).
    pub(crate) const fn device_words(&self) -> [u64; 4] {
        let mut words = [0u64; 4];
        let lane = if self.width >= 16 {
            0xffff
        } else {
            (1u64 << self.width) - 1
        };
        let mut cluster = 0;
        while cluster < self.clusters && cluster < 16 {
            words[(cluster / 4) as usize] |= lane << ((cluster % 4) * 16);
            cluster += 1;
        }
        words
    }

    /// Encode the firmware state (`HAL400_POOL_STATE_BYTES`) of the pool at `gva` as stock's
    /// compute pool has it once its descriptor is loaded in UMA slot `slot` (`prepare_binding`
    /// and `write_hardware_descriptor`, g18/buffer/pool.rs:512-557, 655-659;
    /// `encode_g18_pool_state`, g18/fw/uma.rs:40-67): statistics ID 1, grow engine and priority
    /// 2, the directory from one KiB before its first page ends, the chunk counters, the block
    /// list and its four populated blocks of 32 64 KiB units, SMA mode 0, the retirement counter
    /// at `counter_va` (zero), compute, and policy 1.
    pub(crate) fn encode_state(&self, out: &mut [u8], gva: u64, slot: u32, counter_va: u64) {
        out[..HAL400_POOL_STATE_BYTES].fill(0);
        put_u64(out, 0x00, 1);
        put_u32(out, 0x08, slot);
        put_u32(out, 0x0c, 2);
        put_u32(out, 0x10, 2);
        put_u64(out, 0x14, gva + HAL400_POOL_PAGE as u64 - 0x400);
        put_u64(out, 0x1c, self.stride);
        put_u32(out, 0x44, HAL400_POOL_CHUNK_COUNTERS[1]);
        put_u32(out, 0x48, HAL400_POOL_CHUNK_COUNTERS[0]);
        put_u64(out, 0x4c, gva + HAL400_POOL_LIST_OFF);
        put_u32(out, 0x54, HAL400_POOL_BLOCKS as u32);
        put_u32(out, 0x58, (HAL400_POOL_BLOCK_BYTES >> 16) as u32);
        put_u64(out, 0x88, counter_va);
        put_u32(out, 0x98, 1);
        put_u32(out, 0x9c, 1);
    }

    /// The UMA descriptor of a pool whose firmware state is `state` (stock
    /// `pack_g18_uma_descriptor`, g18/fw/uma.rs:214-241).
    pub(crate) fn descriptor(&self, state: &[u8; HAL400_POOL_STATE_BYTES]) -> [u64; 16] {
        let r64 = |off: usize| {
            let mut b = [0u8; 8];
            b.copy_from_slice(&state[off..off + 8]);
            u64::from_le_bytes(b)
        };
        let r32 = |off: usize| {
            let mut b = [0u8; 4];
            b.copy_from_slice(&state[off..off + 4]);
            u32::from_le_bytes(b)
        };
        let device = self.device_words();
        [
            ((r64(0x1c) << 40) & 0xfffc_0000_0000_0000) | (r64(0x14) >> 10),
            r64(0x24),
            r64(0x2c),
            device[0],
            device[1],
            device[2],
            device[3],
            r64(0x34) << 7,
            r64(0x3c) << 7,
            r64(0x44),
            (u64::from(r32(0x58)) << 44) | (r64(0x4c) >> 6),
            u64::from(r32(0x54)),
            r64(0x5c),
            r64(0x64),
            r64(0x6c),
            r64(0x74),
        ]
    }
}

/// Encode Classic 27.2 (26B123 G16G & G15S) Compute work image (`0x1000`+ B)
/// and `0x300`-byte microsequence (mirrored at `w[0x900..0xc00]` and written
/// to `seq_out` when provided).
pub(crate) fn encode_classic_compute(
    w: &mut [u8],
    seq_out: Option<&mut [u8]>,
    p: &ComputeEncodeParams,
) {
    let need_fallback = p.notifier_fw_va == 0 || p.descriptor_fw_va == 0;
    let work_len = w.len().min(if need_fallback { 0x1000 } else { 0xc00 });
    w[..work_len].fill(0);

    let preempt_tail: u64 = if p.is_g15s { 0x1b80 } else { 0x1480 };
    let pool_words: [u64; 2] = if p.is_g15s {
        [0x31cc000, 0x2308000]
    } else {
        [0x1588000, 0xef8000]
    };
    let ctx_offs: [u64; 4] = if p.is_g15s {
        [0, 0x1e400, 0x3c800, 0x3d800]
    } else {
        [0, 0xf400, 0x1e800, 0x1f000]
    };

    let notifier_fw = if p.notifier_fw_va != 0 {
        p.notifier_fw_va
    } else {
        p.desc_fw_va + 0xc00
    };
    let seq_fw = if p.seq_fw_va != 0 {
        p.seq_fw_va
    } else {
        p.desc_fw_va + 0x900
    };
    let descriptor_fw = if p.descriptor_fw_va != 0 {
        p.descriptor_fw_va
    } else {
        p.desc_fw_va + 0xe00
    };
    let fw_stamp_va = if p.fw_stamp_va != 0 {
        p.fw_stamp_va
    } else {
        p.stamp_va
    };
    let its_fw = if p.its_fw_va != 0 {
        p.its_fw_va
    } else {
        p.desc_fw_va + 0x834
    };
    let cmd_id = (u64::from(p.compute_index) << 32) | 1;

    put_u32(w, 0x000, 3);
    put_u32(w, 0x00c, p.context_id);
    put_u64(w, 0x010, notifier_fw);

    let n = {
        let mut rw = RegWriter::new(w, 0x020);
        rw.push(0x1a510, p.preempt_va);
        rw.push(0x1a420, p.cdm_base_va);
        rw.push(0x1a4d0, p.preempt_va + preempt_tail);
        rw.push(0x1a4d8, p.preempt_va + preempt_tail + 0x08);
        rw.push(0x1a4e0, p.preempt_va + preempt_tail + 0x10);
        rw.push(0x1a4e8, p.preempt_va + preempt_tail + 0x18);
        rw.push(0x1a440, 0x1_5402_4201);
        rw.push(0x1a458, 0x10c0_8860);
        if p.is_g15s {
            rw.push(0x12091, 0x1c);
        }
        rw.push(0x101d9, 0x1c);
        rw.push(0x1a089, 0);
        rw.push(0x1a091, 0);
        rw.push(0x1a059, 0);
        rw.push(0x1a061, 0);
        rw.push(0x1a0b9, 0);
        rw.push(0x1a0c1, 0);
        rw.push(0x101d1, 0);
        rw.push(0x0d479, 0);
        rw.push(0x1a0e9, 8);
        rw.push(0x107a1, 0x00ff_0000);
        rw.push(0x0a599, 0x132_0040_0020);
        rw.push(0x0d411, 0x2_0000_0001);
        rw.push(0x1a540, 1);
        rw.push(0x014a9, 1);
        rw.push(0x0a351, 1);
        if !p.is_g15s && p.usc_exec_base != 0 && (p.usc_exec_base & 0xffff_ffff) == 0 {
            rw.push(0x10071, p.usc_exec_base);
        }
        rw.count
    };

    put_u64(w, 0x720, p.desc_low_va + 0x020);
    put_u16(w, 0x728, n as u16);
    put_u16(w, 0x72a, (n * 12) as u16);
    put_u64(w, 0x760, seq_fw);
    put_u32(w, 0x768, 0x300);
    put_u64(w, 0x798, p.preempt_va);
    put_u64(w, 0x7a0, p.cdm_end_va.saturating_sub(4));
    put_u64(w, 0x7c8, 0x1_5402_4201);
    put_u32(w, 0x7e8, u32::MAX);
    put_u64(w, 0x7ec, p.sampler_heap_va);
    put_u32(w, 0x7f4, p.sampler_count);
    put_u32(
        w,
        0x7f8,
        if p.sampler_count == 0 {
            0
        } else {
            p.sampler_count.saturating_add(1)
        },
    );

    put_u64(w, 0x800, p.stamp_va);
    put_u64(w, 0x808, fw_stamp_va);
    put_u32(w, 0x810, p.stamp_val);
    put_u32(w, 0x814, p.event_slot);
    put_u32(w, 0x81c, 1);
    put_u64(w, 0x820, cmd_id);
    put_u64(w, 0x834, its_fw);
    put_u64(w, 0x83c, its_fw + 8);
    put_u64(w, 0x844, p.ts_start_va);
    put_u64(w, 0x84c, p.ts_end_va);
    put_u64(w, 0x86a, descriptor_fw);
    w[0x872] = 1;
    put_u64(w, 0x873, pool_words[0]);
    put_u64(w, 0x87b, pool_words[1]);
    put_u64(w, 0x883, p.aux_fw_va);
    put_u64(w, 0x88b, 1); /* 26B123 8-byte binding generation */

    /* Build 0x300-byte Classic 27.2 Compute microsequence */
    let mut seq = [0u8; 0x300];
    put_u32(&mut seq, 0x000, 0x0b);
    put_u64(&mut seq, 0x014, p.desc_fw_va + 0x020);
    put_u64(&mut seq, 0x01c, p.stats_fw_va);
    put_u64(&mut seq, 0x024, p.qinfo_fw_va);
    put_u32(&mut seq, 0x02c, p.context_id);
    put_u32(&mut seq, 0x030, 1);
    put_u32(&mut seq, 0x038, p.compute_index);
    put_u64(&mut seq, 0x044, p.desc_fw_va + 0x76c);
    put_u32(&mut seq, 0x050, 1);
    put_u64(&mut seq, 0x160, descriptor_fw);
    put_u64(&mut seq, 0x178, p.aux_gva);
    put_u64(&mut seq, 0x188, p.context_store_gva + ctx_offs[0]);
    put_u64(&mut seq, 0x190, p.context_store_gva + ctx_offs[1]);
    put_u64(&mut seq, 0x198, p.context_store_gva + ctx_offs[2]);
    put_u64(&mut seq, 0x1a0, p.context_store_gva + ctx_offs[3]);
    put_u64(&mut seq, 0x1a8, p.desc_fw_va + 0x8b3);
    put_u32(&mut seq, 0x1b8, p.event_slot);

    let ts_req = p.ts_start_va != 0 || p.ts_end_va != 0;
    /* Timestamp start (+0x1bc) */
    put_u32(&mut seq, 0x1bc, 0x8000_0003);
    put_u64(&mut seq, 0x1bc + 0x04, p.desc_fw_va + 0x82c);
    put_u64(&mut seq, 0x1bc + 0x0c, p.desc_fw_va + 0x834);
    put_u64(&mut seq, 0x1bc + 0x14, p.desc_fw_va + 0x834);
    put_u64(&mut seq, 0x1bc + 0x1c, p.qinfo_fw_va);
    put_u64(
        &mut seq,
        0x1bc + 0x24,
        if ts_req { p.desc_fw_va + 0x844 } else { 0 },
    );
    put_u64(&mut seq, 0x1bc + 0x2c, p.desc_fw_va + 0x8a3);
    put_u64(&mut seq, 0x1bc + 0x34, p.desc_fw_va + 0x7dc);
    put_u64(&mut seq, 0x1bc + 0x44, 1);

    put_u32(&mut seq, 0x208, 1);

    /* Timestamp end (+0x20c) */
    put_u32(&mut seq, 0x20c, 0x03);
    put_u64(&mut seq, 0x20c + 0x04, p.desc_fw_va + 0x82c);
    put_u64(&mut seq, 0x20c + 0x0c, p.desc_fw_va + 0x834);
    put_u64(&mut seq, 0x20c + 0x14, p.desc_fw_va + 0x83c);
    put_u64(&mut seq, 0x20c + 0x1c, p.qinfo_fw_va);
    put_u64(
        &mut seq,
        0x20c + 0x24,
        if ts_req { p.desc_fw_va + 0x844 } else { 0 },
    );
    put_u64(&mut seq, 0x20c + 0x2c, p.desc_fw_va + 0x8a3);
    put_u64(&mut seq, 0x20c + 0x34, p.desc_fw_va + 0x7dc);
    put_u64(&mut seq, 0x20c + 0x44, 1);

    /* Finalize (+0x258) */
    put_u32(&mut seq, 0x258, 0x0c);
    put_u64(&mut seq, 0x258 + 0x04, p.stats_fw_va);
    put_u64(&mut seq, 0x258 + 0x0c, p.qinfo_fw_va);
    put_u32(&mut seq, 0x258 + 0x14, p.context_id);
    put_u64(&mut seq, 0x258 + 0x18, p.desc_fw_va + 0x76c);
    put_u32(&mut seq, 0x258 + 0x24, 1);
    put_u64(&mut seq, 0x258 + 0x2c, fw_stamp_va);
    put_u32(&mut seq, 0x258 + 0x34, p.stamp_val);
    put_u64(&mut seq, 0x258 + 0x5c, seq_fw + 0x160);
    put_u32(&mut seq, 0x258 + 0x64, 0u32.wrapping_sub(0x258));
    put_u64(&mut seq, 0x258 + 0x69, p.desc_fw_va + 0x8b3);
    put_u64(&mut seq, 0x258 + 0x71, p.desc_fw_va + 0x893);

    put_u32(&mut seq, 0x2d4, 0x4000_0002);

    w[0x900..0xc00].copy_from_slice(&seq);
    if let Some(dst) = seq_out {
        if dst.len() >= 0x300 {
            dst[..0x300].copy_from_slice(&seq);
        }
    }

    /* Static fallback notifier (+0xc00) & inline UMA descriptor (+0xe00) when caller passes 0 */
    if need_fallback && w.len() >= 0xf08 {
        encode_classic_notifier(&mut w[0xc00..0xd18], p.desc_fw_va + 0xf00, p.context_id);
        put_u64(w, 0xe00, p.desc_fw_va);
        put_u32(w, 0xe08, p.uma_slot.max(1));
        put_u32(w, 0xe10, 2);
        put_u64(w, 0xe14, p.pool_state_gva);
        put_u32(w, 0xe1c, 16384);
        put_u32(w, 0xe24, 8192);
        put_u32(w, 0xe2c, 8192);
        put_u64(w, 0xe30, p.page_list_gva);
        put_u32(w, 0xe40, 4);
        put_u32(w, 0xe48, 128);
        put_u64(w, 0xe4c, p.counter_fw_va);
        put_u32(w, 0xe5c, 1);
        put_u32(w, 0xe84, 1);
        put_u32(w, 0xe94, 2);
        put_u32(w, 0xee0, u32::MAX);
        put_u32(w, 0xee4, u32::MAX);
        put_u64(w, 0xf00, 1);
    }
}

/// ISP background-object value of a render packet: `isp_bgobjvals` as given when it sets any of
/// bits 31:8, else its stencil clear value (bits 7:0) with the default upper bits 0x300.
#[inline]
pub(crate) fn isp_bgobjvals(pkt: &uapi::drm_aurora_pkt_render) -> u32 {
    let v = pkt.isp_bgobjvals;
    if (v & 0xffff_ff00) != 0 {
        v
    } else {
        0x300 | (v & 0xff)
    }
}

#[derive(Copy, Clone, Default)]
pub(crate) struct ClassicRenderRefs {
    pub(crate) ta_notifier: u64,
    pub(crate) fs_notifier: u64,
    pub(crate) qinfo: [u64; 2],
    pub(crate) user_stamp: [u64; 2],
    pub(crate) fw_stamp: [u64; 2],
    pub(crate) uma_mgr: u64,
    pub(crate) uma_aux: [u64; 2],
    pub(crate) uma_gpu: u64,
    pub(crate) pb_mgr: u64,
    pub(crate) pb_init_blocks: u32,
    pub(crate) parameter_id: u32,
    pub(crate) activity: [u64; 2],
    pub(crate) counter: [u64; 2],
    pub(crate) uma_submitted: u64,
    pub(crate) uuid: u32,
    pub(crate) usc_base: u64,
    pub(crate) event: [u32; 2],
}

#[derive(Copy, Clone, Default)]
pub(crate) struct ClassicPassRefs {
    pub(crate) ta_work: u64,
    pub(crate) ta_work_gva: u64,
    pub(crate) fs_work: u64,
    pub(crate) fs_work_gva: u64,
    pub(crate) ta_seq: u64,
    pub(crate) fs_seq: u64,
    pub(crate) scene: u64,
    pub(crate) tpc_gva: u64,
    pub(crate) tpc_fw: u64,
    pub(crate) tilemap_gva: u64,
    pub(crate) heap_gva: u64,
    pub(crate) scene_user_gva: u64,
    pub(crate) scene_list_gva: u64,
    pub(crate) scratch_fw: u64,
    pub(crate) pre_gva: [u64; 3],
    pub(crate) aux_gva: u64,
}

#[derive(Copy, Clone, Default)]
pub(crate) struct ClassicGeometry {
    pub(crate) pixels: u32,
    pub(crate) screen: u32,
    pub(crate) blocks: u32,
    pub(crate) tiles: u32,
    pub(crate) region_stride: u32,
    pub(crate) tpc_stride: u32,
    pub(crate) isp_blocks: u32,
    pub(crate) utile_config: u32,
    pub(crate) layer_mode: u32,
    pub(crate) tilebuffer_control: u32,
    pub(crate) tile_mode: u32,
    pub(crate) isp_control: u32,
    pub(crate) x_blocks: u64,
    pub(crate) y_blocks: u64,
    pub(crate) tilemap_bytes: u64,
    pub(crate) tpc_bytes: u64,
    pub(crate) layer_metadata: u64,
    pub(crate) native_tiles: u64,
}

#[inline]
const fn align_up(n: u64, a: u64) -> u64 {
    n.wrapping_add(a - 1) & !(a - 1)
}

impl ClassicGeometry {
    pub(crate) fn new(
        r: &uapi::drm_aurora_pkt_render,
        heap_gva: u64,
        num_clusters: u32,
        gpu_gen: u32,
    ) -> Self {
        let w = r.width_px.max(1);
        let h = r.height_px.max(1);
        let l = u32::from(r.layers).max(1);
        let samples = u32::from(r.samples);
        let log2s = samples.ilog2();
        let uw = if r.utile_width_px == 16 { 16u32 } else { 32u32 };
        let uh = if r.utile_height_px == 16 {
            16u32
        } else {
            32u32
        };
        let sample_sz = u32::from(r.sample_size_bytes).max(4);
        let empty = (r.render_flags
            & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES)
            != 0;
        let few =
            (r.render_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES) != 0;
        let dbias_int =
            (r.render_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_DBIAS_IS_INT) != 0;

        let tx = u64::from(w).div_ceil(32) as u32;
        let ty = u64::from(h).div_ceil(32) as u32;
        let bx = align_up(u64::from(tx).div_ceil(4), 4) as u32;
        let by = align_up(u64::from(ty).div_ceil(4), 4) as u32;
        let sx = bx * if uw == 16 { 2 } else { 1 };
        let sy = by * if uh == 16 { 2 } else { 1 };
        let e = (4 * u64::from(sx)) * (4 * u64::from(sy));

        let utile_w: u32 = if uw == 32 { 0x2000 } else { 0x1000 };
        let utile_h: u32 = if uh == 32 { 0x8000 } else { 0x4000 };
        let utile_config = utile_w | utile_h | log2s;
        let tilemap_bytes = align_up(5 * e * u64::from(l), 0x1000);
        let tpc_bytes = u64::from(num_clusters.max(1)) * e * 8 * u64::from(l);
        let layer_metadata = heap_gva + if l > 1 { 0x200 } else { 0 };
        let layer_mode = if l == 1 {
            0x8000
        } else {
            0xc000 | (if empty { 0x2000 } else { 0x1000 }) | l.wrapping_sub(1)
        };
        let tilebuffer_control =
            ((u64::from(sample_sz) * u64::from(uw) * u64::from(uh) * u64::from(samples))
                .div_ceil(2048) as u32)
                | (log2s << 17);
        let tile_mode = 0x280 | u32::from(l > 1) | if empty { 1 << 16 } else { 0 };
        let isp_control = 0xc000 | (if dbias_int { 1 << 18 } else { 0 }) | u32::from(few);
        let nt_base: u64 = if gpu_gen < 16 { 0x36011 } else { 0x3717f };
        let native_tiles = nt_base
            | (u64::from(l > 1) << 32)
            | (u64::from(tx.wrapping_sub(1)) << 44)
            | (u64::from(ty.wrapping_sub(1)) << 53)
            | (1u64 << 37)
            | (u64::from(utile_config & 0xf000) << 28);

        Self {
            pixels: w.wrapping_sub(1) | (h.wrapping_sub(1) << 16),
            screen: tx.wrapping_sub(1) | (ty.wrapping_sub(1) << 12),
            blocks: bx * by,
            tiles: tx * ty,
            region_stride: (5 * e / 64) as u32,
            tpc_stride: (e / 8) as u32,
            isp_blocks: ((sx & 0x3fd) << 16) | (sy & 0x3fd),
            utile_config,
            layer_mode,
            tilebuffer_control,
            tile_mode,
            isp_control,
            x_blocks: (u64::from(bx) << 10) | (u64::from(bx) << 18) | (3 * u64::from(bx)),
            y_blocks: (u64::from(by) << 18) | (u64::from(by) << 10) | (3 * u64::from(by)),
            tilemap_bytes,
            tpc_bytes,
            layer_metadata,
            native_tiles,
        }
    }
}

/// Populate the 2 KiB active Classic 27.2 scene metadata + optional InitBM (+0x300) + own-TA barrier (+0x340).
pub(crate) fn encode_classic_scene(
    scene: &mut [u8],
    r: &ClassicRenderRefs,
    p: &ClassicPassRefs,
    ctx: u32,
    target: u32,
    init_bm: bool,
) {
    scene[..0x800].fill(0);
    put_u64(scene, 0x000, p.scene_user_gva);
    put_u64(scene, 0x008, p.scratch_fw);
    put_u64(scene, 0x028, compact_va(p.scene_list_gva));
    put_u64(scene, 0x040, p.scene + 0x200);
    if init_bm {
        encode_classic_initbm(
            &mut scene[0x300..0x320],
            ctx,
            r.parameter_id,
            r.pb_mgr,
            target,
        );
    }
    encode_classic_barrier(
        &mut scene[0x340..0x380],
        r.fw_stamp[0],
        target,
        r.event[0],
        target,
        false,
    );
    put_u64(scene, 0x500, r.uma_submitted);
}

#[inline]
fn classic_put_render_meta(
    w: &mut [u8],
    off: usize,
    r: &ClassicRenderRefs,
    eng: usize,
    target: u32,
) {
    put_u64(w, off, r.user_stamp[eng]);
    put_u64(w, off + 0x08, r.fw_stamp[eng]);
    put_u32(w, off + 0x10, target);
    put_u32(w, off + 0x14, r.event[eng]);
    put_u32(w, off + 0x1c, 1);
    put_u32(w, off + 0x20, r.uuid);
}

#[inline]
fn classic_put_inline_uma(
    q: &mut [u8],
    off: usize,
    r: &ClassicRenderRefs,
    eng: usize,
    eng_byte: bool,
) {
    put_u64(q, off, r.uma_mgr);
    put_u64(
        q,
        off + 0x18,
        r.uma_gpu + if eng == 0 { 0x100 } else { 0x200 },
    );
    put_u64(q, off + 0x28, r.counter[eng]);
    put_u32(q, off + 0x30, r.event[eng]);
    if eng_byte {
        q[off + 0x34] = eng as u8;
    }
}

#[allow(clippy::too_many_arguments)]
fn classic_put_render_ts(
    q: &mut [u8],
    off: usize,
    work: u64,
    queue: u64,
    uuid: u32,
    eng: usize,
    aux_off: usize,
) {
    let (ctrl, pair, ctx_off) = if eng == 0 {
        (0x8c0u64, 0x8c8u64, 0x83cu64)
    } else {
        (0xc08u64, 0xc10u64, 0xb84u64)
    };
    for end in [false, true] {
        let base = off + if end { 0x50 } else { 0 };
        put_u32(q, base, if end { 3 } else { 0x8000_0003 });
        put_u64(q, base + 0x04, work + ctrl);
        put_u64(q, base + 0x0c, work + pair);
        put_u64(q, base + 0x14, work + pair + if end { 8 } else { 0 });
        put_u64(q, base + 0x1c, queue);
        put_u64(q, base + 0x24, 0);
        put_u64(q, base + 0x2c, work + aux_off as u64);
        put_u64(q, base + 0x34, work + ctx_off);
        put_u64(q, base + 0x44, u64::from(uuid));
    }
    put_u32(q, off + 0x4c, 1);
}

static CLASSIC_TA_SEL_G16G: [u32; 66] = [
    0x1748, 0x10141, 0x1c039, 0x1c9c8, 0x1c0a1, 0x1c031, 0x1c9c0, 0x1c051, 0x1c061, 0x10149,
    0x10139, 0x10111, 0x1c9b0, 0x10119, 0x1c9b8, 0x1c958, 0x1c950, 0x1c930, 0x1c880, 0x1c079,
    0x1c9d8, 0x10151, 0x1c199, 0x1c1a1, 0x1c1a9, 0x1c1b1, 0x1c1b9, 0x1c8f8, 0x1c0b1, 0x1c850,
    0x10131, 0x10121, 0x10129, 0x101b9, 0x1c069, 0x1c071, 0x1c081, 0x1c0a9, 0x10171, 0x10169,
    0xa309, 0x1c8e0, 0x1c8e8, 0x1c898, 0x101e1, 0x1c9e8, 0x1a099, 0x1a0a1, 0x1a069, 0x1a071,
    0x1a0c9, 0x1a0d1, 0x101c9, 0xd471, 0x1a0f1, 0x10799, 0x1c830, 0x1ca30, 0x16c39, 0x1c910,
    0xa5a1, 0xd419, 0x1ca10, 0x14a1, 0xa349, 0x10061,
];

static CLASSIC_TA_SEL_G15S: [u32; 74] = [
    0x10141, 0x1c039, 0x1c9c8, 0x1c041, 0x1c9d0, 0x1c0a1, 0x1c031, 0x1c9c0, 0x1c051, 0x1c061,
    0x10149, 0x10139, 0x10111, 0x1c9b0, 0x10119, 0x1c9b8, 0x1c958, 0x1c950, 0x1c930, 0x1c880,
    0x1c898, 0x1c948, 0x1c888, 0x1c890, 0x1c918, 0x1c079, 0x1c9d8, 0x1c089, 0x1c9e0, 0x16c41,
    0x1ca40, 0x1c9a8, 0x1c920, 0x10151, 0x1c199, 0x1c1a1, 0x1c1a9, 0x1c1b1, 0x1c1b9, 0x1c8f8,
    0x1c0b1, 0x1c850, 0x10131, 0x10121, 0x10129, 0x101b9, 0x1c069, 0x1c071, 0x1c081, 0x1c0a9,
    0x10171, 0x10169, 0x12099, 0x101e1, 0x1c9e8, 0x1a099, 0x1a0a1, 0x1a069, 0x1a071, 0x1a0c9,
    0x1a0d1, 0x101c9, 0xd471, 0x1a0f1, 0x10799, 0xa5a1, 0xd419, 0x1ca10, 0x14a1, 0xa349, 0x1c830,
    0x1ca30, 0x16c39, 0x1c910,
];

static CLASSIC_FS_SEL_G16G: [u32; 82] = [
    0x1739, 0x10009, 0x15379, 0x15381, 0x15369, 0x15371, 0x15131, 0x15139, 0x100a1, 0x15069,
    0x15071, 0x16058, 0x10019, 0x100b1, 0x16030, 0x100d9, 0xa301, 0x10791, 0x16098, 0x15109,
    0x15101, 0x15021, 0x15211, 0x15049, 0x10051, 0x15321, 0x15301, 0x15309, 0x15311, 0x15319,
    0x15349, 0x15351, 0x15329, 0x15331, 0x15339, 0x15341, 0x15231, 0x15221, 0x15239, 0x15229,
    0x15401, 0x15421, 0x15409, 0x15429, 0x153c1, 0x15411, 0x153c9, 0x15431, 0x153d1, 0x15419,
    0x153d9, 0x15439, 0x16429, 0x16060, 0x16431, 0x10039, 0x16020, 0x16451, 0x15359, 0x100b8,
    0x16461, 0x16090, 0x101e9, 0x160a8, 0x16068, 0x1a0a9, 0x1a0b1, 0x1a079, 0x1a081, 0x1a0d9,
    0x1a0e1, 0x101c1, 0xd469, 0x1a0f9, 0xa5a9, 0xd429, 0x160e0, 0x1499, 0xa341, 0x1c838, 0x1ca28,
    0x10069,
];

static CLASSIC_FS_SEL_G15S: [u32; 82] = [
    0x1739, 0x10009, 0x15379, 0x15381, 0x15369, 0x15371, 0x15131, 0x15139, 0x100a1, 0x15069,
    0x15071, 0x16058, 0x10019, 0x100b1, 0x16030, 0x100d9, 0x10791, 0x16098, 0x15109, 0x15101,
    0x15021, 0x15211, 0x15049, 0x10051, 0x15321, 0x15301, 0x15309, 0x15311, 0x15319, 0x15349,
    0x15351, 0x15329, 0x15331, 0x15339, 0x15341, 0x15231, 0x15221, 0x15239, 0x15229, 0x15401,
    0x15421, 0x15409, 0x15429, 0x153c1, 0x15411, 0x153c9, 0x15431, 0x153d1, 0x15419, 0x153d9,
    0x15439, 0x16429, 0x16060, 0x16431, 0x10039, 0x16020, 0x16451, 0x15359, 0x100b8, 0x16461,
    0x16090, 0x120a1, 0x101e9, 0x160a8, 0x16068, 0x160b8, 0x1a0a9, 0x1a0b1, 0x1a079, 0x1a081,
    0x1a0d9, 0x1a0e1, 0x101c1, 0xd469, 0x1a0f9, 0x1c838, 0x1ca28, 0xa5a9, 0xd429, 0x160e0, 0x1499,
    0xa341,
];

/// Wire-exact Classic 27.2 (26B123 G16G & G15S) TA descriptor (0x940 B) + microsequence (0x300 B).
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_classic_ta_v26(
    w: &mut [u8],
    q: &mut [u8],
    is_g15s: bool,
    r: &ClassicRenderRefs,
    p: &ClassicPassRefs,
    pkt: &uapi::drm_aurora_pkt_render,
    geo: &ClassicGeometry,
    ctx: u32,
    target: u32,
) {
    const TA_TILER_CFG: u64 = 0x0003 | (0x006b << 16) | (0x0012 << 32) | (0x003a << 48);
    const G16G_PTC: u64 = 0x20 | (0x40 << 16) | (0x60 << 32);
    const G15S_TA_PTC: u64 = 0x20 | (0x40 << 16) | (0x7f << 32);
    const DUPM: u64 = 1 | (2 << 32);

    w[..0x940].fill(0);
    q[..0x300].fill(0);

    let scratch = p.scene_user_gva;
    let scratch_word = 1
        | ((scratch.wrapping_add(if (scratch & (1 << 42)) != 0 {
            0
        } else {
            0x70_0000_0000
        })) & 0x7f_ffff_fffe)
        | ((scratch & (1 << 42)) >> 3);

    let count: u16 = if !is_g15s {
        let val: [u64; 66] = [
            1,
            0x200,
            compact_va(p.tilemap_gva),
            compact_va(p.tilemap_gva),
            compact_va(p.tpc_gva),
            compact_va(p.heap_gva) | (1 << 63),
            compact_va(p.heap_gva) | (1 << 63),
            TA_TILER_CFG,
            1,
            u64::from(geo.utile_config),
            pkt.ppp_multisamplectl,
            compact_va(p.pre_gva[0]),
            compact_va(p.pre_gva[0]),
            compact_va(p.pre_gva[1]),
            compact_va(p.pre_gva[1]),
            1,
            compact_va(p.pre_gva[2]) | (1 << 50),
            0,
            compact_va(pkt.vdm_ctrl_stream_base) & !3,
            compact_va(geo.layer_metadata),
            compact_va(geo.layer_metadata),
            0,
            0,
            0,
            0,
            0,
            0,
            0x8860,
            u64::from(geo.region_stride),
            u64::from(geo.region_stride),
            0x88,
            2 | (pkt.ppp_ctrl & 0x201),
            u64::from(geo.pixels),
            u64::from(geo.screen),
            geo.x_blocks,
            geo.y_blocks,
            u64::from(geo.blocks),
            u64::from(geo.tpc_stride),
            0x100,
            u64::from(geo.layer_mode),
            0,
            u64::MAX,
            u64::MAX,
            0,
            0x1c,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            8,
            0xff0000,
            u64::from(r.parameter_id),
            compact_va(p.scene_list_gva),
            compact_va(p.scene_list_gva),
            scratch_word,
            G16G_PTC,
            DUPM,
            u64::from(r.uuid),
            u64::from(r.uuid),
            u64::from(r.uuid),
            r.usc_base,
        ];
        for (i, (&sel, &v)) in CLASSIC_TA_SEL_G16G.iter().zip(val.iter()).enumerate() {
            put_u32(w, 0x40 + i * 12, sel);
            put_u64(w, 0x40 + i * 12 + 4, v);
        }
        66
    } else {
        let val: [u64; 74] = [
            0x200,
            compact_va(p.tilemap_gva),
            compact_va(p.tilemap_gva),
            0,
            0,
            compact_va(p.tpc_gva),
            compact_va(p.heap_gva) | (1 << 63),
            compact_va(p.heap_gva) | (1 << 63),
            TA_TILER_CFG,
            1,
            u64::from(geo.utile_config),
            pkt.ppp_multisamplectl,
            compact_va(p.pre_gva[0]),
            compact_va(p.pre_gva[0]),
            compact_va(p.pre_gva[1]),
            compact_va(p.pre_gva[1]),
            1,
            compact_va(p.pre_gva[2]) | (1 << 50),
            0,
            compact_va(pkt.vdm_ctrl_stream_base) & !3,
            0,
            0,
            0,
            1,
            0,
            compact_va(geo.layer_metadata),
            compact_va(geo.layer_metadata),
            0,
            0,
            0,
            0,
            4 * u64::from(r.pb_init_blocks),
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0x8860,
            u64::from(geo.region_stride),
            u64::from(geo.region_stride),
            0x88,
            2 | (pkt.ppp_ctrl & 0x201),
            u64::from(geo.pixels),
            u64::from(geo.screen),
            geo.x_blocks,
            geo.y_blocks,
            u64::from(geo.blocks),
            u64::from(geo.tpc_stride),
            0x100,
            u64::from(geo.layer_mode),
            0x1c,
            0x1c,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            8,
            0xff0000,
            G15S_TA_PTC,
            DUPM,
            u64::from(r.uuid),
            u64::from(r.uuid),
            u64::from(r.uuid),
            u64::from(r.parameter_id),
            compact_va(p.scene_list_gva),
            compact_va(p.scene_list_gva),
            scratch_word,
        ];
        for (i, (&sel, &v)) in CLASSIC_TA_SEL_G15S.iter().zip(val.iter()).enumerate() {
            put_u32(w, 0x40 + i * 12, sel);
            put_u64(w, 0x40 + i * 12 + 4, v);
        }
        74
    };

    put_u64(w, 0x04, r.counter[0]);
    put_u32(w, 0x0c, ctx);
    put_u64(w, 0x10, r.ta_notifier);
    put_u32(w, 0x18, r.parameter_id);
    put_u64(w, 0x20, r.pb_mgr);
    put_u64(w, 0x28, p.scene);
    put_u64(w, 0x30, p.scene + 0x100);
    put_u64(w, 0x740, p.ta_work_gva + 0x40);
    put_u16(w, 0x748, count);
    put_u16(w, 0x74a, count * 12);
    put_u64(w, 0x760, if is_g15s { p.tpc_gva } else { p.tpc_fw });
    put_u64(w, 0x768, geo.tpc_bytes);
    put_u64(w, 0x770, p.ta_seq);
    put_u32(w, 0x778, 0x300);
    put_u32(w, 0x77c, r.event[1]);
    put_u32(w, 0x780, target);
    put_u64(w, 0x7a8, compact_va(p.pre_gva[0]));
    classic_put_render_meta(w, 0x878, r, 0, target);
    put_u64(w, 0x8c8, p.scene + 0x600);
    put_u64(w, 0x8d0, p.scene + 0x608);
    put_u64(w, 0x8fe, r.uma_mgr);
    w[0x906] = 1;
    put_u64(w, 0x90f, r.uma_aux[0]);
    put_u64(w, 0x917, 1); /* 26B123 8-byte binding generation */

    let work = p.ta_work;
    put_u32(q, 0x000, 5); /* StartTA */
    put_u64(q, 0x014, work + 0x40);
    put_u64(q, 0x01c, r.pb_mgr);
    put_u64(q, 0x024, p.scene);
    put_u64(q, 0x02c, r.activity[0]);
    put_u64(q, 0x034, r.qinfo[0]);
    put_u64(q, 0x03c, work + 0x85c);
    put_u32(q, 0x044, ctx);
    put_u32(q, 0x048, 1);
    put_u32(q, 0x050, r.parameter_id);
    put_u64(q, 0x064, work + 0x784);
    put_u64(q, 0x06c, work + 0x8a8);
    put_u32(q, 0x07c, r.uuid);
    classic_put_inline_uma(q, 0x190, r, 0, !is_g15s);
    classic_put_render_ts(q, 0x1cc, work, r.qinfo[0], r.uuid, 0, 0x92f);

    let f = 0x268usize;
    put_u32(q, f, 6); /* FinalizeTA */
    put_u64(q, f + 0x04, p.scene);
    put_u64(q, f + 0x0c, r.pb_mgr);
    put_u64(q, f + 0x14, r.activity[0]);
    put_u64(q, f + 0x1c, r.qinfo[0]);
    put_u64(q, f + 0x24, work + 0x85c);
    put_u32(q, f + 0x2c, ctx);
    put_u64(q, f + 0x34, work + 0x784);
    put_u32(q, f + 0x40, r.uuid);
    put_u64(q, f + 0x48, r.fw_stamp[0]);
    put_u32(q, f + 0x50, target);
    put_u64(q, f + 0x78, p.ta_seq + 0x190);
    put_u32(q, f + 0x80, 0u32.wrapping_sub(f as u32));
    put_u64(q, f + 0x85, work + 0x91f);
    q[f + 0x8d] = if is_g15s { 0 } else { 1 };
    put_u32(q, f + 0x94, 0x4000_0002);
}

/// Wire-exact Classic 27.2 (26B123 G16G & G15S) Fragment descriptor (0xca0 B) + microsequence (0x380/0x340 B).
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_classic_fs_v26(
    w: &mut [u8],
    q: &mut [u8],
    is_g15s: bool,
    r: &ClassicRenderRefs,
    p: &ClassicPassRefs,
    pkt: &uapi::drm_aurora_pkt_render,
    geo: &ClassicGeometry,
    ctx: u32,
    target: u32,
) {
    const G16G_PTC: u64 = 0x20 | (0x40 << 16) | (0x60 << 32);
    const G15S_FS_PTC: u64 = 0x20 | (0x40 << 16) | (0x9f << 32);
    const DUPM: u64 = 1 | (2 << 32);
    const ISP_DEF: u64 = 0x10_0000;
    const ZLS_MASK: u64 = 0x0404_0404;

    w[..0xca0].fill(0);
    let seq_size: usize = if is_g15s { 0x340 } else { 0x380 };
    q[..seq_size].fill(0);

    let bg_va = r.usc_base.wrapping_add(u64::from(pkt.bg.usc_offset & !7));
    let eot_va = r.usc_base.wrapping_add(u64::from(pkt.eot.usc_offset & !7));
    let pbg_va = r
        .usc_base
        .wrapping_add(u64::from(pkt.partial_bg.usc_offset & !7));
    let peot_va = r
        .usc_base
        .wrapping_add(u64::from(pkt.partial_eot.usc_offset & !7));
    let bgobjvals = u64::from(isp_bgobjvals(pkt));
    let wh: u64 = (u64::from(pkt.height_px) << 32) | u64::from(pkt.width_px);
    let rt_win: u64 = 0xff0000 | (1 << 9);

    if !is_g15s {
        let val: [u64; 82] = [
            1,
            u64::from(geo.utile_config),
            pkt.eot.rsrc_spec,
            eot_va,
            pkt.bg.rsrc_spec,
            bg_va,
            u64::from(pkt.isp_merge_upper_x),
            u64::from(pkt.isp_merge_upper_y),
            0,
            0,
            0,
            0,
            pkt.ppp_multisamplectl,
            u64::from(geo.isp_blocks),
            u64::from(geo.isp_blocks),
            u64::from(geo.screen),
            0,
            rt_win,
            p.heap_gva & !63,
            pkt.isp_scissor_base & !3,
            pkt.isp_dbias_base & !3,
            u64::from(geo.isp_control),
            wh,
            ISP_DEF,
            u64::from(geo.tilebuffer_control),
            u64::from(pkt.isp_zls_pixels),
            u64::from(pkt.depth_clear_value),
            bgobjvals,
            pkt.isp_oclqry_base & !15,
            pkt.zls_ctrl,
            ZLS_MASK,
            0,
            pkt.depth_base,
            pkt.depth_base,
            pkt.stencil_base,
            pkt.stencil_base,
            0,
            0,
            0,
            0,
            u64::from(pkt.depth_stride_bytes),
            u64::from(pkt.depth_stride_bytes),
            u64::from(pkt.stencil_stride_bytes),
            u64::from(pkt.stencil_stride_bytes),
            pkt.depth_comp_base,
            u64::from(pkt.depth_comp_stride_bytes),
            pkt.depth_comp_base,
            u64::from(pkt.depth_comp_stride_bytes),
            pkt.stencil_comp_base,
            u64::from(pkt.stencil_comp_stride_bytes),
            pkt.stencil_comp_base,
            u64::from(pkt.stencil_comp_stride_bytes),
            p.tilemap_gva,
            geo.layer_metadata,
            u64::from(geo.region_stride) << 26,
            u64::from(geo.tile_mode),
            0,
            0,
            0,
            0x8860,
            p.aux_gva,
            p.aux_gva,
            0x1c,
            0,
            geo.native_tiles,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            8,
            G16G_PTC,
            DUPM,
            u64::from(r.uuid),
            u64::from(r.uuid),
            u64::from(r.uuid),
            u64::from(r.parameter_id),
            compact_va(p.scene_list_gva),
            r.usc_base,
        ];
        for (i, (&sel, &v)) in CLASSIC_FS_SEL_G16G.iter().zip(val.iter()).enumerate() {
            put_u32(w, 0x80 + i * 12, sel);
            put_u64(w, 0x80 + i * 12 + 4, v);
        }
    } else {
        let val: [u64; 82] = [
            1,
            u64::from(geo.utile_config),
            pkt.eot.rsrc_spec,
            eot_va,
            pkt.bg.rsrc_spec,
            bg_va,
            u64::from(pkt.isp_merge_upper_x),
            u64::from(pkt.isp_merge_upper_y),
            0,
            0,
            0,
            0,
            pkt.ppp_multisamplectl,
            u64::from(geo.isp_blocks),
            u64::from(geo.isp_blocks),
            u64::from(geo.screen),
            rt_win,
            p.heap_gva & !63,
            pkt.isp_scissor_base & !3,
            pkt.isp_dbias_base & !3,
            u64::from(geo.isp_control),
            wh,
            ISP_DEF,
            u64::from(geo.tilebuffer_control),
            u64::from(pkt.isp_zls_pixels),
            u64::from(pkt.depth_clear_value),
            bgobjvals,
            pkt.isp_oclqry_base & !15,
            pkt.zls_ctrl,
            ZLS_MASK,
            0,
            pkt.depth_base,
            pkt.depth_base,
            pkt.stencil_base,
            pkt.stencil_base,
            0,
            0,
            0,
            0,
            u64::from(pkt.depth_stride_bytes),
            u64::from(pkt.depth_stride_bytes),
            u64::from(pkt.stencil_stride_bytes),
            u64::from(pkt.stencil_stride_bytes),
            pkt.depth_comp_base,
            u64::from(pkt.depth_comp_stride_bytes),
            pkt.depth_comp_base,
            u64::from(pkt.depth_comp_stride_bytes),
            pkt.stencil_comp_base,
            u64::from(pkt.stencil_comp_stride_bytes),
            pkt.stencil_comp_base,
            u64::from(pkt.stencil_comp_stride_bytes),
            p.tilemap_gva,
            geo.layer_metadata,
            u64::from(geo.region_stride) << 26,
            u64::from(geo.tile_mode),
            0,
            0,
            0,
            0x8860,
            p.aux_gva,
            p.aux_gva,
            0x1c,
            0x1c,
            0,
            geo.native_tiles,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            8,
            u64::from(r.parameter_id),
            compact_va(p.scene_list_gva),
            G15S_FS_PTC,
            DUPM,
            u64::from(r.uuid),
            u64::from(r.uuid),
            u64::from(r.uuid),
        ];
        for (i, (&sel, &v)) in CLASSIC_FS_SEL_G15S.iter().zip(val.iter()).enumerate() {
            put_u32(w, 0x80 + i * 12, sel);
            put_u64(w, 0x80 + i * 12 + 4, v);
        }
    }

    put_u32(w, 0x00, 1);
    put_u64(w, 0x04, r.counter[1]);
    put_u32(w, 0x0c, ctx);
    put_u64(w, 0x14, p.fs_seq);
    put_u32(w, 0x1c, seq_size as u32);
    put_u64(w, 0x20, r.fs_notifier + 0x200);
    put_u64(w, 0x28, r.pb_mgr);
    put_u64(w, 0x30, p.scene);
    put_u64(w, 0x38, p.scene + 0x100);
    put_u64(w, 0x40, p.tilemap_gva);
    if !is_g15s {
        put_u32(w, 0x50, 1);
        put_u32(w, 0x54, geo.isp_blocks);
        put_u32(w, 0x60, geo.x_blocks as u32);
        put_u32(w, 0x64, geo.y_blocks as u32);
        put_u32(w, 0x68, geo.blocks);
    } else {
        put_u32(w, 0x48, 0x88);
        put_u32(w, 0x50, 1);
        put_u32(w, 0x54, geo.isp_blocks);
        put_u32(w, 0x68, pkt.isp_merge_upper_x);
        put_u32(w, 0x6c, pkt.isp_merge_upper_y);
    }
    put_u32(w, 0x78, geo.tiles);
    put_u64(w, 0x780, p.fs_work_gva + 0x80);
    put_u16(w, 0x788, 82);
    put_u16(w, 0x78a, 82 * 12);
    put_u64(w, 0x7a0, pkt.isp_dbias_base);
    put_u64(w, 0x7b0, pkt.isp_scissor_base);
    put_u64(w, 0x7c0, pkt.isp_oclqry_base);
    put_u64(w, 0x8f8, pkt.bg.rsrc_spec);
    put_u64(w, 0x900, bg_va);
    put_u64(w, 0x928, pkt.partial_bg.rsrc_spec);
    put_u64(w, 0x930, pbg_va);
    put_u64(w, 0x938, pkt.zls_ctrl);
    put_u64(w, 0x940, ZLS_MASK);
    put_u64(w, 0x948, pkt.depth_base);
    put_u64(w, 0x950, u64::from(pkt.depth_stride_bytes));
    put_u64(w, 0x958, u64::from(pkt.depth_comp_stride_bytes));
    put_u64(w, 0x960, pkt.depth_base);
    put_u64(w, 0x968, pkt.depth_base);
    put_u64(w, 0x970, pkt.depth_comp_base);
    put_u64(w, 0x978, pkt.stencil_base);
    put_u64(w, 0x980, u64::from(pkt.stencil_stride_bytes));
    put_u64(w, 0x988, u64::from(pkt.stencil_comp_stride_bytes));
    put_u64(w, 0x990, pkt.stencil_base);
    put_u64(w, 0x998, pkt.stencil_base);
    put_u64(w, 0x9a0, pkt.stencil_comp_base);
    put_u64(w, 0x9b8, u64::from(geo.tilebuffer_control));
    put_u64(w, 0x9c0, u64::from(geo.isp_control));
    put_u64(w, 0x9c8, wh);
    put_u64(w, 0x9d0, ISP_DEF);
    put_u64(w, 0x9d8, u64::from(geo.tile_mode));
    put_u64(w, 0x9f4, pkt.eot.rsrc_spec);
    put_u64(w, 0x9fc, eot_va);
    put_u64(w, 0xa14, pkt.partial_eot.rsrc_spec);
    put_u64(w, 0xa1c, peot_va);
    put_u64(
        w,
        0xa28,
        (bgobjvals << 32) | u64::from(pkt.depth_clear_value),
    );
    put_u64(w, 0xa50, u64::from(pkt.isp_zls_pixels));
    classic_put_render_meta(w, 0xbc0, r, 1, target);
    put_u64(w, 0xc10, p.scene + 0x620);
    put_u64(w, 0xc18, p.scene + 0x628);
    put_u64(w, 0xc46, r.uma_mgr);
    w[0xc4e] = 1;
    put_u64(w, 0xc57, r.uma_aux[1]);
    put_u64(w, 0xc5f, 1); /* 26B123 8-byte binding generation */
    w[0xc8b] = 1;

    let work = p.fs_work;
    let scene_field_off: u64 = if is_g15s { 0x4c } else { 0x54 };
    let ts_start: usize = if is_g15s { 0x1e4 } else { 0x1ec };
    let f: usize = if is_g15s { 0x280 } else { 0x288 };

    put_u32(q, 0x000, 7); /* StartFS */
    put_u64(q, 0x014, work + 0x80);
    put_u64(q, 0x01c, p.scene);
    put_u64(q, 0x024, r.activity[1]);
    put_u64(q, 0x02c, work + 0xb70);
    put_u64(q, 0x034, p.scene + scene_field_off);
    put_u64(q, 0x03c, work + 0xbb0);
    put_u64(q, 0x044, work + 0xbb4);
    put_u64(q, 0x04c, r.qinfo[1]);
    put_u64(q, 0x054, work);
    put_u32(q, 0x05c, ctx);
    put_u32(q, 0x060, 1);
    put_u32(q, 0x068, r.parameter_id);
    put_u64(q, 0x07c, work + 0xa58);
    put_u64(q, 0x084, work + 0xbf0);
    put_u32(q, 0x0a0, r.uuid);
    classic_put_inline_uma(q, 0x1b0, r, 1, !is_g15s);
    classic_put_render_ts(q, ts_start, work, r.qinfo[1], r.uuid, 1, 0xc77);

    put_u32(q, f, 8); /* FinalizeFS */
    put_u32(q, f + 0x04, r.uuid);
    put_u64(q, f + 0x0c, r.fw_stamp[1]);
    put_u32(q, f + 0x14, target);
    put_u64(q, f + 0x1c, p.scene);
    put_u64(q, f + 0x24, r.pb_mgr);
    put_u32(q, f + 0x2c, 1);
    put_u64(q, f + 0x30, r.activity[1]);
    put_u64(q, f + 0x38, work + 0xbb0);
    put_u64(q, f + 0x40, work + 0xbb4);
    put_u64(q, f + 0x48, work + 0xb70);
    put_u64(q, f + 0x50, r.qinfo[1]);
    put_u64(q, f + 0x58, work);
    put_u32(q, f + 0x60, ctx);
    put_u64(q, f + 0x64, work + 0xa58);
    put_u64(q, f + 0x98, p.fs_seq + 0x1b0);
    put_u32(q, f + 0xa0, 0u32.wrapping_sub(f as u32));
    put_u64(q, f + 0xa5, work + 0xc67);
    if is_g15s {
        put_u32(q, f + 0xad, r.event[1]);
        put_u32(q, f + 0xb4, 0x4000_0002);
    } else {
        put_u32(q, f + 0xad, 1);
        q[f + 0xb1] = 1;
        put_u32(q, f + 0xb2, r.event[1]);
        put_u32(q, f + 0xbc, 0x4000_0002);
    }
}

/* =========================================================================
 * Wire-Exact SKSM Render (TA + Fragment) Encoders (G17P HAL200 & M5 HAL300)
 * ========================================================================= */

pub(crate) const SKSM_TA_QOS_CLASS: u8 = 0x0c;
pub(crate) const SKSM_FS_QOS_CLASS: u8 = 0x18;
pub(crate) const SKSM_G17P_RENDER_BLOCKS: usize = 44;
pub(crate) const SKSM_PB_SCENES: usize = 0x50;
pub(crate) const SKSM_PB_FIRST_SCENE: usize = 1;

/// Firmware object identities, unique for the module's lifetime and never zero (stock
/// `ids::OBJECTS`, g17/ids.rs:9-57). A render graph takes one as the predecessor of its renders,
/// and each render two consecutive ones, fragment first.
static OBJECTS: AtomicU32 = AtomicU32::new(1);

/// Reserve `count` consecutive object IDs; the first of them, or `None` once they ran out.
fn reserve_objects(count: u32) -> Option<u32> {
    let mut old = OBJECTS.load(Ordering::Acquire);
    loop {
        let next = old.checked_add(count)?;
        match OBJECTS.compare_exchange_weak(old, next, Ordering::AcqRel, Ordering::Acquire) {
            Ok(_) => return Some(old),
            Err(current) => old = current,
        }
    }
}

/// A new render graph's object ID, the predecessor of each of its renders (stock
/// `Counter::object`, taken in g17/queue/render/memory.rs:681).
pub(crate) fn render_graph_object() -> Option<u32> {
    reserve_objects(1).filter(|&id| id != 0)
}

/// A render's tiling and fragment object-ID words, in the graph whose object is `predecessor`:
/// the predecessor in bits 63:32 and the render's own ID below, the fragment's first (stock
/// `Counter::render_pair` and `ObjectIds::word`, g17/ids.rs:41-56, g17/fw/mod.rs:93-99; taken for
/// every render, g17/queue/render.rs:778-784).
pub(crate) fn render_object_ids(predecessor: u32) -> Option<(u64, u64)> {
    let fragment = reserve_objects(2)?;
    if predecessor == 0 || fragment == 0 {
        return None;
    }
    let word = |current: u32| (u64::from(predecessor) << 32) | u64::from(current);
    Some((word(fragment + 1), word(fragment)))
}

/// Write SKSM viewport words (0x28 B) into the deflake / context-store buffer.
/// `ctrl` is `0x0c00` on G17P (at `+0x900`) and `0x3000` on M5 (at `stream_off + 0x40`).
pub(crate) fn encode_sksm_viewport(dst: &mut [u8], width: u32, height: u32, ctrl: u32) {
    fn half_f32(v: u32) -> u32 {
        let v = v.max(1);
        let hi = 31 - v.leading_zeros();
        let shift = 23u32.saturating_sub(hi);
        ((hi + 126) << 23) | ((v << shift) & 0x7f_ffff)
    }
    let w = width.max(1);
    let h = height.max(1);
    let x = half_f32(w);
    let y = half_f32(h);
    put_u32(dst, 0x00, ctrl);
    put_u32(dst, 0x04, 0x8000_0000 | (w.div_ceil(32) - 1));
    put_u32(dst, 0x08, h.div_ceil(32) - 1);
    put_u32(dst, 0x10, x);
    put_u32(dst, 0x14, x);
    put_u32(dst, 0x18, y);
    put_u32(dst, 0x1c, y | 0x8000_0000);
    put_u32(dst, 0x24, 0x3f80_0000);
}

/// Compute compact `(pm_scratch, pm_metric)` scene registers for `scene_idx`.
pub(crate) fn sksm_scene_registers(
    is_m5: bool,
    scene_idx: usize,
    scratch_gva: u64,
    metrics_client_gva: u64,
    scratch_slots: usize,
    scratch_stride: usize,
    metric_stride: usize,
) -> (u64, u64) {
    let scratch = compact_va(scratch_gva) + ((scene_idx % scratch_slots) * scratch_stride) as u64;
    if is_m5 {
        let metric = compact_va(metrics_client_gva) + (scene_idx * metric_stride) as u64;
        return (scratch, metric | 1);
    }
    let metric = metrics_client_gva + (scene_idx * metric_stride) as u64;
    let adjusted = metric
        + if (metric & (1u64 << 42)) == 0 {
            0x70_0000_0000
        } else {
            0
        };
    let pm_metric = (adjusted & 0x7f_ffff_fffe) | ((metric >> 3) & 0x80_0000_0000) | 1;
    (scratch, pm_metric)
}

/// Initialize a G17P (`0x48000` B) or M5 (`0xc000` B) Parameter Buffer graph.
#[allow(clippy::too_many_arguments)]
/// `(offset, bytes, 32 KiB pages per TVB block)` of the PB page list inside the PB graph.
/// This is the only part of the PB graph mapped into the client VM.
pub(crate) const fn sksm_pb_page_list_geometry(is_m5: bool) -> (usize, usize, usize) {
    if is_m5 {
        (0x8000, 0x4000, 16)
    } else {
        (0x8000, 0x10000, 4)
    }
}

/// G17P PB graph: block-table slots (stock `TVB_BLOCK_SLOTS`, `hw/t8140.rs`) and the firmware's
/// normal maximum in blocks (stock `NORMAL_MAX_BLOCKS`, `g17/fw/buffer.rs`).
pub(crate) const G17P_PB_BLOCK_SLOTS: usize = 0x0d1a;
pub(crate) const G17P_PB_NORMAL_BLOCKS: usize = 0x45e;
/// G17P PB graph: the page list, the inventory control (`total`, `committed` and firmware's
/// `read` cursor, modulo the block-table slots) and the block table (`first_page`, 0 per slot).
pub(crate) const G17P_PB_PAGE_LIST: usize = 0x8000;
pub(crate) const G17P_PB_CONTROL: usize = 0x20000;
pub(crate) const G17P_PB_BLOCK_TABLE: usize = 0x40000;
/// 32 KiB pages of one G17P tiler heap block.
const G17P_PB_BLOCK_PAGES: usize = 4;

#[inline]
fn get_u32(buf: &[u8], off: usize) -> u32 {
    u32::from_le_bytes([buf[off], buf[off + 1], buf[off + 2], buf[off + 3]])
}

/// What `encode_sksm_pb_growth` wrote: the inventory cursor the caller publishes in the PB
/// control (`total`, then `committed`) and, for an idle growth, the page count the pair's PB
/// descriptor is reloaded with.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct SksmPbGrowth {
    pub(crate) total: u32,
    pub(crate) pages: Option<u32>,
}

/// Add the tiler heap blocks at `added` to the G17P PB graph `pb` of a heap of `blocks` blocks,
/// as stock `Manager::prepare_growth` and `commit_growth` do (`g17/buffer.rs:1347-1520`), short of
/// the control cursors, which the caller publishes. Each block goes into the block table after
/// the inventory. An `idle` growth (no render in flight on the pair) also rebuilds the page list
/// from the read cursor over every block in the inventory and sets the state's page count,
/// producer, consumer and last page; a busy pair's firmware owns those and takes the new blocks
/// from the inventory. Nothing is written on error: `EINVAL` for cursors outside the block table,
/// an inventory not wholly committed or a block outside the compact window, `ENOSPC` when the
/// block table has no room (one slot stays empty, as in stock `Growth::with_capacity`).
pub(crate) fn encode_sksm_pb_growth(
    pb: &mut [u8],
    blocks: usize,
    added: &[u64],
    idle: bool,
) -> Result<SksmPbGrowth> {
    const SLOTS: usize = G17P_PB_BLOCK_SLOTS;
    const PAGES: usize = G17P_PB_BLOCK_PAGES;
    if pb.len() < G17P_PB_BLOCK_TABLE + SLOTS * 8 || added.is_empty() {
        return Err(EINVAL);
    }
    let total = get_u32(pb, G17P_PB_CONTROL) as usize;
    let committed = get_u32(pb, G17P_PB_CONTROL + 4) as usize;
    let read = get_u32(pb, G17P_PB_CONTROL + 8) as usize;
    if total >= SLOTS || committed != total || read >= SLOTS {
        return Err(EINVAL);
    }
    let retained = (total + SLOTS - read) % SLOTS;
    let available = retained + added.len();
    let target = blocks + added.len();
    if available >= SLOTS || target >= SLOTS {
        return Err(ENOSPC);
    }
    /* Every page of a block must have a 32-bit compact page number. */
    let page = |va: u64| -> Option<u32> {
        if va < COMPACT_USER_BASE || va % 0x8000 != 0 {
            return None;
        }
        u32::try_from(compact_va(va) / 0x8000)
            .ok()
            .filter(|p| p.checked_add(PAGES as u32 - 1).is_some())
    };
    if added.iter().any(|&va| page(va).is_none()) {
        return Err(EINVAL);
    }
    let slot_off = |ordinal: usize| G17P_PB_BLOCK_TABLE + ((read + ordinal) % SLOTS) * 8;
    if idle
        && (0..retained).any(|o| {
            get_u32(pb, slot_off(o))
                .checked_add(PAGES as u32 - 1)
                .is_none()
        })
    {
        return Err(EINVAL);
    }
    for (i, &va) in added.iter().enumerate() {
        let at = G17P_PB_BLOCK_TABLE + ((total + i) % SLOTS) * 8;
        put_u32(pb, at, page(va).unwrap_or(0));
        put_u32(pb, at + 4, 0);
    }
    let total = ((total + added.len()) % SLOTS) as u32;
    if !idle {
        return Ok(SksmPbGrowth { total, pages: None });
    }
    /* The inventory from the read cursor on: the retained blocks, then the added ones. */
    for ordinal in 0..available {
        let first = get_u32(pb, slot_off(ordinal));
        for p in 0..PAGES {
            put_u32(
                pb,
                G17P_PB_PAGE_LIST + (ordinal * PAGES + p) * 4,
                first + p as u32,
            );
        }
    }
    let pages = (target * PAGES) as u32;
    put_u32(pb, 0x34, pages);
    put_u32(pb, 0x3c, total);
    put_u32(pb, 0x40, read as u32);
    put_u32(pb, 0x54, pages - 1);
    Ok(SksmPbGrowth {
        total,
        pages: Some(pages),
    })
}

/// (Re)write the PB page list of PB graph `out`: zero it, then list every 32 KiB page of the
/// TVB blocks at `block_gvas`, as a fresh graph has it.
pub(crate) fn encode_sksm_pb_page_list(out: &mut [u8], is_m5: bool, block_gvas: &[u64]) {
    let (pages_off, page_bytes, pages_per_blk) = sksm_pb_page_list_geometry(is_m5);
    out[pages_off..pages_off + page_bytes].fill(0);
    for (idx, &bva) in block_gvas.iter().enumerate() {
        let first_pg = (compact_va(bva) / 0x8000) as u32;
        for pg in 0..pages_per_blk {
            put_u32(
                out,
                pages_off + (idx * pages_per_blk + pg) * 4,
                first_pg + (pg as u32),
            );
        }
    }
}

#[allow(clippy::too_many_arguments, clippy::type_complexity)]
pub(crate) fn encode_sksm_pb_graph(
    out: &mut [u8],
    is_m5: bool,
    fw_va: u64,
    page_list_client: u64,
    metrics_client: u64,
    metrics_fw: u64,
    block_gvas: &[u64],
    scratch_gva: u64,
    discard_gva: u64,
    buffer_id: u32,
) {
    let (
        pages_off,
        page_bytes,
        control_off,
        counter_off,
        scenes_off,
        blocks_off,
        total_bytes,
        block_bytes,
        pages_per_blk,
        capacity,
        normal_blocks,
        scratch_slots,
        scratch_stride,
        metric_stride,
    ): (
        usize,
        usize,
        usize,
        usize,
        usize,
        usize,
        usize,
        u32,
        usize,
        usize,
        usize,
        usize,
        usize,
        usize,
    ) = if is_m5 {
        (
            0x8000,
            0x4000,
            0x300,
            0x200,
            0x400,
            0x4000,
            0xc000,
            0x80000,
            16,
            66,
            22,
            SKSM_PB_SCENES,
            64,
            64,
        )
    } else {
        (
            G17P_PB_PAGE_LIST,
            0x10000,
            G17P_PB_CONTROL,
            0x28000,
            0x38000,
            G17P_PB_BLOCK_TABLE,
            0x48000,
            0x20000,
            G17P_PB_BLOCK_PAGES,
            G17P_PB_BLOCK_SLOTS,
            G17P_PB_NORMAL_BLOCKS,
            0x24,
            0x20,
            4,
        )
    };

    out[..total_bytes].fill(0);
    let scratch_off = compact_va(scratch_gva);
    let discard_off = compact_va(discard_gva);
    let pages = (block_gvas.len() * pages_per_blk) as u32;
    let max_pages = (capacity * pages_per_blk) as u32;
    let normal_pages = (normal_blocks * pages_per_blk) as u32;

    for (idx, &bva) in block_gvas.iter().enumerate() {
        put_u32(out, blocks_off + idx * 8, (compact_va(bva) / 0x8000) as u32);
    }
    encode_sksm_pb_page_list(out, is_m5, block_gvas);

    let stats_va = fw_va + (control_off + 0x40) as u64;
    for idx in 0..SKSM_PB_SCENES {
        let at = scenes_off + idx * 0x80;
        let m_off = (idx * metric_stride) as u64;
        put_u64(out, at, metrics_client + m_off);
        put_u64(out, at + 0x08, metrics_fw + m_off);
        put_u64(
            out,
            at + 0x28,
            scratch_off + ((idx % scratch_slots) * scratch_stride) as u64,
        );
        put_u64(out, at + 0x40, stats_va);
    }
    put_u64(out, scenes_off + SKSM_PB_FIRST_SCENE * 0x80 + 0x4c, 1); /* generation = 1 */

    /* Control (+0x20000 G17P / +0x300 M5) */
    put_u32(out, control_off, block_gvas.len() as u32);
    put_u32(out, control_off + 0x04, block_gvas.len() as u32);
    put_u32(out, control_off + 0x60, 1); /* reset = 1 */

    /* State (+0x00..0xc0) */
    put_u32(out, 0x0c, buffer_id);
    put_u64(out, 0x20, fw_va + pages_off as u64);
    put_u64(out, 0x28, page_list_client);
    put_u32(out, 0x30, page_bytes as u32);
    put_u32(out, 0x34, pages);
    put_u32(out, 0x38, capacity as u32);
    put_u32(out, 0x3c, block_gvas.len() as u32);
    put_u64(out, 0x44, fw_va + blocks_off as u64);
    put_u64(out, 0x4c, fw_va + control_off as u64);
    put_u32(out, 0x54, pages.saturating_sub(1));
    put_u32(out, 0x58, block_bytes);
    put_u64(out, 0x64, fw_va + counter_off as u64);
    put_u32(out, 0x7c, max_pages);
    put_u32(out, 0x80, normal_pages);
    put_u64(out, 0x84, discard_off);
}

/// Encode a 0x200-byte SKSM KickEntry for TA (`is_frag = false`) or Fragment (`is_frag = true`).
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_sksm_render_kick_entry(
    dst: &mut [u8],
    is_m5: bool,
    is_frag: bool,
    qid: u32,
    prio: u8,
    ts: u64,
    parent_ts: u64,
    extra_deps: &[(u32, u64, u64)],
    desc_fw_va: u64,
    desc_low_va: u64,
    queue_va: u64,
    qos_slot: u32,
    reg_ckpts: [Option<(u64, u8)>; 4],
    g17d: bool,
    common26: bool,
    ancestor: Option<u64>,
) {
    dst[..0x200].fill(0);
    let header = (ts << 2) | (u64::from(qid) << 42) | ((u64::from(prio)) << 59);
    put_u64(dst, 0x000, header);
    put_u64(dst, 0x010, desc_fw_va);
    put_u64(dst, 0x018, queue_va);

    let mut dep_count: u32 = 0;
    let mut dep_types: u64 = 0;
    for &(dep_qid, dep_ts, m5_class) in extra_deps.iter().take(30) {
        put_u64(
            dst,
            0x028 + (dep_count as usize) * 8,
            dep_ts | (u64::from(dep_qid) << 40),
        );
        if is_m5 {
            dep_types |= (m5_class & 3) << (dep_count * 2);
        }
        dep_count += 1;
    }
    /* Implicit same-queue parent always last */
    put_u64(
        dst,
        0x028 + (dep_count as usize) * 8,
        parent_ts | (u64::from(qid) << 40),
    );
    /* The fragment encoder's own class is 3; with the common 26A428 interface the self-parent
     * takes the completion class, as every dependency does there (stock
     * g17/queue/render.rs:1432-1441). */
    if is_m5 {
        let ptype: u64 = if is_frag && !common26 { 3 } else { 1 };
        dep_types |= ptype << (dep_count * 2);
    }
    dep_count += 1;
    /* With the G17D forms a fragment kick with history also names its parent's predecessor, in
     * class 1, after the self-parent (stock g17/queue/render.rs:1417-1430, kick.rs:927-932). */
    if let (true, Some(ts)) = (is_m5 && is_frag && g17d, ancestor) {
        put_u64(
            dst,
            0x028 + (dep_count as usize) * 8,
            ts | (u64::from(qid) << 40),
        );
        dep_types |= 1 << (dep_count * 2);
        dep_count += 1;
    }

    let dep_mask = (1u64 << dep_count) - 1;
    let qos_class = if is_frag {
        SKSM_FS_QOS_CLASS
    } else {
        SKSM_TA_QOS_CLASS
    };
    let dep_ctrl =
        dep_mask | (u64::from(qos_slot) << 32) | (u64::from(qos_class) << 40) | (0xffffu64 << 48);
    put_u64(dst, 0x020, dep_ctrl);

    /* Host-only M5 render kicks leave the event mask empty; with the G17D forms the tiling kick
     * waits on the entry-signal gate, event 254 (stock g17/queue/render.rs:1478-1484). */
    if is_m5 && !is_frag && g17d {
        put_u64(dst, 0x140, 1u64 << 62);
    }

    for (i, binding) in reg_ckpts.iter().enumerate() {
        if let Some((off, ckpt)) = *binding {
            let va = desc_low_va + off;
            let word = (va >> 5) | ((u64::from(ckpt)) << 43);
            put_u64(dst, 0x150 + i * 8, word);
        }
    }
    put_u64(dst, 0x178, 0x003f_ffff_ffff_ffff);
    if is_m5 {
        put_u64(dst, 0x180, dep_types);
    }
}

pub(crate) struct SksmRenderArgs<'a> {
    pub(crate) pkt: &'a uapi::drm_aurora_pkt_render,
    pub(crate) usc_exec_base: u64,
    pub(crate) context_id: u32,
    /// The context's allocation generation (`Vm::asid_generation`).
    pub(crate) context_generation: u8,
    pub(crate) pb_slot: u32,
    /// The cluster the render's pair runs on (`render_cluster_affinity`); M5 TA +0x1c.
    pub(crate) cluster_affinity: u32,
    pub(crate) fl_slot: u32,
    pub(crate) fl_ctrl_va: u64,
    pub(crate) kick_record_va: u64,
    pub(crate) pb_va: u64,
    pub(crate) scene_va: u64,
    pub(crate) scene_end_va: u64,
    pub(crate) pm_scratch: u64,
    pub(crate) pm_metric: u64,
    pub(crate) tilemap_va: u64,
    pub(crate) layermeta_va: u64,
    pub(crate) heapmeta_va: u64,
    pub(crate) tpc_va: u64,
    pub(crate) tpc_size: u64,
    pub(crate) gtp_va: [u64; 8],
    pub(crate) deflake_va: u64,
    pub(crate) ta_status_va: u64,
    pub(crate) fs_status_va: u64,
    pub(crate) fs_status_fw_va: u64,
    pub(crate) aux_fb_va: u64,
    pub(crate) ta_usage_fw_va: u64,
    pub(crate) fs_usage_fw_va: u64,
    pub(crate) timestamp_va: u64,
    pub(crate) ta_qid: u32,
    pub(crate) fs_qid: u32,
    pub(crate) ta_desc_low_va: u64,
    pub(crate) fs_desc_low_va: u64,
    pub(crate) ta_stamp_va: u64,
    pub(crate) ta_aux_stamp_va: u64,
    pub(crate) fs_stamp_va: u64,
    pub(crate) fs_aux_stamp_va: u64,
    pub(crate) ordinal: u64,
    pub(crate) ta_kick_ts: u64,
    pub(crate) fs_kick_ts: u64,
    pub(crate) pass_seq: u8,
    pub(crate) stamp_val: u32,
    pub(crate) sgx_2104: u32,
    pub(crate) sgx_210c: u32,
    pub(crate) num_clusters: u32,
    pub(crate) fragment_busy: bool,
    pub(crate) work_state_word: u32,
    /// The tiling and fragment object-ID words ([`render_object_ids`]).
    pub(crate) ta_ids: u64,
    pub(crate) fs_ids: u64,
    /// M5: the tiling and fragment stages' resource flags and thread-context caps
    /// (`RenderPlan::stages`, or `RENDER_DEFAULT_STAGES` without a plan).
    pub(crate) stages: [crate::resources::StagePlan; 2],
    /// M5: the board takes the G17D host encodings (`M5Board::g17d_forms`).
    pub(crate) g17d: bool,
    /// M5: the board's firmware reads the common 26A428 interface (`M5Board::common26`).
    pub(crate) common26: bool,
    /// M5: the render's mesh class (`resources::MESH_CLASS_*`), from its version-2 program list.
    pub(crate) mesh_class: u8,
    /// M5: the TA mesh rendering buffer register (0x1ca48) of a task-stage render, else 0.
    pub(crate) mesh_storage: u64,
}

/// The usage hint of an M5 tiling command, by the render's mesh class: an ordinary render, one
/// with a mesh stage, one with an API task stage (stock `mesh_class_usage_hint`,
/// g17/fw/m5/render.rs:401-413). It fills the seven bytes of the TA tail's descriptor value
/// after its first, the descriptor byte, which is 0 here (stock `tiling_descriptor_value`,
/// render_tail.rs:31-42).
pub(crate) const fn m5_tiling_usage_hint(mesh_class: u8) -> u64 {
    match mesh_class {
        crate::resources::MESH_CLASS_NONE => 0xc0c0,
        crate::resources::MESH_CLASS_MESH => 0x1_0ac0,
        _ => 0x1_2b40,
    }
}

/// A stage's thread-context control word (`0x0a5a1` tiling, `0x0a5a9` fragment): its cap above
/// `0x400020` (stock `render_registers.rs:158-161` `ptc_control`).
const fn ptc_control(maximum: u32) -> u64 {
    let maximum = if maximum == 0 { 0x60 } else { maximum };
    ((maximum as u64) << 32) | 0x40_0020
}

struct SksmRenderPassDerived {
    tiles_x: u64,
    tiles_y: u64,
    region_size: u64,
    macro_tiles: u64,
    utile_slots: u64,
    x_blocks_9: u64,
    y_blocks_9: u64,
    x_blocks_10: u64,
    y_blocks_10: u64,
    screen: u64,
    pixels: u64,
    macro_size: u64,
    utile_config: u64,
    tile_config: u64,
    layer_mode: u64,
    tib_blocks: u64,
    partial_zls_ctrl: u64,
    partial_zls_reload: u64,
    aux_fb_flags: u64,
    bg_va: u64,
    eot_va: u64,
    pbg_va: u64,
    peot_va: u64,
    stencil_clear: u32,
    samples_log2: u8,
}

impl SksmRenderPassDerived {
    fn compute(pkt: &uapi::drm_aurora_pkt_render, usc_base: u64) -> Self {
        let w = u64::from(pkt.width_px.max(1));
        let h = u64::from(pkt.height_px.max(1));
        let layers = u64::from(pkt.layers).max(1);
        let samples = u64::from(pkt.samples);
        let samples_log2 = (samples as u32).ilog2().min(3) as u8;
        let uw = if pkt.utile_width_px == 16 {
            16u64
        } else {
            32u64
        };
        let uh = if pkt.utile_height_px == 16 {
            16u64
        } else {
            32u64
        };
        let sample_sz = u64::from(pkt.sample_size_bytes).max(4);
        let empty = (pkt.render_flags
            & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES)
            != 0;
        let few = (pkt.render_flags
            & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES)
            != 0;
        let dbias_int =
            (pkt.render_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_DBIAS_IS_INT) != 0;

        let tiles_x = w.div_ceil(32);
        let tiles_y = h.div_ceil(32);
        let utiles_x = 32 / uw;
        let utiles_y = 32 / uh;
        let utiles = utiles_x * utiles_y;
        let mtile_x = align_up(tiles_x.div_ceil(4), 4);
        let mtile_y = align_up(tiles_y.div_ceil(4), 4);
        let macro_tiles = mtile_x * mtile_y;

        let utile_config = ((uw / 16) << 12) | ((uh / 16) << 14) | u64::from(samples_log2);
        let mut tile_config: u64 = 0x280;
        let mut layer_mode: u64 = (1 << 15) | (layers - 1);
        if layers > 1 {
            tile_config |= 1;
            layer_mode |= (1 << 14) | if empty { 1 << 13 } else { 1 << 12 };
        }
        if empty {
            tile_config |= 1 << 16;
        }
        let tib_blocks = (sample_sz * uw * uh * (1u64 << samples_log2)).div_ceil(2048);

        let mut pz = pkt.zls_ctrl & !((1 << 6) | (1 << 8) | (0xfu64 << 56));
        if pkt.depth_base != 0 {
            pz |= 1 << 19;
        }
        if pkt.depth_comp_base != 0 {
            pz |= 1 << 6;
        }
        if pkt.stencil_base != 0 {
            pz |= 1 << 18;
        }
        if pkt.stencil_comp_base != 0 {
            pz |= 1 << 8;
        }
        let mut pr = pz;
        if pkt.depth_base != 0 {
            pr |= 1 << 15;
        }
        if pkt.stencil_base != 0 {
            pr |= 1 << 14;
        }

        let mut aux_fb_flags: u64 = 0xc000;
        if dbias_int {
            aux_fb_flags |= 1 << 18;
        }
        if few {
            aux_fb_flags |= 1;
        }

        let stencil_clear = isp_bgobjvals(pkt);

        Self {
            tiles_x,
            tiles_y,
            region_size: (5 * macro_tiles * utiles).div_ceil(4),
            macro_tiles,
            utile_slots: 2 * macro_tiles * utiles,
            x_blocks_9: (3 * mtile_x) | ((2 * mtile_x) << 9) | (mtile_x << 18),
            y_blocks_9: (3 * mtile_y) | ((2 * mtile_y) << 9) | (mtile_y << 18),
            x_blocks_10: (3 * mtile_x) | ((2 * mtile_x) << 10) | (mtile_x << 20),
            y_blocks_10: (3 * mtile_y) | ((2 * mtile_y) << 10) | (mtile_y << 20),
            screen: ((tiles_y - 1) << 12) | (tiles_x - 1),
            pixels: (w - 1) | ((h - 1) << 16),
            macro_size: (mtile_y * utiles_y) | ((mtile_x * utiles_x) << 16),
            utile_config,
            tile_config,
            layer_mode,
            tib_blocks,
            partial_zls_ctrl: pz,
            partial_zls_reload: pr,
            aux_fb_flags,
            bg_va: usc_base.wrapping_add(u64::from(pkt.bg.usc_offset & !7)),
            eot_va: usc_base.wrapping_add(u64::from(pkt.eot.usc_offset & !7)),
            pbg_va: usc_base.wrapping_add(u64::from(pkt.partial_bg.usc_offset & !7)),
            peot_va: usc_base.wrapping_add(u64::from(pkt.partial_eot.usc_offset & !7)),
            stencil_clear,
            samples_log2,
        }
    }
}

/// Wire-exact G17P HAL200 (26A428) TA (0x9c0 B) + Fragment (0x2240 B) render descriptor encoder.
/// Returns `([ta_ckpts; 4], [fs_ckpts; 4])` for `encode_sksm_render_kick_entry`.
/// Up to four `(gpu va, flag)` entries an encoder reports for a kick entry.
pub(crate) type KickSlots = [Option<(u64, u8)>; 4];

pub(crate) fn encode_sksm_render_g17p(
    ta: &mut [u8],
    fs: &mut [u8],
    a: &SksmRenderArgs<'_>,
) -> (KickSlots, KickSlots) {
    let p = a.pkt;
    let d = SksmRenderPassDerived::compute(p, a.usc_exec_base);
    ta[..0x9c0].fill(0);
    fs[..0x2240].fill(0);

    let key = (u64::from(a.context_id) << 8) | u64::from(a.work_state_word & 0x3f);
    let tilemap = compact_va(a.tilemap_va);
    let layermeta = compact_va(a.layermeta_va);
    let heapmeta = compact_va(a.heapmeta_va) | (1u64 << 63);
    let tpc = compact_va(a.tpc_va);
    let deflake = compact_va(a.deflake_va) & 0xffff_ffff;
    let deflake_20 = compact_va(a.deflake_va + 0x20) & 0xffff_ffff;
    let deflake_2a0 = compact_va(a.deflake_va + 0x2a0) & 0xffff_ffff;
    let vdm = compact_va(p.vdm_ctrl_stream_base);

    /* ---- TA Descriptor (0x9c0 B, 73 registers at +0x60) ---- */
    put_u32(ta, 0x000, 0);
    put_u64(ta, 0x004, a.ordinal.wrapping_mul(2).wrapping_add(1));
    put_u32(ta, 0x00c, a.context_id);
    put_u64(ta, 0x010, a.kick_record_va);
    put_u32(ta, 0x018, a.pb_slot);
    put_u64(ta, 0x020, a.pb_va);
    put_u64(ta, 0x028, a.scene_va);
    put_u64(ta, 0x030, a.scene_end_va);
    put_u16(ta, 0x038, 71);
    put_u16(ta, 0x03a, 73);
    put_u16(ta, 0x03c, 73);
    put_u32(
        ta,
        0x048,
        (a.ordinal as u32).wrapping_add((a.ordinal / 2) as u32),
    );

    let n_ta = {
        let mut rw = RegWriter::new(ta, 0x060);
        rw.push(0x01748, 1);
        rw.push(0x10141, 0x200);
        rw.push(0x1c039, tilemap);
        rw.push(0x1c9c8, tilemap);
        rw.push(0x1c0a1, tpc);
        rw.push(0x1c031, heapmeta);
        rw.push(0x1c9c0, heapmeta);
        rw.push(0x1c051, 0x003a_0012_006b_0003);
        rw.push(0x1c061, 1);
        rw.push(0x10149, d.utile_config);
        rw.push(0x10139, p.ppp_multisamplectl);
        rw.push(0x10111, deflake_2a0);
        rw.push(0x1c9b0, deflake_2a0);
        rw.push(0x10119, deflake_20);
        rw.push(0x1c9b8, deflake_20);
        rw.push(0x1c958, 1);
        rw.push(0x1c950, deflake | (1u64 << 50));
        rw.push(0x1c930, 0);
        rw.push(0x1c880, vdm);
        rw.push(0x1c079, layermeta);
        rw.push(0x1c9d8, layermeta);
        rw.push(0x10151, 0);
        rw.push(0x1c199, 0);
        rw.push(0x1c1a1, 0);
        rw.push(0x1c1a9, 0);
        rw.push(0x1c1b1, 0);
        rw.push(0x1c1b9, 0);
        rw.push(0x1c8f8, 0x8860);
        rw.push(0x1c0b1, d.region_size);
        rw.push(0x1c850, d.region_size);
        rw.push(0x10131, p.ppp_multisamplectl);
        rw.push(0x10121, p.ppp_ctrl);
        rw.push(0x10129, d.pixels);
        rw.push(0x101b9, d.screen);
        rw.push(0x1c069, d.x_blocks_9);
        rw.push(0x1c071, d.y_blocks_9);
        rw.push(0x1c081, d.macro_tiles);
        rw.push(0x1c0a9, d.utile_slots);
        rw.push(0x10171, 0x100);
        rw.push(0x10169, d.layer_mode);
        rw.push(0x0a309, 0);
        rw.push(0x1c8e0, u64::MAX);
        rw.push(0x1c8e8, u64::MAX);
        rw.push(0x1c898, 0);
        rw.push(0x101e1, 0x1c);
        rw.push(0x1c9e8, d.layer_mode & 0x47ff);
        rw.push(0x1a099, 0);
        rw.push(0x1a0a1, 0);
        rw.push(0x1a069, 0);
        rw.push(0x1a071, 0);
        rw.push(0x1a0c9, 0);
        rw.push(0x1a0d1, 0);
        rw.push(0x101c9, 0);
        rw.push(0x0d471, 0);
        rw.push(0x1a0f1, 8);
        rw.push(0x10799, 0x00ff_0000);
        rw.push(0x1c830, u64::from(a.pb_slot));
        rw.push(0x1ca30, a.pm_scratch);
        rw.push(0x16c39, a.pm_scratch);
        rw.push(0x1c910, a.pm_metric);
        rw.push(0x0a5a1, 0x0060_0040_0020);
        rw.push(0x0d419, 0x0002_0000_0001);
        rw.push(0x1ca10, a.ta_ids);
        rw.push(0x014a1, a.ta_ids);
        rw.push(0x0a349, a.ta_ids);
        rw.push(0x10209, key);
        rw.push(0x1c9f0, key);
        rw.push(0x14320, key);
        rw.push(0x14308, u64::from(a.fl_slot));
        rw.push(0x14318, a.ta_status_va | 1);
        rw.push(0x01740, 1);
        rw.push(0x1c880, deflake_2a0);
        rw.push(0x1c898, 1);
        rw.count
    };
    put_u64(ta, 0x060 + 0x700, a.ta_desc_low_va + 0x060);
    put_u32(ta, 0x060 + 0x708, ((n_ta * 12) << 16) | n_ta);

    put_u64(ta, 0x780, a.tpc_va);
    put_u64(ta, 0x788, a.tpc_size);
    put_u32(ta, 0x79c, a.fs_qid);
    put_u32(ta, 0x7a0, a.stamp_val);
    put_u32(ta, 0x7a4, u32::from(a.fragment_busy));
    put_u64(ta, 0x7a8, a.fs_kick_ts & 0x00ff_ffff_ffff);
    ta[0x7b0] = a.pass_seq;
    ta[0x7b1] = a.pass_seq;
    put_u32(ta, 0x7d6, deflake_2a0 as u32);
    put_u32(ta, 0x86e, (a.ta_ids >> 32) as u32);
    put_u32(ta, 0x876, u32::MAX);
    put_u64(ta, 0x87a, p.sampler_heap);
    put_u32(ta, 0x882, p.sampler_count);
    put_u32(
        ta,
        0x886,
        if p.sampler_count == 0 {
            0
        } else {
            p.sampler_count.saturating_add(1)
        },
    );
    put_u32(ta, 0x892, 1);
    put_u64(ta, 0x8a6, a.ta_stamp_va);
    put_u64(ta, 0x8ae, a.ta_aux_stamp_va);
    put_u32(ta, 0x8b6, a.stamp_val);
    put_u32(ta, 0x8ba, a.ta_qid);
    put_u32(ta, 0x8c2, 1);
    put_u64(
        ta,
        0x8c6,
        (a.ta_kick_ts & 0x00ff_ffff_ffff) | (u64::from(a.pass_seq) << 40),
    );
    put_u64(ta, 0x8ce, a.ta_ids & 0xffff_ffff);
    put_u32(ta, 0x8d6, a.ordinal as u32);
    put_u64(ta, 0x8fe, a.timestamp_va);
    ta[0x932] = 0x44;
    put_u64(ta, 0x934, a.fl_ctrl_va);
    ta[0x93c] = 1;
    if a.ordinal == 0 {
        ta[0x93e] = 0xd0;
        ta[0x93f] = 0x91;
    }
    put_u64(ta, 0x945, a.ta_status_va);
    ta[0x94d] = a.context_generation;

    /* ---- Fragment Descriptor (0x2240 B, 4 arrays at +0xa0/+0x7c0/+0xee0/+0x1600) ---- */
    let mut tile_state = 0x3717fu64
        | (1u64 << 37)
        | ((d.utile_config & 0xf000) << 28)
        | ((d.tiles_x - 1) << 44)
        | ((d.tiles_y - 1) << 53);
    if p.layers > 1 {
        tile_state |= 1u64 << 32;
    }

    put_u32(fs, 0x000, 1);
    put_u64(fs, 0x004, a.ordinal.wrapping_mul(2));
    put_u32(fs, 0x00c, a.context_id);
    put_u64(fs, 0x020, a.kick_record_va);
    put_u64(fs, 0x028, a.pb_va);
    put_u64(fs, 0x030, a.scene_va);
    put_u64(fs, 0x038, a.scene_end_va);
    put_u64(fs, 0x040, a.tilemap_va);
    put_u64(fs, 0x048, p.ppp_multisamplectl);
    put_u32(fs, 0x050, 1u32 << d.samples_log2);
    put_u32(fs, 0x054, d.macro_size as u32);
    put_u32(fs, 0x068, p.isp_merge_upper_x);
    put_u32(fs, 0x06c, p.isp_merge_upper_y);
    put_u64(fs, 0x078, d.tiles_x * d.tiles_y);
    put_u16(fs, 0x080, 86);
    put_u16(fs, 0x082, 87);
    put_u16(fs, 0x084, 87);
    put_u16(fs, 0x088, 89);
    fs[0x090] = a.pass_seq;

    let n_f0 = {
        let mut rw = RegWriter::new(fs, 0x0a0);
        rw.push(0x01739, 1);
        rw.push(0x10009, d.utile_config);
        rw.push(0x15379, p.eot.rsrc_spec);
        rw.push(0x15381, d.eot_va);
        rw.push(0x15369, p.bg.rsrc_spec);
        rw.push(0x15371, d.bg_va);
        rw.push(0x15131, u64::from(p.isp_merge_upper_x));
        rw.push(0x15139, u64::from(p.isp_merge_upper_y));
        rw.push(0x100a1, 0);
        rw.push(0x15069, 0);
        rw.push(0x15071, 0);
        rw.push(0x16058, 0);
        rw.push(0x10019, p.ppp_multisamplectl);
        rw.push(0x100b1, d.macro_size);
        rw.push(0x16030, d.macro_size);
        rw.push(0x100d9, d.screen);
        rw.push(0x0a301, 0);
        rw.push(0x10791, 0x00ff_0000 | (1 << 9));
        rw.push(0x16098, a.heapmeta_va);
        rw.push(0x15109, p.isp_scissor_base);
        rw.push(0x15101, p.isp_dbias_base);
        rw.push(0x15021, d.aux_fb_flags);
        rw.push(
            0x15211,
            (u64::from(p.height_px) << 32) | u64::from(p.width_px),
        );
        rw.push(0x15049, 0x10_0000);
        rw.push(0x10051, d.tib_blocks);
        rw.push(0x15321, u64::from(p.isp_zls_pixels));
        rw.push(0x15301, u64::from(p.depth_clear_value));
        rw.push(0x15309, u64::from(d.stencil_clear));
        rw.push(0x15311, p.isp_oclqry_base);
        rw.push(0x15319, p.zls_ctrl);
        rw.push(0x15349, 0x0404_0404);
        rw.push(0x15351, 0);
        rw.push(0x15329, p.depth_base);
        rw.push(0x15331, p.depth_base);
        rw.push(0x15339, p.stencil_base);
        rw.push(0x15341, p.stencil_base);
        rw.push(0x15231, 0);
        rw.push(0x15221, 0);
        rw.push(0x15239, 0);
        rw.push(0x15229, 0);
        rw.push(0x15401, u64::from(p.depth_stride_bytes));
        rw.push(0x15421, u64::from(p.depth_stride_bytes));
        rw.push(0x15409, u64::from(p.stencil_stride_bytes));
        rw.push(0x15429, u64::from(p.stencil_stride_bytes));
        rw.push(0x153c1, p.depth_comp_base);
        rw.push(0x15411, u64::from(p.depth_comp_stride_bytes));
        rw.push(0x153c9, p.depth_comp_base);
        rw.push(0x15431, u64::from(p.depth_comp_stride_bytes));
        rw.push(0x153d1, p.stencil_comp_base);
        rw.push(0x15419, u64::from(p.stencil_comp_stride_bytes));
        rw.push(0x153d9, p.stencil_comp_base);
        rw.push(0x15439, u64::from(p.stencil_comp_stride_bytes));
        rw.push(0x16429, a.tilemap_va);
        rw.push(0x16060, a.layermeta_va);
        rw.push(0x16431, (4 * d.region_size) << 24);
        rw.push(0x10039, d.tile_config);
        rw.push(0x16020, 0);
        rw.push(0x16451, 0);
        rw.push(0x15359, 0);
        rw.push(0x100b8, 0x8860);
        rw.push(0x16461, a.aux_fb_va);
        rw.push(0x16090, a.aux_fb_va);
        rw.push(0x101e9, 0x1c);
        rw.push(0x160a8, 0);
        rw.push(0x16068, tile_state);
        rw.push(0x1a0a9, 0);
        rw.push(0x1a0b1, 0);
        rw.push(0x1a079, 0);
        rw.push(0x1a081, 0);
        rw.push(0x1a0d9, 0);
        rw.push(0x1a0e1, 0);
        rw.push(0x101c1, 0);
        rw.push(0x0d469, 0);
        rw.push(0x1a0f9, 8);
        rw.push(0x0a5a9, 0x0060_0040_0020);
        rw.push(0x0d429, 0x0002_0000_0001);
        rw.push(0x160e0, a.fs_ids);
        rw.push(0x01499, a.fs_ids);
        rw.push(0x0a341, a.fs_ids);
        rw.push(0x1c838, u64::from(a.pb_slot));
        rw.push(0x1ca28, a.pm_scratch);
        rw.push(0x10211, key);
        rw.push(0x10420, key);
        rw.push(0x14048, u64::from(a.fl_slot));
        rw.push(0x14080, a.fs_status_va | 1);
        rw.push(0x01731, 1);
        rw.push(0x16020, 1);
        rw.push(0x16020, 0);
        rw.push(0x16068, 0x4_0000);
        rw.count
    };
    put_u64(fs, 0x0a0 + 0x700, a.fs_desc_low_va + 0x0a0);
    put_u32(fs, 0x0a0 + 0x708, ((n_f0 * 12) << 16) | n_f0);

    let n_f1 = {
        let mut rw = RegWriter::new(fs, 0x7c0);
        rw.push(0x15379, p.partial_eot.rsrc_spec);
        rw.push(0x15381, d.peot_va);
        rw.push(0x10039, d.tile_config);
        rw.push(0x15359, 0x20);
        rw.push(0x15331, p.depth_base);
        rw.push(0x153c9, p.depth_comp_base);
        rw.push(0x15341, p.stencil_base);
        rw.push(0x153d9, p.stencil_comp_base);
        rw.push(0x15421, u64::from(p.depth_stride_bytes));
        rw.push(0x15431, u64::from(p.depth_comp_stride_bytes));
        rw.push(0x15429, u64::from(p.stencil_stride_bytes));
        rw.push(0x15439, u64::from(p.stencil_comp_stride_bytes));
        rw.push(0x15221, 0);
        rw.push(0x15229, 0);
        rw.push(0x15319, d.partial_zls_ctrl);
        rw.push(0x15349, 0x0404_0404);
        rw.count
    };
    put_u64(fs, 0x7c0 + 0x700, a.fs_desc_low_va + 0x7c0);
    put_u32(fs, 0x7c0 + 0x708, ((n_f1 * 12) << 16) | n_f1);

    let n_f2 = {
        let mut rw = RegWriter::new(fs, 0xee0);
        rw.push(0x15379, p.partial_eot.rsrc_spec);
        rw.push(0x15381, d.peot_va);
        rw.push(0x15369, p.partial_bg.rsrc_spec);
        rw.push(0x15371, d.pbg_va);
        rw.push(0x10039, d.tile_config & !(1u64 << 16));
        rw.push(0x15359, 0x20);
        rw.push(0x15331, p.depth_base);
        rw.push(0x153c9, p.depth_comp_base);
        rw.push(0x15341, p.stencil_base);
        rw.push(0x153d9, p.stencil_comp_base);
        rw.push(0x15421, u64::from(p.depth_stride_bytes));
        rw.push(0x15431, u64::from(p.depth_comp_stride_bytes));
        rw.push(0x15429, u64::from(p.stencil_stride_bytes));
        rw.push(0x15439, u64::from(p.stencil_comp_stride_bytes));
        rw.push(0x15221, 0);
        rw.push(0x15229, 0);
        rw.push(0x15309, u64::from(d.stencil_clear));
        rw.push(0x15329, p.depth_base);
        rw.push(0x153c1, p.depth_comp_base);
        rw.push(0x15339, p.stencil_base);
        rw.push(0x153d1, p.stencil_comp_base);
        rw.push(0x15319, d.partial_zls_reload);
        rw.push(0x15349, 0x0404_0404);
        rw.count
    };
    put_u64(fs, 0xee0 + 0x700, a.fs_desc_low_va + 0xee0);
    put_u32(fs, 0xee0 + 0x708, ((n_f2 * 12) << 16) | n_f2);

    let n_f3 = {
        let mut rw = RegWriter::new(fs, 0x1600);
        rw.push(0x15369, p.partial_bg.rsrc_spec);
        rw.push(0x15371, d.pbg_va);
        rw.push(0x10039, d.tile_config | (1u64 << 16));
        rw.push(0x15309, u64::from(d.stencil_clear));
        rw.push(0x15329, p.depth_base);
        rw.push(0x153c1, p.depth_comp_base);
        rw.push(0x15339, p.stencil_base);
        rw.push(0x153d1, p.stencil_comp_base);
        rw.push(0x15319, d.partial_zls_reload);
        rw.push(0x15349, 0x0404_0404);
        rw.count
    };
    put_u64(fs, 0x1600 + 0x700, a.fs_desc_low_va + 0x1600);
    put_u32(fs, 0x1600 + 0x708, ((n_f3 * 12) << 16) | n_f3);

    put_u64(fs, 0x1d20, p.isp_dbias_base);
    put_u64(fs, 0x1d30, p.isp_scissor_base);
    put_u64(fs, 0x1d40, p.isp_oclqry_base);
    put_u64(fs, 0x1e78, p.bg.rsrc_spec);
    put_u64(fs, 0x1e80, d.bg_va);
    put_u64(fs, 0x1ea8, p.partial_bg.rsrc_spec);
    put_u64(fs, 0x1eb0, d.pbg_va);
    put_u32(fs, 0x1ec0, 0x0404_0404);
    put_u64(fs, 0x1f38, d.tib_blocks);
    put_u64(fs, 0x1f40, d.aux_fb_flags);
    put_u32(fs, 0x1f48, p.width_px);
    put_u32(fs, 0x1f4c, p.height_px);
    put_u64(fs, 0x1f50, 0x10_0000);
    put_u64(fs, 0x1f58, d.tile_config);
    put_u32(fs, 0x1f78, p.eot.rsrc_spec as u32);
    put_u64(fs, 0x1f7c, d.eot_va);
    put_u32(fs, 0x1f98, p.partial_eot.rsrc_spec as u32);
    put_u64(fs, 0x1f9c, d.peot_va);
    put_u32(fs, 0x1fa8, p.depth_clear_value);
    put_u64(fs, 0x1fac, (d.tib_blocks << 33) | 0x300);

    put_u32(fs, 0x2104, a.sgx_2104);
    put_u32(fs, 0x2108, (a.fs_ids >> 32) as u32);
    put_u32(fs, 0x210c, a.sgx_210c);
    put_u32(fs, 0x2110, u32::MAX);
    put_u32(fs, 0x2124, 1);
    put_u32(fs, 0x2128, 1);
    put_u64(fs, 0x2140, a.fs_stamp_va);
    put_u64(fs, 0x2148, a.fs_aux_stamp_va);
    put_u32(fs, 0x2150, a.stamp_val);
    put_u32(fs, 0x2154, a.fs_qid);
    put_u32(fs, 0x215c, 1);
    put_u64(
        fs,
        0x2160,
        (a.fs_kick_ts & 0x00ff_ffff_ffff) | (u64::from(a.pass_seq) << 40),
    );
    put_u64(fs, 0x2168, a.fs_ids & 0xffff_ffff);
    put_u32(fs, 0x2170, a.ordinal as u32);
    put_u64(fs, 0x2198, a.timestamp_va);
    put_u64(fs, 0x21a0, a.timestamp_va + 8);
    fs[0x21cc] = 0x53;
    put_u64(fs, 0x21ce, a.fl_ctrl_va);
    fs[0x21d6] = 1;
    put_u64(fs, 0x21d7, a.fs_status_va);
    put_u64(fs, 0x21df, a.fs_status_fw_va);
    fs[0x21e7] = a.context_generation;
    fs[0x2208] = 1;
    fs[0x220c] = 1;
    fs[0x222d] = 1;

    (
        [Some((0x060, 71)), None, None, None],
        [
            Some((0x0a0, 86)),
            Some((0x7c0, 16)),
            Some((0xee0, 23)),
            Some((0x1600, 10)),
        ],
    )
}

/// Wire-exact M5 HAL300 (J714 26A428) TA (0x9a0 B) + Fragment (0x2240 B) render descriptor encoder.
pub(crate) fn encode_sksm_render_m5(
    ta: &mut [u8],
    fs: &mut [u8],
    a: &SksmRenderArgs<'_>,
) -> (KickSlots, KickSlots) {
    let p = a.pkt;
    let d = SksmRenderPassDerived::compute(p, a.usc_exec_base);
    ta[..0x9a0].fill(0);
    fs[..0x2240].fill(0);
    /* With the G17D forms the tiler asks the host for parameter-buffer blocks when the buffer
     * runs out instead of rendering partially, and the fragment command's pass flag is 1 in every
     * ordinary pass (stock g17/fw/m5/render_registers.rs:663-672; render.rs:475, 590). */
    if a.g17d {
        put_u32(ta, 0x892, 1);
        put_u32(fs, 0x20fc, 1);
    }

    let key = (u64::from(a.context_id) << 8) | u64::from(a.work_state_word & 0x3f);
    /* The context token: the context above its allocation generation (stock `context_token`,
     * g17/fw/m5/render_tail.rs). */
    let ctx_token = (u64::from(a.context_id) << 58) | u64::from(a.context_generation);
    let clusters = a.num_clusters.max(1);
    let few_primitives =
        (p.render_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES) != 0;
    let groups = if few_primitives { 1 } else { clusters };
    let min_free_tvb: u64 = 32 + 16 * u64::from(clusters);
    let (seg_ctrl, seg_idx): (u64, u64) = match groups {
        1 => (1, 0),
        2 => (0x0020_0440, 4),
        4 => (0x0028_0540, 4),
        8 => (0x0030_0640, 4),
        _ => (0x0020_0440, 4),
    };
    let disp_ctrl: u64 = if clusters > 4 {
        0x10c0_88fc
    } else {
        0x10c0_8860
    };
    let frag_disp: u64 = if clusters > 4 { 0x88fc } else { 0x8860 };

    /* ContextStore offsets (2-cluster default on M5 Pro, 4-cluster on M5 Max) */
    let (aux_off, stream_off): (u64, u64) = if clusters == 4 {
        (0x140, 0xfc0)
    } else if clusters >= 8 {
        (0x240, 0x1c40)
    } else {
        (0xc0, 0x980)
    };
    let tilemap = compact_va(a.tilemap_va);
    let layermeta = compact_va(if p.layers == 1 {
        a.heapmeta_va
    } else {
        a.layermeta_va
    });
    let heapmeta = compact_va(a.heapmeta_va) | (1u64 << 63);
    let tpc = compact_va(a.tpc_va);
    let gtp = |i: usize| -> u64 {
        if groups < 2 || a.gtp_va[i] == 0 {
            0
        } else {
            compact_va(a.gtp_va[i])
        }
    };
    let deflake_base = compact_va(a.deflake_va);
    let deflake_aux = deflake_base + aux_off;
    let deflake_stream = deflake_base + stream_off;
    let vdm = compact_va(p.vdm_ctrl_stream_base);

    let isp_sample_ctrl: u64 = {
        let s = 1u32 << d.samples_log2;
        if s <= 1 {
            0
        } else {
            let sb = (u32::from(p.sample_size_bytes).max(8) + 7) & !7;
            let groups = sb.div_ceil(32);
            let uw = if p.utile_width_px == 16 { 16u32 } else { 32u32 };
            let uh = if p.utile_height_px == 16 {
                16u32
            } else {
                32u32
            };
            let units = (uw >> 3) * (uh >> 2) * groups;
            let v = match s {
                2 => units.max(8) >> 3,
                4 => units >> 1,
                8 => units,
                _ => 0,
            };
            let v = if s == 2 && uw == 16 && uh == 16 {
                v
            } else {
                v >> 1
            };
            u64::from(v & 0x1f) << 16
        }
    };
    let m5_aux_flags: u64 = 0x10_c000
        | u64::from(
            (p.render_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES) != 0,
        )
        | (u64::from(
            (p.render_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_DBIAS_IS_INT) != 0,
        ) << 18);
    let empty_flag =
        (p.render_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES) != 0;
    let m5_main_tile_cfg = d.tile_config
        | (u64::from(!empty_flag) << 17)
        | (u64::from(
            p.depth_base != 0 && ((p.zls_ctrl & (1 << 15)) != 0 || (p.zls_ctrl & (1 << 19)) == 0),
        ) << 18)
        | (u64::from(
            p.stencil_base != 0 && ((p.zls_ctrl & (1 << 14)) != 0 || (p.zls_ctrl & (1 << 18)) == 0),
        ) << 19);

    let m5_tile_state: u64 = 0x20_0003_6011
        | ((d.tiles_x - 1) << 42)
        | ((d.tiles_y - 1) << 52)
        | ((d.utile_config & 0xf000) << 26)
        | if p.layers > 1 { 1u64 << 32 } else { 0 };

    /* ---- M5 TA Descriptor (0x9a0 B, 92 registers at +0x60) ---- */
    /* The common 26A428 interface's program, as macOS 27.0 writes it on the J813, keeps its own
     * 0x1748/0x1740 bracket and writes none of the tiler parameter sub-buffer registers (stock
     * `tiling_with_scratch_into`, g17/fw/m5/render_registers.rs:372-376, 403-430): 82 registers. */
    let sub_buffers = !a.common26;
    let n_ta = {
        let mut rw = RegWriter::new(ta, 0x060);
        if a.common26 {
            rw.push(0x1748, 1);
        }
        rw.push(0x10141, 0x200);
        rw.push(0x1c039, tilemap);
        rw.push(0x1c9c8, tilemap);
        if sub_buffers {
            rw.push(0x1c041, gtp(1));
            rw.push(0x1c9d0, gtp(1));
        }
        rw.push(0x1c0a1, tpc);
        rw.push(0x1c031, heapmeta);
        rw.push(0x1c9c0, heapmeta);
        rw.push(0x1c051, 0x003a_0012_006b_0003);
        rw.push(0x1c061, 1);
        rw.push(0x10149, d.utile_config);
        rw.push(0x10139, p.ppp_multisamplectl);
        rw.push(0x10111, deflake_stream);
        rw.push(0x1c9b0, deflake_stream);
        rw.push(0x10119, deflake_aux);
        rw.push(0x1c9b8, deflake_aux);
        rw.push(0x1c958, 1);
        rw.push(0x1c950, deflake_base | (1u64 << 50));
        rw.push(0x1c930, 0);
        rw.push(0x1c880, vdm);
        if sub_buffers {
            rw.push(0x1c948, gtp(4));
            rw.push(0x1c888, gtp(5));
            rw.push(0x1c890, seg_ctrl);
            rw.push(0x1c918, seg_idx);
        }
        rw.push(0x1c079, layermeta);
        rw.push(0x1c9d8, layermeta);
        if sub_buffers {
            rw.push(0x1c089, gtp(2));
            rw.push(0x1c9e0, gtp(2));
            rw.push(0x16c41, gtp(6) & !0x7f);
            rw.push(0x1ca40, gtp(6) & !0x7f);
            rw.push(0x1c9a8, min_free_tvb);
            rw.push(0x1c920, gtp(7) & !0x3f);
        }
        rw.push(0x10151, 0);
        rw.push(0x1c199, 0);
        rw.push(0x1c1a1, 0);
        rw.push(0x1c1a9, 0);
        rw.push(0x1c1b1, 0);
        rw.push(0x1c1b9, 0);
        rw.push(0x0d499, a.stages[0].resource_flags);
        rw.push(0x0d419, 0x2_0000_0001);
        rw.push(0x0a5a1, ptc_control(a.stages[0].ptc_max));
        rw.push(0x1c8f8, disp_ctrl);
        rw.push(0x1c0b1, d.region_size);
        rw.push(0x1c850, d.region_size);
        rw.push(0x10131, 0x88);
        rw.push(0x10121, p.ppp_ctrl);
        rw.push(0x10129, d.pixels);
        rw.push(0x101b9, d.screen);
        rw.push(0x1c069, d.x_blocks_10);
        rw.push(0x1c071, d.y_blocks_10);
        rw.push(0x1c081, d.macro_tiles);
        rw.push(0x1c0a9, d.utile_slots);
        rw.push(0x1ca50, d.screen);
        rw.push(0x1ca58, d.utile_config);
        rw.push(0x1ca60, 0x200);
        rw.push(0x1ca70, d.x_blocks_10);
        rw.push(0x1ca78, d.y_blocks_10);
        rw.push(0x1ca68, d.macro_tiles);
        rw.push(0x10171, 0x100);
        rw.push(0x10169, d.layer_mode);
        rw.push(0x1c8e0, u64::MAX);
        rw.push(0x1c8e8, u64::MAX);
        rw.push(0x1c898, 0x700);
        rw.push(0x101e1, 0x1c);
        rw.push(0x1c9e8, d.layer_mode & 0x47ff);
        rw.push(0x1a099, 0);
        rw.push(0x1a0a1, 0);
        rw.push(0x1a069, 0);
        rw.push(0x1a071, 0);
        rw.push(0x1a0c9, 0);
        rw.push(0x1a0d1, 0);
        rw.push(0x101c9, 0);
        rw.push(0x0d471, 0);
        rw.push(0x1a0f1, 8);
        rw.push(0x1a149, 0);
        rw.push(0x10799, 0x00ff_0000);
        /* A task-stage render's mesh rendering buffer follows the scratch-window register, also
         * in the G17D forms (stock `tiling_with_scratch_into`, render_registers.rs:403-436). */
        if a.mesh_storage != 0 {
            rw.push(0x1ca48, a.mesh_storage);
        }
        rw.push(0x1c830, u64::from(a.pb_slot));
        rw.push(0x1ca30, a.pm_scratch);
        rw.push(0x16c39, a.pm_scratch);
        rw.push(0x1c910, a.pm_metric);
        rw.push(0x1ca10, a.ta_ids);
        rw.push(0x014a1, a.ta_ids);
        rw.push(0x0a349, a.ta_ids);
        rw.push(0x0a739, 0);
        rw.push(0x10209, key);
        rw.push(0x1c9f0, key);
        rw.push(0x14320, key);
        rw.push(0x14308, u64::from(a.fl_slot));
        rw.push(0x14318, a.ta_status_va | 1);
        if a.common26 {
            rw.push(0x1740, 1);
        }
        rw.push(0x0a739, 0);
        rw.push(0x1c880, deflake_stream);
        rw.push(0x1c898, 0x701);
        rw.count
    };
    let ta_rce = (n_ta - 3) as u16;
    put_u32(ta, 0x000, 0);
    put_u64(ta, 0x004, a.ordinal.wrapping_mul(2).wrapping_add(1));
    put_u32(ta, 0x00c, a.context_id);
    put_u64(ta, 0x010, a.kick_record_va);
    put_u32(ta, 0x018, a.pb_slot);
    /* The pair's cluster (stock `ta_word_a`, g17/fw/m5/render.rs:442; set from the pair's
     * `cluster_affinity`, g17/queue/render/m5_render_submission.rs:306). */
    put_u32(ta, 0x01c, a.cluster_affinity);
    put_u64(ta, 0x020, a.pb_va);
    put_u64(ta, 0x028, a.scene_va);
    put_u64(ta, 0x030, a.scene_end_va);
    put_u16(ta, 0x038, ta_rce);
    put_u16(ta, 0x03a, n_ta as u16);
    put_u16(ta, 0x03c, n_ta as u16);
    put_u64(ta, 0x060 + 0x700, a.ta_desc_low_va + 0x060);
    put_u32(ta, 0x060 + 0x708, n_ta);
    put_u64(ta, 0x780, a.tpc_va);
    put_u64(ta, 0x788, a.tpc_size);
    put_u32(ta, 0x79c, a.fs_qid);
    put_u32(ta, 0x7a0, a.stamp_val);
    put_u32(ta, 0x7a4, u32::from(a.fragment_busy));
    put_u64(ta, 0x7a8, a.fs_kick_ts & 0x00ff_ffff_ffff);
    ta[0x7b0] = a.pass_seq;
    ta[0x7b1] = a.pass_seq;
    put_u64(ta, 0x7d6, deflake_stream);
    put_u64(ta, 0x85e, 0x700); /* dispatch mirror */
    put_u32(ta, 0x86e, (a.ta_ids >> 32) as u32);
    put_u32(ta, 0x876, u32::MAX);
    put_u32(
        ta,
        0x89a,
        u32::from(
            (p.render_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_SHADER_WRITES) != 0,
        ),
    );
    put_u64(ta, 0x8a6, a.ta_stamp_va);
    put_u64(ta, 0x8ae, a.ta_aux_stamp_va);
    put_u32(ta, 0x8b6, a.stamp_val);
    put_u32(ta, 0x8ba, a.ta_qid);
    put_u32(ta, 0x8be, 0);
    put_u64(
        ta,
        0x8c6,
        (a.ta_kick_ts & 0x00ff_ffff_ffff) | (u64::from(a.pass_seq) << 40),
    );
    put_u64(ta, 0x8ce, a.ta_ids & 0xffff_ffff);
    put_u64(ta, 0x8fe, a.timestamp_va);
    put_u64(ta, 0x906, a.timestamp_va + 8);
    put_u64(ta, 0x92e, a.fl_ctrl_va);
    ta[0x936] = 1;
    put_u64(ta, 0x937, m5_tiling_usage_hint(a.mesh_class) << 8);
    put_u64(ta, 0x93f, a.ta_usage_fw_va);
    put_u64(ta, 0x947, ctx_token);

    let stencil_word: u64 = u64::from(d.stencil_clear | 0x300);

    /* ---- M5 Fragment Descriptor (0x2240 B, 92 main + 17 store + 24 resume + 12 load) ---- */
    /* The common 26A428 interface's main program writes no 0x160a8 before either tile write and
     * 0xa741 = 0 at entry, as macOS 27.0 does on the J813: 90 registers (stock
     * `fragment_main_forms_into` and `Workspace::write`, g17/fw/m5/render_registers.rs:461-490,
     * 597-607). */
    let n_f0 = {
        let mut rw = RegWriter::new(fs, 0x0a0);
        rw.push(0x01739, 1);
        rw.push(0x10009, d.utile_config);
        rw.push(0x15379, p.eot.rsrc_spec);
        rw.push(0x15381, d.eot_va);
        rw.push(0x153b1, p.eot.rsrc_spec << 32);
        rw.push(0x153b9, d.eot_va);
        rw.push(0x15369, p.bg.rsrc_spec);
        rw.push(0x15371, d.bg_va);
        rw.push(0x15131, u64::from(p.isp_merge_upper_x));
        rw.push(0x15139, u64::from(p.isp_merge_upper_y));
        rw.push(0x100a1, 0);
        rw.push(0x15069, 0);
        rw.push(0x15071, 0);
        rw.push(0x16058, 0);
        rw.push(0x10019, p.ppp_multisamplectl);
        rw.push(0x16469, d.macro_size);
        rw.push(0x16030, d.macro_size);
        rw.push(0x16471, d.screen);
        rw.push(0x10791, 0x2000_00ff_0200);
        rw.push(0x16098, a.heapmeta_va);
        rw.push(0x15021, m5_aux_flags);
        rw.push(
            0x15211,
            (u64::from(p.height_px) << 32) | u64::from(p.width_px),
        );
        rw.push(0x15049, 0x10_0000);
        rw.push(0x10051, isp_sample_ctrl);
        rw.push(0x0d491, a.stages[1].resource_flags);
        rw.push(0x0d429, 0x2_0000_0001);
        rw.push(0x0a5a9, ptc_control(a.stages[1].ptc_max));
        rw.push(0x15321, u64::from(p.isp_zls_pixels));
        rw.push(0x15301, u64::from(p.depth_clear_value));
        rw.push(0x15309, stencil_word);
        rw.push(0x15311, p.isp_oclqry_base);
        rw.push(0x15319, p.zls_ctrl);
        rw.push(0x15349, 0x0404_0404);
        rw.push(0x15351, 0);
        rw.push(0x15329, p.depth_base);
        rw.push(0x15331, p.depth_base);
        rw.push(0x15339, p.stencil_base);
        rw.push(0x15341, p.stencil_base);
        rw.push(0x15231, 0);
        rw.push(0x15221, 0);
        rw.push(0x15239, 0);
        rw.push(0x15229, 0);
        rw.push(0x15401, u64::from(p.depth_stride_bytes));
        rw.push(0x15421, u64::from(p.depth_stride_bytes));
        rw.push(0x15409, u64::from(p.stencil_stride_bytes));
        rw.push(0x15429, u64::from(p.stencil_stride_bytes));
        rw.push(0x153c1, p.depth_comp_base);
        rw.push(0x15411, u64::from(p.depth_comp_stride_bytes));
        rw.push(0x153c9, p.depth_comp_base);
        rw.push(0x15431, u64::from(p.depth_comp_stride_bytes));
        rw.push(0x153d1, p.stencil_comp_base);
        rw.push(0x15419, u64::from(p.stencil_comp_stride_bytes));
        rw.push(0x153d9, p.stencil_comp_base);
        rw.push(0x15439, u64::from(p.stencil_comp_stride_bytes));
        rw.push(0x16429, a.tilemap_va);
        rw.push(
            0x16060,
            if p.layers == 1 {
                a.heapmeta_va
            } else {
                a.layermeta_va
            },
        );
        rw.push(0x16431, (4 * d.region_size) << 24);
        rw.push(0x10039, m5_main_tile_cfg);
        rw.push(0x16020, 0);
        rw.push(0x16451, 0);
        rw.push(0x15359, 0);
        rw.push(0x16138, frag_disp);
        rw.push(0x16461, a.aux_fb_va);
        rw.push(0x16090, a.aux_fb_va);
        rw.push(0x101e9, 0x1c);
        if !a.common26 {
            rw.push(0x160a8, 0);
        }
        rw.push(0x16068, m5_tile_state);
        rw.push(0x1a0a9, 0);
        rw.push(0x1a0b1, 0);
        rw.push(0x1a079, 0);
        rw.push(0x1a081, 0);
        rw.push(0x1a0d9, 0);
        rw.push(0x1a0e1, 0);
        rw.push(0x101c1, 0);
        rw.push(0x0d469, 0);
        rw.push(0x1a0f9, 8);
        rw.push(0x1a151, 0);
        rw.push(0x160e0, a.fs_ids);
        rw.push(0x01499, a.fs_ids);
        rw.push(0x0a341, a.fs_ids);
        rw.push(0x1c838, u64::from(a.pb_slot));
        rw.push(0x1ca28, a.pm_scratch);
        rw.push(0x0a741, if a.common26 { 0 } else { 3 });
        rw.push(0x10211, key);
        rw.push(0x10420, key);
        rw.push(0x14048, u64::from(a.fl_slot));
        rw.push(0x14080, a.fs_status_va | 1);
        rw.push(0x01731, 1);
        rw.push(0x0a741, 0);
        rw.push(0x16020, 1);
        if !a.common26 {
            rw.push(0x160a8, 0x20);
        }
        rw.push(0x16068, 0x4_0000);
        rw.count
    };
    put_u64(fs, 0x0a0 + 0x700, a.fs_desc_low_va + 0x0a0);
    put_u32(fs, 0x0a0 + 0x708, n_f0);

    /* M5 Partial ZLS policies */
    let mut m5_p_both = p.zls_ctrl;
    if p.depth_base != 0 {
        m5_p_both |= (1 << 15) | (1 << 19);
    }
    if p.stencil_base != 0 {
        m5_p_both |= (1 << 14) | (1 << 18);
    }
    let m5_p_store_zls =
        (m5_p_both & !((1 << 14) | (1 << 15))) | (p.zls_ctrl & ((1 << 14) | (1 << 15)));
    let m5_p_load_zls =
        (m5_p_both & !((1 << 18) | (1 << 19))) | (p.zls_ctrl & ((1 << 18) | (1 << 19)));
    /* The empty-tile flags of the partial store and load (stock `apply_pass`,
     * g17/fw/m5/render_registers.rs:677-687). A multisample pass's store has the flag only when it
     * clears its colour, which the BG resource specification publishes in bit 6. A stored depth or
     * stencil surface forces empty tiles in the store's register program (:613-625). */
    let store_flag = if d.samples_log2 == 0 {
        empty_flag
    } else {
        empty_flag && (p.bg.rsrc_spec & (1 << 6)) != 0
    };
    let store_empty = store_flag || p.depth_base != 0 || p.stencil_base != 0;
    let load_empty = d.samples_log2 > 0 && empty_flag;

    let n_f1 = {
        let mut rw = RegWriter::new(fs, 0x7c0);
        rw.push(0x15379, p.partial_eot.rsrc_spec);
        rw.push(0x15381, d.peot_va);
        rw.push(0x153b1, p.partial_eot.rsrc_spec << 32);
        rw.push(0x153b9, d.peot_va);
        rw.push(
            0x10039,
            ((d.tile_config | 0x20_0000) & !(1 << 16)) | (u64::from(store_empty) << 16),
        );
        rw.push(0x15331, p.depth_base);
        rw.push(0x153c9, p.depth_comp_base);
        rw.push(0x15341, p.stencil_base);
        rw.push(0x153d9, p.stencil_comp_base);
        rw.push(0x15421, u64::from(p.depth_stride_bytes));
        rw.push(0x15431, u64::from(p.depth_comp_stride_bytes));
        rw.push(0x15429, u64::from(p.stencil_stride_bytes));
        rw.push(0x15439, u64::from(p.stencil_comp_stride_bytes));
        rw.push(0x15221, 0);
        rw.push(0x15229, 0);
        rw.push(0x15319, m5_p_store_zls);
        rw.push(0x15349, 0x0404_0404);
        rw.count
    };
    put_u64(fs, 0x7c0 + 0x700, a.fs_desc_low_va + 0x7c0);
    put_u32(fs, 0x7c0 + 0x708, n_f1);

    let n_f2 = {
        let mut rw = RegWriter::new(fs, 0xee0);
        rw.push(0x15379, p.partial_eot.rsrc_spec);
        rw.push(0x15381, d.peot_va);
        rw.push(0x153b1, p.partial_eot.rsrc_spec << 32);
        rw.push(0x153b9, d.peot_va);
        rw.push(0x15369, p.partial_bg.rsrc_spec);
        rw.push(0x15371, d.pbg_va);
        rw.push(0x10039, (d.tile_config & !(1 << 16)) | 0x20_0000);
        rw.push(0x15331, p.depth_base);
        rw.push(0x153c9, p.depth_comp_base);
        rw.push(0x15341, p.stencil_base);
        rw.push(0x153d9, p.stencil_comp_base);
        rw.push(0x15421, u64::from(p.depth_stride_bytes));
        rw.push(0x15431, u64::from(p.depth_comp_stride_bytes));
        rw.push(0x15429, u64::from(p.stencil_stride_bytes));
        rw.push(0x15439, u64::from(p.stencil_comp_stride_bytes));
        rw.push(0x15221, 0);
        rw.push(0x15229, 0);
        rw.push(0x15309, stencil_word);
        rw.push(0x15329, p.depth_base);
        rw.push(0x153c1, p.depth_comp_base);
        rw.push(0x15339, p.stencil_base);
        rw.push(0x153d1, p.stencil_comp_base);
        rw.push(0x15319, m5_p_both);
        rw.push(0x15349, 0x0404_0404);
        rw.count
    };
    put_u64(fs, 0xee0 + 0x700, a.fs_desc_low_va + 0xee0);
    put_u32(fs, 0xee0 + 0x708, n_f2);

    let n_f3 = {
        let mut rw = RegWriter::new(fs, 0x1600);
        rw.push(0x15369, p.partial_bg.rsrc_spec);
        rw.push(0x15371, d.pbg_va);
        rw.push(
            0x10039,
            ((d.tile_config | 0x20_0000) & !(1 << 16)) | (u64::from(load_empty) << 16),
        );
        rw.push(0x15309, stencil_word);
        rw.push(0x153b1, p.eot.rsrc_spec << 32);
        rw.push(0x153b9, d.eot_va);
        rw.push(0x15329, p.depth_base);
        rw.push(0x153c1, p.depth_comp_base);
        rw.push(0x15339, p.stencil_base);
        rw.push(0x153d1, p.stencil_comp_base);
        rw.push(0x15319, m5_p_load_zls);
        rw.push(0x15349, 0x0404_0404);
        rw.count
    };
    put_u64(fs, 0x1600 + 0x700, a.fs_desc_low_va + 0x1600);
    put_u32(fs, 0x1600 + 0x708, n_f3);

    put_u32(fs, 0x000, 1);
    put_u64(fs, 0x004, a.ordinal.wrapping_mul(2));
    put_u32(fs, 0x00c, a.context_id);
    put_u64(fs, 0x020, a.kick_record_va);
    put_u64(fs, 0x028, a.pb_va);
    put_u64(fs, 0x030, a.scene_va);
    put_u64(fs, 0x038, a.scene_end_va);
    put_u64(fs, 0x040, a.tilemap_va);
    put_u64(fs, 0x048, p.ppp_multisamplectl);
    put_u32(fs, 0x050, 1u32 << d.samples_log2);
    put_u32(fs, 0x054, d.macro_size as u32);
    put_u64(
        fs,
        0x068,
        u64::from(p.isp_merge_upper_x) | (u64::from(p.isp_merge_upper_y) << 32),
    );
    put_u32(fs, 0x078, (d.tiles_x * d.tiles_y) as u32);
    put_u16(fs, 0x080, (n_f0 - 4) as u16);
    put_u16(fs, 0x082, (n_f0 - 2) as u16);
    put_u16(fs, 0x084, (n_f0 - 2) as u16);
    put_u16(fs, 0x088, n_f0 as u16);
    fs[0x090] = a.pass_seq;

    put_u64(fs, 0x1d20, p.isp_dbias_base);
    put_u64(fs, 0x1d30, p.isp_scissor_base);
    put_u64(fs, 0x1d40, p.isp_oclqry_base);
    put_u64(fs, 0x1d58 + 18 * 16, p.bg.rsrc_spec);
    put_u64(fs, 0x1d58 + 18 * 16 + 8, d.bg_va);
    put_u64(fs, 0x1d58 + 21 * 16, p.partial_bg.rsrc_spec);
    put_u64(fs, 0x1d58 + 21 * 16 + 8, d.pbg_va);
    put_u64(fs, 0x1d58 + 22 * 16, p.zls_ctrl);
    put_u64(fs, 0x1d58 + 22 * 16 + 8, 0x0404_0404);
    put_u64(fs, 0x1ec8, p.depth_base);
    put_u64(fs, 0x1ed0, u64::from(p.depth_stride_bytes));
    put_u64(fs, 0x1ed8, u64::from(p.depth_comp_stride_bytes));
    put_u64(fs, 0x1ee0, p.depth_base);
    put_u64(fs, 0x1ee8, p.depth_base);
    put_u64(fs, 0x1ef0, p.depth_comp_base);
    put_u64(fs, 0x1ef8, p.stencil_base);
    put_u64(fs, 0x1f00, u64::from(p.stencil_stride_bytes));
    put_u64(fs, 0x1f08, u64::from(p.stencil_comp_stride_bytes));
    put_u64(fs, 0x1f10, p.stencil_base);
    put_u64(fs, 0x1f18, p.stencil_base);
    put_u64(fs, 0x1f20, p.stencil_comp_base);
    put_u64(fs, 0x1f38, isp_sample_ctrl);
    put_u64(fs, 0x1f40, m5_aux_flags);
    put_u64(
        fs,
        0x1f48,
        u64::from(p.width_px) | (u64::from(p.height_px) << 32),
    );
    put_u64(fs, 0x1f50, 0x10_0000);
    put_u64(fs, 0x1f58, m5_main_tile_cfg);
    put_u64(fs, 0x1f74, p.eot.rsrc_spec << 32);
    put_u64(fs, 0x1f7c, d.eot_va);
    put_u64(fs, 0x1f94, p.partial_eot.rsrc_spec << 32);
    put_u64(fs, 0x1f9c, d.peot_va);
    put_u64(
        fs,
        0x1fa8,
        u64::from(p.depth_clear_value) | (stencil_word << 32),
    );
    put_u32(fs, 0x1fb0, u32::from(p.sample_size_bytes));
    put_u64(fs, 0x1fd0, u64::from(p.isp_zls_pixels));

    put_u32(fs, 0x2108, (a.fs_ids >> 32) as u32);
    put_u32(fs, 0x2110, u32::MAX);
    put_u32(fs, 0x2124, u32::from(empty_flag));
    put_u32(fs, 0x2128, u32::from(store_flag));
    put_u32(fs, 0x212c, u32::from(load_empty));
    put_u64(fs, 0x2140, a.fs_stamp_va);
    put_u64(fs, 0x2148, a.fs_aux_stamp_va);
    put_u32(fs, 0x2150, a.stamp_val);
    put_u32(fs, 0x2154, a.fs_qid);
    put_u32(fs, 0x2158, 0);
    put_u64(
        fs,
        0x2160,
        (a.fs_kick_ts & 0x00ff_ffff_ffff) | (u64::from(a.pass_seq) << 40),
    );
    put_u64(fs, 0x2168, a.fs_ids & 0xffff_ffff);
    put_u64(fs, 0x2198, a.timestamp_va + 16);
    put_u64(fs, 0x21a0, a.timestamp_va + 24);
    put_u64(fs, 0x21c8, a.fl_ctrl_va);
    fs[0x21d0] = 1;
    put_u64(fs, 0x21d9, a.fs_usage_fw_va);
    put_u64(fs, 0x21e1, ctx_token);
    put_u32(fs, 0x2209, 1);
    fs[0x220d] = 1;

    /* The common 26A428 interface inserts six bytes before each command's UMA pointer, and the
     * record after it moves with them (stock `common26_layout`, g17/fw/m5/render_tail.rs:7-20,
     * applied in `encode_to_workspace`, render_assembly.rs:73-77). */
    if a.common26 {
        for (out, start, end) in [(&mut *ta, 0x92e, 0x990), (&mut *fs, 0x21c8, 0x2233)] {
            out.copy_within(start..end, start + 6);
            out[start..start + 6].fill(0);
        }
    }

    (
        [Some((0x060, ta_rce as u8)), None, None, None],
        [
            Some((0x0a0, (n_f0 - 4) as u8)),
            Some((0x7c0, n_f1 as u8)),
            Some((0xee0, n_f2 as u8)),
            Some((0x1600, n_f3 as u8)),
        ],
    )
}
