// SPDX-License-Identifier: GPL-2.0-only

//! KUnit test suites for the Aurora DRM GPU driver.

#[macro_use]
mod helpers;

mod chip_initdata;
mod cmd;
mod fence_recovery;
mod hal400;
mod power;
mod resources;
mod ring;
mod rt;
mod sched_qos;
mod sksm_queue;
mod v27_2;
mod vm_uat;
