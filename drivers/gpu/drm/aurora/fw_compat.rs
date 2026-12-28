// SPDX-License-Identifier: GPL-2.0-only

//! Shared by both AGX drivers so probe order cannot change the firmware decision.

use kernel::{device::Device, of};

/// Earliest Classic and single-ASC SKSM layouts implemented by drm/aurora.
pub(crate) const FIXED_PROFILE_MIN: [u32; 3] = [27, 2, 0];

/// Parses a dotted ASCII OS firmware version string (`"major.minor"` or `"major.minor.patch"`,
/// optionally NUL-terminated) from `/chosen` into `[major, minor, patch]`.
/// All-zero versions (`"0.0"` / `"0.0.0"`) are treated as unfilled placeholders.
pub(crate) fn parse_os_fw_version(raw: &[u8]) -> Option<[u32; 3]> {
    let end = raw.iter().position(|&b| b == 0).unwrap_or(raw.len());
    let text = &raw[..end];
    if text.is_empty() {
        return None;
    }
    let mut ver = [0u32; 3];
    let mut count = 0usize;
    for part in text.split(|&b| b == b'.') {
        if count >= 3 || part.is_empty() || part.len() > 4 || !part.iter().all(u8::is_ascii_digit) {
            return None;
        }
        let mut val = 0u32;
        for &b in part {
            val = val * 10 + u32::from(b - b'0');
        }
        ver[count] = val;
        count += 1;
    }
    (count >= 2 && ver != [0, 0, 0]).then_some(ver)
}

/// Decode the first three big-endian cells, like of_property_read_u32_array().
/// An all-zero triple is an unfilled DTS placeholder, not a booted version.
fn gpu_version(raw: &[u8]) -> Option<[u32; 3]> {
    let mut cells = raw.chunks_exact(4);
    let mut next = || Some(u32::from_be_bytes(cells.next()?.try_into().ok()?));
    let ver = [next()?, next()?, next()?];
    (ver != [0, 0, 0]).then_some(ver)
}

/// Resolve the booted firmware version from raw GPU `apple,firmware-version` cells
/// and `/chosen/{aurora,asahi},os-fw-version` strings. All-zero placeholders are
/// treated as absent so resolution falls through to `/chosen` and then `None`.
pub(crate) fn resolve_os_fw_version(
    gpu: Option<&[u8]>,
    chosen_aurora: Option<&[u8]>,
    chosen_asahi: Option<&[u8]>,
) -> Option<[u32; 3]> {
    gpu.and_then(gpu_version)
        .or_else(|| chosen_aurora.and_then(parse_os_fw_version))
        .or_else(|| chosen_asahi.and_then(parse_os_fw_version))
}

/// Prefer the GPU's booted firmware over the OS release in /chosen. Borrow
/// both properties so allocation pressure cannot change the selected driver.
pub(crate) fn read_os_fw_version(dev: &Device) -> Option<[u32; 3]> {
    let gpu_node = dev.of_node();
    let gpu = gpu_node
        .as_ref()
        .and_then(|node| node.get_property::<of::Property<'_>>(c"apple,firmware-version").ok());
    let chosen = of::chosen();
    let aurora = chosen
        .as_ref()
        .and_then(|node| node.get_property::<of::Property<'_>>(c"aurora,os-fw-version").ok());
    let asahi = chosen
        .as_ref()
        .and_then(|node| node.get_property::<of::Property<'_>>(c"asahi,os-fw-version").ok());
    resolve_os_fw_version(
        gpu.as_ref().map(|prop| prop.value()),
        aurora.as_ref().map(|prop| prop.value()),
        asahi.as_ref().map(|prop| prop.value()),
    )
}

/// Whether the loader staged the M1/M2 firmware layout that drm/aurora implements. drm/asahi
/// selects its own 27.2 backend by the same property, and is the only driver for older layouts.
pub(crate) fn is_tier3_layout(compat: Option<&[u8]>) -> bool {
    compat.and_then(gpu_version) == Some([27, 2, 0])
}

pub(crate) fn has_tier3_layout(dev: &Device) -> bool {
    let node = dev.of_node();
    let compat = node
        .as_ref()
        .and_then(|node| node.get_property::<of::Property<'_>>(c"apple,firmware-compat").ok());
    is_tier3_layout(compat.as_ref().map(|prop| prop.value()))
}

/// Older loaders publish only the per-family marker. A conflicting pair must
/// never let a two-segment handoff through as a three-segment layout.
fn resolve_handoff(generic: Option<u32>, family: Option<u32>) -> Option<u32> {
    match (generic, family) {
        (Some(a), Some(b)) if a != b => None,
        _ => generic.or(family),
    }
}

pub(crate) fn classic_handoff_version(dev: &Device, family: &core::ffi::CStr) -> Option<u32> {
    let node = dev.of_node()?;
    resolve_handoff(
        node.get_opt_property(c"apple,gpu-handoff-version").ok()?,
        node.get_opt_property(family).ok()?,
    )
}

/// The M5 25G76 receipt identifies the loaded images even if /chosen
/// reports a newer OS. Without a receipt the first G17 layout is 27.0.
pub(crate) fn legacy_m5(has_profile: bool, version: Option<[u32; 3]>) -> bool {
    has_profile || version.is_some_and(|v| v < [27, 0, 0])
}

pub(crate) fn needs_m5_backend(dev: &Device) -> bool {
    let has_profile = of::chosen().is_some_and(|node| {
        node.get_property::<of::Property<'_>>(c"aurora,m5-gpu-firmware-profile")
            .is_ok()
    });
    legacy_m5(has_profile, read_os_fw_version(dev))
}
