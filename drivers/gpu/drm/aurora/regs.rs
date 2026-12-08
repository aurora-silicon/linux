// SPDX-License-Identifier: GPL-2.0-only

//! Apple AGX GPU MMIO register offsets and bit definitions (G13–G18).

#![allow(dead_code)]

/* ASC CPU control */
pub(crate) const ASC_CPU_CONTROL: usize = 0x0044;
pub(crate) const ASC_CPU_STATUS: usize = 0x0048;
pub(crate) const ASC_CPU_RUN: u32 = 1 << 4;
pub(crate) const ASC_CPU_STATUS_DOWN: u32 = 1;

/* SGX identification & topology registers */
pub(crate) const SGX_ID_VERSION: usize = 0x00d0_4000;
pub(crate) const SGX_ID_COUNTS_1: usize = 0x00d0_4010;
pub(crate) const SGX_CORE_MASK_G13_0: usize = 0x00d0_1500;
pub(crate) const SGX_CORE_MASK_G13_1: usize = 0x00d0_1514;
pub(crate) const SGX_CORE_MASK_G14X_0: usize = 0x00e0_1500;
pub(crate) const SGX_CORE_MASK_G14X_1: usize = 0x00e0_1504;
pub(crate) const SGX_CORE_MASK_G14X_2: usize = 0x00e0_1508;

/* G17/G18 fabric bridge, M5 prep, and dynamic power gating */
pub(crate) const SGX_G17_GATING_CTRL: usize = 0x00d0_6030;
pub(crate) const SGX_G17_M5_PREP: usize = 0x00e9_0000;
pub(crate) const SGX_G17_BRIDGE_CTRL_0: usize = 0x0100_0104;
pub(crate) const SGX_G17_BRIDGE_CTRL_1: usize = 0x0100_0108;

/* Classic 27.2 (T8132) GFXCAXI2AF & SGX+0xd60000 scratch/host block */
pub(crate) const SGX_G16_AXI2AF_0: usize = 0x0100_0104;
pub(crate) const SGX_G16_AXI2AF_1: usize = 0x0100_0108;
pub(crate) const SGX_SCRATCH_BASE: usize = 0x00d6_0000;
pub(crate) const SGX_SCRATCH_READY: usize = 0x00d6_0060;
pub(crate) const SGX_SCRATCH_STATUS: usize = 0x00d6_40c0;

/* SKSM hostport doorbell & KSM run-set registers */
pub(crate) const SGX_HOSTPORT_BASE: usize = 0x0000_4090;
pub(crate) const SGX_HOSTPORT_DATA: usize = 0x0000_4098;
pub(crate) const KSM_REG_RUN_SET_LO: usize = 0x0002_1068;
pub(crate) const SKSM_HAL400_KICK_BASE: usize = 0x00d2_8800;
pub(crate) const SKSM_HAL400_VALIDATE_OFF: usize = 0x00d2_a878;

/* SKSM hostport kick-advance tag bases & QID shifts */
pub(crate) const SKSM_TAG_HAL200: u64 = 0x0000_0400_0002_1018;
pub(crate) const SKSM_TAG_HAL300_G: u64 = 0x0000_0800_0002_1018;
pub(crate) const SKSM_TAG_HAL300_X: u64 = 0x0020_0800_0002_1018;
pub(crate) const SKSM_SHIFT_HAL200: u32 = 43;
pub(crate) const SKSM_SHIFT_HAL300: u32 = 44;

/* RTKit firmware endpoints & verified mailbox message framing */
pub(crate) const EP_CRASHLOG: u8 = 0x01;
pub(crate) const EP_FIRMWARE: u8 = 0x20;
pub(crate) const EP_DOORBELL: u8 = 0x21;

pub(crate) const RTKIT_MSG_INITDATA_ACK: u64 = 0x09;
pub(crate) const RTKIT_MSG_EVENTS: u64 = 0x42 << 48;
pub(crate) const RTKIT_MSG_POWER_ON_DONE: u64 = 0x89 << 48;
pub(crate) const RTKIT_DB_DEVCTL_INIT: u64 = 0x0083_0000_0000_0011;
pub(crate) const RTKIT_DB_DEVCTL_27_2: u64 = 0x0084_0000_0000_0011;
pub(crate) const RTKIT_DB_G16G_RECV: u64 = 0x0083_0000_0000_0010;
pub(crate) const RTKIT_DB_G15S_RECV: u64 = 0x0087_0000_0000_0010;

#[inline]
pub(crate) const fn rtkit_msg_initdata(va: u64) -> u64 {
    (0x81 << 48) | (va & 0x0000_0fff_ffff_ffff)
}
