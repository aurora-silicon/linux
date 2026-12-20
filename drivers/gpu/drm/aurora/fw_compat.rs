// SPDX-License-Identifier: GPL-2.0-only

//! Shared by both AGX drivers so probe order cannot change the firmware decision.

use kernel::{device::Device, of};

/// Earliest Classic and single-ASC SKSM layouts implemented by drm/aurora.
pub(crate) const FIXED_PROFILE_MIN: [u32; 3] = [27, 2, 0];

/// Parses a dotted ASCII OS firmware version string (`"major.minor"` or `"major.minor.patch"`,
/// optionally NUL-terminated) from `/chosen` into `[major, minor, patch]`.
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
    (count >= 2).then_some(ver)
}

/// Decode the first three big-endian cells, like of_property_read_u32_array().
fn gpu_version(raw: &[u8]) -> Option<[u32; 3]> {
    let mut cells = raw.chunks_exact(4);
    let mut next = || Some(u32::from_be_bytes(cells.next()?.try_into().ok()?));
    Some([next()?, next()?, next()?])
}

/// Prefer the GPU's booted firmware over the OS release in /chosen. Borrow
/// both properties so allocation pressure cannot change the selected driver.
pub(crate) fn read_os_fw_version(dev: &Device) -> Option<[u32; 3]> {
    if let Some(node) = dev.of_node() {
        if let Ok(prop) = node.get_property::<of::Property<'_>>(c"apple,firmware-version") {
            if let Some(ver) = gpu_version(prop.value()) {
                return Some(ver);
            }
        }
    }
    let chosen = of::chosen()?;
    for name in [c"aurora,os-fw-version", c"asahi,os-fw-version"] {
        if let Ok(prop) = chosen.get_property::<of::Property<'_>>(name) {
            if let Some(ver) = parse_os_fw_version(prop.value()) {
                return Some(ver);
            }
        }
    }
    None
}
