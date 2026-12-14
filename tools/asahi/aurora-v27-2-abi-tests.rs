// SPDX-License-Identifier: GPL-2.0-only OR MIT
//! Host tests of the drm/aurora Tier 3 (G13/G14) firmware 27.2 pure-core stack:
//! ABI, render encoders, tiling calculator, double-buffered command pool, initdata,
//! parameter-buffer allocator, scheduler/recovery, UAPI translation, and ring staging.
#![allow(dead_code)]

#[path = "../../drivers/gpu/drm/aurora/v27_2_abi.rs"]
mod v27_2_abi;

#[path = "../../drivers/gpu/drm/aurora/v27_2_render.rs"]
mod v27_2_render;

#[path = "../../drivers/gpu/drm/aurora/v27_2_tiling.rs"]
mod v27_2_tiling;

#[path = "../../drivers/gpu/drm/aurora/v27_2_pool.rs"]
mod v27_2_pool;

#[path = "../../drivers/gpu/drm/aurora/v27_2_initdata.rs"]
mod v27_2_initdata;

#[path = "../../drivers/gpu/drm/aurora/v27_2_buffer.rs"]
mod v27_2_buffer;

#[path = "../../drivers/gpu/drm/aurora/v27_2_sched.rs"]
mod v27_2_sched;

#[path = "../../drivers/gpu/drm/aurora/v27_2_uapi.rs"]
mod v27_2_uapi;

#[path = "../../drivers/gpu/drm/aurora/v27_2_ring.rs"]
mod v27_2_ring;
