// SPDX-License-Identifier: GPL-2.0-only OR MIT
//! Host tests of the drm/aurora Tier 3 (G13/G14) firmware 27.2 ABI and render encoders.
#![allow(dead_code)]

#[path = "../../drivers/gpu/drm/aurora/v27_2_abi.rs"]
mod v27_2_abi;

#[path = "../../drivers/gpu/drm/aurora/v27_2_render.rs"]
mod v27_2_render;
