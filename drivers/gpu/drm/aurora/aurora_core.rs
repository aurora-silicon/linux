// SPDX-License-Identifier: GPL-2.0-only

//! Clean-slate, lean, lock-minimal Rust DRM GPU driver for Apple Silicon AGX
//! (G15G, G15S, G15C, G16G, G16S, G17P, G17S, and G17C).

mod abi;
mod admission;
mod bind_tables;
mod chip;
mod cmd;
mod driver;
mod fence;
mod file;
mod fw;
mod fw_compat;
mod hal400;
mod gem;
mod initdata;
mod power;
mod qos;
mod queue;
mod regs;
mod resources;
mod ring;
mod rt;
mod shim;
mod sleep;
#[allow(dead_code)]
mod t6040_v26b123;
mod target;
mod template;
mod uat;
#[allow(dead_code)]
mod v27_2_abi;
#[allow(dead_code)]
mod v27_2_buffer;
mod v27_2_dt;
mod v27_2_hw;
#[allow(dead_code)]
mod v27_2_pool;
#[allow(dead_code)]
mod v27_2_render;
mod v27_2_root;
mod v27_2_rt;
#[allow(dead_code)]
mod v27_2_sched;
#[allow(dead_code)]
mod v27_2_tiling;
mod vm;

kernel::module_platform_driver! {
    type: driver::AuroraPlatformDriver,
    name: "drm_aurora",
    authors: ["Aurora Silicon Contributors"],
    description: "Aurora DRM GPU driver for Apple Silicon AGX",
    license: "GPL v2",
    params: {
        soft_faults: u8 {
            default: 2,
            description: "Soft faults (0=off, 1=on, 2=auto: on for M2, M3, M3 Pro and M4 or later)",
        },
        hang_timeout_ms: u32 {
            default: 5000,
            description: "Hardware hang timeout in milliseconds",
        },
        render_pairs: u8 {
            default: 0,
            description: "Render pairs per queue on the 32-core M4 Max (0=auto: two, 1=one)",
        },
        g13_g14_support: i32 {
            default: -1,
            description: "M1/M2 (G13/G14) binding (-1=auto: off with DRM_ASAHI, 0=off, 1=on)",
        },
        g15_plus_support: i32 {
            default: -1,
            description: "M3+ (G15/G16/G17/G18) binding (-1=auto: enabled, 0=disabled, 1=enabled)",
        },
        g18_ray_query: u8 {
            default: 0,
            description: "Ray queries on G18, for development only (0=refused, 1=accepted)",
        },
    },
}

#[cfg(CONFIG_KUNIT = "y")]
mod tests;
