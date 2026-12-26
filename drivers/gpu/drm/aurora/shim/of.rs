// SPDX-License-Identifier: GPL-2.0-only

//! Device tree, OPP, ADT, and PMP helpers for `drm_aurora`.

use kernel::bindings;
use kernel::io::mem::{Mem, MemFlag, MemFlags};
use kernel::of;
use kernel::prelude::*;

const ADT_CLASSIC_MAX_TABLES: usize = 8;
const ADT_DIE_STRIDE: u64 = 0x20_0000_0000;
const ADT_MAX_SIZE: usize = 0x20_0000;

#[cfg(CONFIG_APPLE_PMP)]
extern "C" {
    fn apple_pmp_t602x_agx_vote(enable: bool) -> c_int;
}

/// Returns an owned [`of::Node`] for `dev->of_node`, or `None` if either is null.
fn dev_of_node(dev: *mut bindings::device) -> Option<of::Node> {
    if dev.is_null() {
        return None;
    }
    // SAFETY: Caller passes a valid live `struct device *` (or null, checked above).
    // `Device::of_node` handles a null `dev->of_node` and acquires an OF node reference.
    let dev: &kernel::device::Device = unsafe { kernel::device::Device::from_raw(dev) };
    dev.of_node()
}

/// Resolves `(phys, size)` from a memory-region OF node via reserved-mem or `reg`.
fn node_mem_bounds(np: &of::Node) -> Option<(u64, u64)> {
    if let Some(bounds) = np.reserved_mem_bounds() {
        Some(bounds)
    } else if let Ok(res) = np.address_to_resource(0) {
        Some((u64::from(res.start()), u64::from(res.size().into_raw())))
    } else {
        None
    }
}

pub(crate) fn mem_region_map(
    dev: *mut bindings::device,
    name: &CStr,
) -> Option<(u64, u64, *mut u8, bool)> {
    let node = dev_of_node(dev)?;
    let idx = node
        .property_match_string(c"memory-region-names", name)
        .ok()?;
    let np = node.parse_phandle(c"memory-region", idx)?;
    let no_map = np.property_read_bool(c"no-map");
    let (phys, size) = node_mem_bounds(&np)?;
    drop(np);

    if size == 0 {
        return None;
    }
    let offset = bindings::resource_size_t::try_from(phys).ok()?;
    let map_size = usize::try_from(size).ok()?;
    let flags: MemFlags = if no_map { MemFlag::WC } else { MemFlag::WB }.into();

    // SAFETY: `(offset, map_size)` came from a validated OF reserved-memory region; caller
    // owns the returned mapping and unmaps it via `mem_unmap` on `ReservedRegion::drop`.
    let cpu = unsafe { bindings::memremap(offset, map_size, flags.into()) };
    if cpu.is_null() {
        return None;
    }
    Some((phys, size, cpu.cast::<u8>(), !no_map))
}

pub(crate) fn mem_region_count(dev: *mut bindings::device) -> usize {
    let Some(node) = dev_of_node(dev) else {
        return 0;
    };
    node.count_phandle_with_args(c"memory-region", None)
        .unwrap_or(0)
}

pub(crate) fn mem_region_bounds_at(
    dev: *mut bindings::device,
    idx: usize,
) -> Result<Option<(u64, u64)>> {
    if c_int::try_from(idx).is_err() {
        return Err(EINVAL);
    }
    let node = dev_of_node(dev).ok_or(EINVAL)?;
    let np = node.parse_phandle(c"memory-region", idx).ok_or(ENOENT)?;
    if !np.is_available() {
        return Ok(None);
    }
    let (phys, size) = node_mem_bounds(&np).ok_or(EINVAL)?;
    if size == 0 {
        return Ok(None);
    }
    Ok(Some((phys, size)))
}

#[inline]
pub(crate) fn of_read_u32_array(dev: *mut bindings::device, prop: &CStr, out: &mut [u32]) -> i32 {
    let Some(node) = dev_of_node(dev) else {
        return ENODEV.to_errno();
    };
    match node.property_read_u32_array(prop, out) {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    }
}

#[inline]
pub(crate) fn of_read_u32_array_exact(
    dev: *mut bindings::device,
    prop: &CStr,
    out: &mut [u32],
) -> i32 {
    let Some(node) = dev_of_node(dev) else {
        return ENODEV.to_errno();
    };
    let n = match node.property_count_elems_of_size(prop, core::mem::size_of::<u32>()) {
        Ok(n) => n,
        Err(e) => return e.to_errno(),
    };
    if n != out.len() {
        return EINVAL.to_errno();
    }
    match node.property_read_u32_array(prop, out) {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    }
}

#[inline]
pub(crate) fn of_read_u64_array_exact(
    dev: *mut bindings::device,
    prop: &CStr,
    out: &mut [u64],
) -> i32 {
    let Some(node) = dev_of_node(dev) else {
        return ENODEV.to_errno();
    };
    let n = match node.property_count_elems_of_size(prop, core::mem::size_of::<u64>()) {
        Ok(n) => n,
        Err(e) => return e.to_errno(),
    };
    if n != out.len() {
        return EINVAL.to_errno();
    }
    match node.property_read_u64_array(prop, out) {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    }
}

#[inline]
pub(crate) fn of_read_chosen_string(prop: &CStr, out: &mut [u8]) -> i32 {
    if out.is_empty() {
        return EINVAL.to_errno();
    }
    let Some(chosen) = of::chosen() else {
        return ENOENT.to_errno();
    };
    let val = match chosen.property_read_string(prop) {
        Ok(s) => s,
        Err(e) => return e.to_errno(),
    };
    let bytes = val.to_bytes();
    if bytes.is_empty() {
        return ENOENT.to_errno();
    }
    if bytes.len() >= out.len() {
        let copy_len = out.len() - 1;
        out[..copy_len].copy_from_slice(&bytes[..copy_len]);
        out[copy_len] = 0;
        return E2BIG.to_errno();
    }
    out[..bytes.len()].copy_from_slice(bytes);
    out[bytes.len()] = 0;
    0
}

#[inline]
pub(crate) fn of_read_opps(
    dev: *mut bindings::device,
    freq: &mut [u32],
    volt: &mut [u32],
    sram: &mut [u32],
    volt1: &mut [u32],
    sram1: &mut [u32],
) -> (usize, usize) {
    let max_n = freq
        .len()
        .min(volt.len())
        .min(sram.len())
        .min(volt1.len())
        .min(sram1.len());
    if max_n < 2 {
        return (0, 1);
    }
    let Some(node) = dev_of_node(dev) else {
        return (0, 1);
    };
    let Some(opp_np) = node.parse_phandle(c"operating-points-v2", 0) else {
        return (0, 1);
    };

    let mut lanes = 1usize;
    let mut n = 0usize;

    for child in opp_np.available_children() {
        if n >= max_n {
            break;
        }
        let Ok(hz) = child.property_read_u64(c"opp-hz") else {
            continue;
        };
        let Ok(uv0) = child.property_read_u32_index(c"opp-microvolt", 0) else {
            continue;
        };
        freq[n] = (hz / 1_000_000) as u32;
        volt[n] = uv0 / 1000;

        if let Some(suv0) = child
            .property_read_u32_index(c"opp-microvolt-sram", 0)
            .ok()
            .filter(|&v| v >= 100_000)
        {
            sram[n] = volt[n].max(suv0 / 1000);
            if let Some(uv1) = child
                .property_read_u32_index(c"opp-microvolt", 1)
                .ok()
                .filter(|&v| v >= 100_000)
            {
                lanes = 2;
                volt1[n] = uv1 / 1000;
            } else {
                volt1[n] = volt[n];
            }
            if let Some(suv1) = child
                .property_read_u32_index(c"opp-microvolt-sram", 1)
                .ok()
                .filter(|&v| v >= 100_000)
            {
                sram1[n] = volt1[n].max(suv1 / 1000);
            } else {
                sram1[n] = sram[n];
            }
        } else {
            if let Some(uv1) = child
                .property_read_u32_index(c"opp-microvolt", 1)
                .ok()
                .filter(|&v| v >= 100_000)
            {
                sram[n] = volt[n].max(uv1 / 1000);
            } else {
                sram[n] = volt[n].max(720);
            }
            volt1[n] = volt[n];
            sram1[n] = sram[n];
        }
        n += 1;
    }

    (n, lanes)
}

pub(crate) fn of_read_opp_cells<const N: usize>(
    dev: *mut bindings::device,
    table: &CStr,
    hz: &mut [u64],
    core_uv: &mut [[u32; N]],
    sram_uv: &mut [[u32; N]],
    cells: &mut [u32],
    sram_cells: &mut [u32],
) -> Result<usize> {
    let max_n = hz
        .len()
        .min(core_uv.len())
        .min(sram_uv.len())
        .min(cells.len())
        .min(sram_cells.len());
    let node = dev_of_node(dev).ok_or(ENODEV)?;
    let opp_np = node.parse_phandle(table, 0).ok_or(ENODEV)?;
    let mut n = 0usize;

    for child in opp_np.children() {
        if n >= max_n {
            return Err(EINVAL);
        }
        let nc = child
            .property_count_elems_of_size(c"opp-microvolt", core::mem::size_of::<u32>())
            .map_err(|_| EINVAL)?;
        let ns = match child
            .property_count_elems_of_size(c"opp-microvolt-sram", core::mem::size_of::<u32>())
        {
            Ok(v) => v,
            Err(e) if e == EINVAL => 0,
            Err(_) => return Err(EINVAL),
        };
        if nc == 0 || nc > N || ns > N {
            return Err(EINVAL);
        }
        hz[n] = child.property_read_u64(c"opp-hz").map_err(|_| EINVAL)?;
        child
            .property_read_u32_array(c"opp-microvolt", &mut core_uv[n][..nc])
            .map_err(|_| EINVAL)?;
        if ns > 0 {
            child
                .property_read_u32_array(c"opp-microvolt-sram", &mut sram_uv[n][..ns])
                .map_err(|_| EINVAL)?;
        }
        cells[n] = nc as u32;
        sram_cells[n] = ns as u32;
        n += 1;
    }

    Ok(n)
}

#[inline]
pub(crate) fn of_read_aux_opps(
    dev: *mut bindings::device,
    freq: &mut [u32],
    volt0: &mut [u32],
    volt1: &mut [u32],
) -> (usize, usize, u32) {
    let max_n = freq.len().min(volt0.len()).min(volt1.len());
    if max_n < 2 {
        return (0, 1, 0);
    }
    let Some(node) = dev_of_node(dev) else {
        return (0, 1, 0);
    };
    let Some(opp_np) = node.parse_phandle(c"apple,afr-opp", 0) else {
        return (0, 1, 0);
    };

    let floor_mv = node
        .property_read_u32(c"apple,csafr-min-sram-microvolt")
        .map(|uv| uv / 1000)
        .unwrap_or(0);

    let mut lanes = 1usize;
    let mut n = 0usize;

    for child in opp_np.available_children() {
        if n >= max_n {
            break;
        }
        let Ok(hz) = child.property_read_u64(c"opp-hz") else {
            continue;
        };
        let Ok(uv0) = child.property_read_u32_index(c"opp-microvolt", 0) else {
            continue;
        };
        freq[n] = (hz / 1_000_000) as u32;
        volt0[n] = uv0 / 1000;
        if let Some(uv1) = child
            .property_read_u32_index(c"opp-microvolt", 1)
            .ok()
            .filter(|&v| v >= 100_000)
        {
            lanes = 2;
            volt1[n] = uv1 / 1000;
        } else {
            volt1[n] = 0;
        }
        n += 1;
    }

    (n, lanes, floor_mv)
}

#[inline]
pub(crate) fn of_read_v27_2_opps(
    dev: *mut bindings::device,
    table: &CStr,
    hz: &mut [u64],
    pwr_mw: &mut [u32],
    volt_mv: &mut [u32],
    cells: &mut [u32],
    max_cells: usize,
) -> i32 {
    if max_cells == 0 {
        return EINVAL.to_errno();
    }
    let max_count = hz
        .len()
        .min(pwr_mw.len())
        .min(cells.len())
        .min(volt_mv.len() / max_cells);
    if max_count == 0 {
        return EINVAL.to_errno();
    }
    let Some(node) = dev_of_node(dev) else {
        return EINVAL.to_errno();
    };
    let Some(opp_np) = node.parse_phandle(table, 0) else {
        return ENODEV.to_errno();
    };

    let mut n = 0usize;
    for child in opp_np.available_children() {
        if n >= max_count {
            break;
        }
        let Ok(f) = child.property_read_u64(c"opp-hz") else {
            continue;
        };
        let Ok(vc) = child.property_count_elems_of_size(c"opp-microvolt", core::mem::size_of::<u32>())
        else {
            return EINVAL.to_errno();
        };
        if vc == 0 || vc > max_cells {
            return EINVAL.to_errno();
        }
        for j in 0..vc {
            let Ok(j_u32) = u32::try_from(j) else {
                return EINVAL.to_errno();
            };
            let Ok(uv) = child.property_read_u32_index(c"opp-microvolt", j_u32) else {
                return EINVAL.to_errno();
            };
            volt_mv[n * max_cells + j] = uv / 1000;
        }
        pwr_mw[n] = child
            .property_read_u32(c"opp-microwatt")
            .map(|pw| pw / 1000)
            .unwrap_or(0);
        hz[n] = f;
        cells[n] = vc as u32;
        n += 1;
    }

    i32::try_from(n).unwrap_or(EINVAL.to_errno())
}

#[inline]
pub(crate) fn of_read_adt_sram(out: &mut [u8]) -> i32 {
    if out.is_empty() {
        return 0;
    }
    let Some(np) = of::find_node_by_path(c"/chosen/aurora-gpu-resources/sgx") else {
        return 0;
    };
    let Some(prop) = np.find_property(c"adt-perf-states-sram") else {
        return 0;
    };
    let bytes = prop.value();
    if bytes.is_empty() || bytes.len() > out.len() {
        return 0;
    }
    let Ok(len) = i32::try_from(bytes.len()) else {
        return 0;
    };
    out[..bytes.len()].copy_from_slice(bytes);
    len
}

#[inline]
pub(crate) fn of_read_u32_var(dev: *mut bindings::device, prop: &CStr, out: &mut [u32]) -> i32 {
    if out.is_empty() {
        return 0;
    }
    let Some(node) = dev_of_node(dev) else {
        return 0;
    };
    let Ok(count) = node.property_count_elems_of_size(prop, core::mem::size_of::<u32>()) else {
        return 0;
    };
    if count == 0 {
        return 0;
    }
    if count > out.len() {
        return EINVAL.to_errno();
    }
    if node.property_read_u32_array(prop, &mut out[..count]).is_err() {
        return EINVAL.to_errno();
    }
    i32::try_from(count).unwrap_or(EINVAL.to_errno())
}

#[inline]
pub(crate) fn pmp_t602x_agx_vote(enable: bool) -> Result {
    #[cfg(CONFIG_APPLE_PMP)]
    {
        // SAFETY: delegates to the PMP driver's synchronized T602x AGX vote bridge.
        kernel::error::to_result(unsafe { apple_pmp_t602x_agx_vote(enable) })
    }
    #[cfg(not(CONFIG_APPLE_PMP))]
    {
        let _ = enable;
        Err(ENODEV)
    }
}

#[repr(C)]
#[derive(Copy, Clone, Default)]
pub(crate) struct AdtGpuClassic {
    pub(crate) rows: u32,
    pub(crate) tables: u32,
    pub(crate) freq_mhz: [u32; 16],
    pub(crate) aux_freq_mhz: [u32; 16],
    pub(crate) volt_mv: [[u32; 16]; ADT_CLASSIC_MAX_TABLES],
    pub(crate) sram_mv: [[u32; 16]; ADT_CLASSIC_MAX_TABLES],
    pub(crate) cs_dies: u32,
    pub(crate) cs_count: u32,
    pub(crate) cs_sram_floor_mv: [u32; 2],
    pub(crate) cs_freq_mhz: [u32; 16],
    pub(crate) cs_volt_mv: [[u32; 16]; 2],
    pub(crate) afr_dies: u32,
    pub(crate) afr_count: u32,
    pub(crate) afr_sram_floor_mv: [u32; 2],
    pub(crate) afr_freq_mhz: [u32; 16],
    pub(crate) afr_volt_mv: [[u32; 16]; 2],
    pub(crate) memory_controllers: u32,
    pub(crate) power_sample_clks: u32,
    pub(crate) avg_power_filter_tc_ms: u32,
}

// SAFETY: `AdtGpuClassic` consists solely of integer fields and fixed integer arrays.
unsafe impl pin_init::Zeroable for AdtGpuClassic {}

struct AdtRawPerf {
    freq: [u32; 32],
    sram_freq: [u32; 32],
    volt: [[u32; 32]; ADT_CLASSIC_MAX_TABLES],
    sram_volt: [[u32; 32]; ADT_CLASSIC_MAX_TABLES],
}

// SAFETY: `AdtRawPerf` consists solely of fixed `u32` arrays.
unsafe impl pin_init::Zeroable for AdtRawPerf {}

#[inline]
fn adt_le32(p: &[u8]) -> u32 {
    u32::from_le_bytes([p[0], p[1], p[2], p[3]])
}

#[inline]
fn adt_le64(p: &[u8]) -> u64 {
    u64::from_le_bytes([p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]])
}

fn adt_prop_end(buf: &[u8], at: usize) -> Option<usize> {
    let hdr = buf.get(at..at.checked_add(36)?)?;
    let plen = (adt_le32(&hdr[32..36]) & 0x7fff_ffff) as usize;
    if plen > buf.len() || plen > ADT_MAX_SIZE {
        return None;
    }
    let padded = (plen + 3) & !3;
    let end = at.checked_add(36)?.checked_add(padded)?;
    (end <= buf.len()).then_some(end)
}

fn adt_node_end(buf: &[u8], node: usize, depth: u32, nodes: &mut u32) -> Option<usize> {
    if depth > 32 || *nodes >= 16384 {
        return None;
    }
    let hdr = buf.get(node..node.checked_add(8)?)?;
    *nodes += 1;
    let n_props = adt_le32(&hdr[0..4]);
    let n_children = adt_le32(&hdr[4..8]);
    if n_props > 4096 || n_children > 1024 {
        return None;
    }
    let mut at = node + 8;
    for _ in 0..n_props {
        at = adt_prop_end(buf, at)?;
    }
    for _ in 0..n_children {
        at = adt_node_end(buf, at, depth + 1, nodes)?;
    }
    Some(at)
}

fn adt_get_prop<'a>(buf: &'a [u8], node: usize, name: &[u8]) -> Option<&'a [u8]> {
    let hdr = buf.get(node..node.checked_add(8)?)?;
    let n_props = adt_le32(&hdr[0..4]);
    if n_props > 4096 {
        return None;
    }
    let mut at = node + 8;
    for _ in 0..n_props {
        let end = adt_prop_end(buf, at)?;
        let key_raw = &buf[at..at + 32];
        let klen = key_raw.iter().position(|&b| b == 0).unwrap_or(32);
        if &key_raw[..klen] == name {
            let plen = (adt_le32(&buf[at + 32..at + 36]) & 0x7fff_ffff) as usize;
            return buf.get(at + 36..at + 36 + plen);
        }
        at = end;
    }
    None
}

fn adt_find_child(buf: &[u8], node: usize, child_name: &[u8]) -> Option<usize> {
    let hdr = buf.get(node..node.checked_add(8)?)?;
    let n_props = adt_le32(&hdr[0..4]);
    let n_children = adt_le32(&hdr[4..8]);
    if n_props > 4096 || n_children > 1024 {
        return None;
    }
    let mut at = node + 8;
    for _ in 0..n_props {
        at = adt_prop_end(buf, at)?;
    }
    for _ in 0..n_children {
        if let Some(nm) = adt_get_prop(buf, at, b"name") {
            if nm.len() == child_name.len() + 1
                && &nm[..child_name.len()] == child_name
                && nm[child_name.len()] == 0
            {
                return Some(at);
            }
        }
        let mut nodes = 0u32;
        at = adt_node_end(buf, at, 0, &mut nodes)?;
    }
    None
}

fn adt_decode_aux(
    data: &[u8],
    dies_out: &mut u32,
    count_out: &mut u32,
    floor_mv_out: &mut [u32; 2],
    freq_out: &mut [u32; 16],
    volt_out: &mut [[u32; 16]; 2],
) -> bool {
    if data.len() < 24 {
        return false;
    }
    let dies_u64 = adt_le64(&data[0..8]);
    let count_u64 = adt_le64(&data[8..16]);
    if (dies_u64 != 1 && dies_u64 != 2) || !(2..=16).contains(&count_u64) {
        return false;
    }
    let dies = dies_u64 as usize;
    let count = count_u64 as usize;
    if data.len() != 16 + dies * count * 16 + dies * 8 {
        return false;
    }

    for d in 0..dies {
        let floor_off = 16 + dies * count * 16 + d * 8;
        let floor_uv = adt_le64(&data[floor_off..floor_off + 8]);
        if !(100_000..=1_300_000).contains(&floor_uv) {
            return false;
        }
        floor_mv_out[d] = (floor_uv / 1000) as u32;
        for i in 0..count {
            let off = 16 + (d * count + i) * 16;
            let uv = adt_le64(&data[off..off + 8]);
            let hz = adt_le64(&data[off + 8..off + 16]);
            if !(100_000..=1_300_000).contains(&uv) || !(1_000_000..=3_000_000_000).contains(&hz) {
                return false;
            }
            let mhz = (hz / 1_000_000) as u32;
            if d == 0 {
                freq_out[i] = mhz;
            } else if mhz != freq_out[i] {
                return false;
            }
            volt_out[d][i] = uv.div_ceil(1000) as u32;
        }
    }

    *dies_out = dies as u32;
    *count_out = count as u32;
    true
}

fn adt_count_mccs(buf: &[u8], arm_io: usize, cs_dies: u32, afr_dies: u32) -> u32 {
    let Some(mcc) = adt_find_child(buf, arm_io, b"mcc") else {
        return 0;
    };
    let Some(reg) = adt_get_prop(buf, mcc, b"reg") else {
        return 0;
    };
    if reg.len() % 16 != 0 {
        return 0;
    }

    let mut count = 0u32;
    let mut die0_count = 0u32;
    let mut die1_count = 0u32;
    let mut in_die1 = false;
    let mut die0_base = 0u64;
    let mut next = 0u64;

    for entry in reg.chunks_exact(16) {
        let base = adt_le64(&entry[0..8]);
        let size = adt_le64(&entry[8..16]);

        if size != 0x200_0000 {
            if count != 0 {
                return 0;
            }
            continue;
        }
        let Some(end) = base.checked_add(size) else {
            return 0;
        };
        if count == 0 {
            die0_base = base;
            die0_count = 1;
        } else if base == next {
            if in_die1 {
                die1_count += 1;
            } else {
                die0_count += 1;
            }
        } else if !in_die1 && die0_base.checked_add(ADT_DIE_STRIDE) == Some(base) {
            in_die1 = true;
            die1_count = 1;
        } else {
            return 0;
        }
        next = end;
        count += 1;
    }

    // Each available clock table must cover the same dies as the MCC windows.
    let dies = if in_die1 { 2 } else { 1 };
    if (cs_dies != 0 && cs_dies != dies) || (afr_dies != 0 && afr_dies != dies) {
        return 0;
    }
    if in_die1 && die1_count != die0_count {
        return 0;
    }
    if !(1..=64).contains(&count) {
        return 0;
    }
    count
}

fn adt_match_layout_clusters(
    raw: &AdtRawPerf,
    tables: usize,
    main_idx: &[u8],
    aux_idx: &[u8],
    out: &mut AdtGpuClassic,
) -> bool {
    let rows = main_idx.len();
    for i in 0..rows {
        let m = usize::from(main_idx[i]);
        let a = usize::from(aux_idx[i]);
        if raw.freq[m] != raw.sram_freq[m] || raw.freq[a] != raw.sram_freq[a] {
            return false;
        }
        for t in 0..tables {
            if raw.volt[t][m] != raw.volt[t][a] || raw.sram_volt[t][m] != raw.sram_volt[t][a] {
                return false;
            }
        }
        out.freq_mhz[i] = raw.freq[m];
        out.aux_freq_mhz[i] = raw.freq[a];
        for t in 0..tables {
            out.volt_mv[t][i] = raw.volt[t][m];
            out.sram_mv[t][i] = raw.sram_volt[t][m];
        }
    }
    true
}

fn adt_parse_gpu_classic(buf: &[u8], out: &mut AdtGpuClassic) -> usize {
    const LAY9_M: [u8; 9] = [0, 1, 2, 3, 5, 7, 9, 11, 13];
    const LAY9_A: [u8; 9] = [0, 1, 2, 3, 4, 6, 8, 10, 12];
    const LAY10_M: [u8; 10] = [0, 1, 2, 3, 5, 7, 9, 11, 13, 15];
    const LAY10_A: [u8; 10] = [0, 1, 2, 3, 4, 6, 8, 10, 12, 14];
    const LAY11_M: [u8; 11] = [0, 1, 2, 3, 4, 6, 8, 10, 12, 14, 15];
    const LAY11_A: [u8; 11] = [0, 1, 2, 3, 4, 5, 7, 9, 11, 13, 15];

    let Ok(mut raw) = KBox::init(pin_init::zeroed::<AdtRawPerf>(), GFP_KERNEL) else {
        return 0;
    };

    let Some(arm_io) = adt_find_child(buf, 0, b"arm-io") else {
        return 0;
    };
    let Some(sgx) = adt_find_child(buf, arm_io, b"sgx") else {
        return 0;
    };

    let Some(p_cnt) = adt_get_prop(buf, sgx, b"perf-state-count") else {
        return 0;
    };
    if p_cnt.len() != 4 {
        return 0;
    }
    let count = adt_le32(p_cnt) as usize;
    if !(2..=32).contains(&count) {
        return 0;
    }

    let mut tables = 1usize;
    if let Some(p_tbl) = adt_get_prop(buf, sgx, b"perf-state-table-count") {
        if p_tbl.len() != 4 {
            return 0;
        }
        tables = adt_le32(p_tbl) as usize;
        if !(1..=ADT_CLASSIC_MAX_TABLES).contains(&tables) {
            return 0;
        }
    }

    let need = tables * count * 8;
    let Some(p_states) = adt_get_prop(buf, sgx, b"perf-states") else {
        return 0;
    };
    if p_states.len() < need {
        return 0;
    }
    let Some(p_sram) = adt_get_prop(buf, sgx, b"perf-states-sram") else {
        return 0;
    };
    if p_sram.len() < need {
        return 0;
    }

    for t in 0..tables {
        let tc = &p_states[t * count * 8..];
        let ts = &p_sram[t * count * 8..];

        for i in 0..count {
            let hz = adt_le32(&tc[i * 8..i * 8 + 4]);
            let mv = adt_le32(&tc[i * 8 + 4..i * 8 + 8]);
            let shz = adt_le32(&ts[i * 8..i * 8 + 4]);
            let smv = adt_le32(&ts[i * 8 + 4..i * 8 + 8]);

            if hz > 3_000_000_000
                || shz > 3_000_000_000
                || ((i == 0) != (hz == 0))
                || ((i == 0) != (shz == 0))
                || !(100..=1100).contains(&mv)
                || !(100..=1100).contains(&smv)
            {
                return 0;
            }
            if t == 0 {
                raw.freq[i] = hz / 1_000_000;
                raw.sram_freq[i] = shz / 1_000_000;
            } else if hz / 1_000_000 != raw.freq[i] || shz / 1_000_000 != raw.sram_freq[i] {
                return 0;
            }
            raw.volt[t][i] = mv;
            raw.sram_volt[t][i] = smv;
        }
    }

    let mut rows = 0usize;
    if count == 14 && adt_match_layout_clusters(&raw, tables, &LAY9_M, &LAY9_A, out) {
        rows = 9;
    } else if count == 16 && adt_match_layout_clusters(&raw, tables, &LAY10_M, &LAY10_A, out) {
        rows = 10;
    } else if count == 16 && adt_match_layout_clusters(&raw, tables, &LAY11_M, &LAY11_A, out) {
        rows = 11;
    } else if count <= if tables > 1 { 11 } else { 16 } {
        let mut ok = true;
        for i in 0..count {
            if raw.freq[i] != raw.sram_freq[i] {
                ok = false;
                break;
            }
            out.freq_mhz[i] = raw.freq[i];
            out.aux_freq_mhz[i] = raw.freq[i];
            for t in 0..tables {
                out.volt_mv[t][i] = raw.volt[t][i];
                out.sram_mv[t][i] = raw.sram_volt[t][i];
            }
        }
        if ok {
            rows = count;
        }
    }

    if rows >= 2 {
        out.rows = rows as u32;
        out.tables = tables as u32;
        if let Some(p_cs) = adt_get_prop(buf, sgx, b"cs-perf-states") {
            adt_decode_aux(
                p_cs,
                &mut out.cs_dies,
                &mut out.cs_count,
                &mut out.cs_sram_floor_mv,
                &mut out.cs_freq_mhz,
                &mut out.cs_volt_mv,
            );
        }
        if let Some(p_afr) = adt_get_prop(buf, sgx, b"afr-perf-states") {
            adt_decode_aux(
                p_afr,
                &mut out.afr_dies,
                &mut out.afr_count,
                &mut out.afr_sram_floor_mv,
                &mut out.afr_freq_mhz,
                &mut out.afr_volt_mv,
            );
        }
        out.memory_controllers = adt_count_mccs(buf, arm_io, out.cs_dies, out.afr_dies);
        if let Some(p_clks) = adt_get_prop(buf, sgx, b"gpu-pwr-sample-period-aic-clks") {
            if p_clks.len() == 4 {
                out.power_sample_clks = adt_le32(p_clks);
            }
        }
        if let Some(pmgr) = adt_find_child(buf, arm_io, b"pmgr") {
            if let Some(clpc) = adt_find_child(buf, pmgr, b"clpc") {
                if let Some(p_tc) = adt_get_prop(buf, clpc, b"cpu-avg-limiter-input-tc") {
                    if p_tc.len() == 4 {
                        out.avg_power_filter_tc_ms = adt_le32(p_tc);
                    }
                }
            }
        }
    }

    rows
}

fn adt_read_gpu_classic(out: &mut AdtGpuClassic) -> usize {
    // SAFETY: `AdtGpuClassic` is `Zeroable`; zeroing in place avoids placing a ~1.6 KiB
    // default temporary on the kernel stack.
    unsafe { core::ptr::write_bytes(core::ptr::from_mut(out), 0, 1) };

    let Some(rmem) = of::find_node_by_path(c"/reserved-memory") else {
        return 0;
    };

    let mut res = None;
    for child in rmem.available_children() {
        if child.is_compatible(c"phram").is_none() {
            continue;
        }
        if child.property_read_string(c"label").ok() != Some(c"adt") {
            continue;
        }
        if child.property_present(c"reusable") {
            continue;
        }
        if let Ok(r) = child.address_to_resource(0) {
            res = Some(r);
            break;
        }
    }
    drop(rmem);

    let Some(res) = res else {
        return 0;
    };
    let Ok(sz) = usize::try_from(res.size()) else {
        return 0;
    };
    if res.start() == 0 || !(64..=ADT_MAX_SIZE).contains(&sz) {
        return 0;
    }

    // SAFETY: `res` is a non-reusable `phram` ADT reserved-memory region; we only read bytes
    // from it and initiate no DMA.
    let Ok(mapped) = (unsafe { Mem::try_new(res, MemFlag::WB.into()) }) else {
        return 0;
    };
    let mut buf = match KVVec::with_capacity(sz, GFP_KERNEL) {
        Ok(v) => v,
        Err(_) => return 0,
    };
    // SAFETY: `mapped.ptr()` is valid for `sz` readable bytes while `mapped` is alive.
    let src = unsafe { core::slice::from_raw_parts(mapped.ptr().cast_const(), sz) };
    if buf.extend_from_slice(src, GFP_KERNEL).is_err() {
        return 0;
    }
    drop(mapped);

    adt_parse_gpu_classic(&buf, out)
}

#[inline]
pub(crate) fn adt_read_gpu_classic_into(out: &mut AdtGpuClassic) -> bool {
    let n = adt_read_gpu_classic(out);
    n >= 2 && (1..=(ADT_CLASSIC_MAX_TABLES as u32)).contains(&out.tables)
}

#[inline]
pub(crate) fn adt_read_gpu_opps(
    freq: &mut [u32],
    aux_freq: &mut [u32],
    volt: &mut [u32],
    sram: &mut [u32],
) -> usize {
    let max_n = freq
        .len()
        .min(aux_freq.len())
        .min(volt.len())
        .min(sram.len());
    if max_n < 2 {
        return 0;
    }
    let Ok(mut classic) = KBox::init(pin_init::zeroed::<AdtGpuClassic>(), GFP_KERNEL) else {
        return 0;
    };
    let rows = adt_read_gpu_classic(&mut classic);
    if rows < 2 || classic.tables != 1 {
        return 0;
    }
    let n = rows.min(max_n);
    for i in 0..n {
        freq[i] = classic.freq_mhz[i];
        aux_freq[i] = classic.aux_freq_mhz[i];
        volt[i] = classic.volt_mv[0][i];
        sram[i] = classic.sram_mv[0][i];
    }
    n
}

#[kernel::macros::kunit_tests(aurora_shim_of)]
mod tests {
    use super::*;

    fn push_le32(buf: &mut KVVec<u8>, v: u32) {
        buf.extend_from_slice(&v.to_le_bytes(), GFP_KERNEL).unwrap();
    }

    fn push_le64(buf: &mut KVVec<u8>, v: u64) {
        buf.extend_from_slice(&v.to_le_bytes(), GFP_KERNEL).unwrap();
    }

    fn push_prop(buf: &mut KVVec<u8>, name: &[u8], val: &[u8]) {
        let mut key = [0u8; 32];
        key[..name.len()].copy_from_slice(name);
        buf.extend_from_slice(&key, GFP_KERNEL).unwrap();
        push_le32(buf, val.len() as u32);
        buf.extend_from_slice(val, GFP_KERNEL).unwrap();
        let pad = (4 - (val.len() & 3)) & 3;
        for _ in 0..pad {
            buf.push(0, GFP_KERNEL).unwrap();
        }
    }

    fn build_aux_blob(dies: u64, count: u64, floor_uv: [u64; 2], base_mhz: u64) -> KVVec<u8> {
        let mut v = KVVec::new();
        push_le64(&mut v, dies);
        push_le64(&mut v, count);
        for d in 0..(dies as usize) {
            for i in 0..(count as usize) {
                let uv = 650_001 + (d as u64) * 10_000 + (i as u64) * 25_000;
                let hz = (base_mhz + (i as u64) * 100) * 1_000_000;
                push_le64(&mut v, uv);
                push_le64(&mut v, hz);
            }
        }
        for d in 0..(dies as usize) {
            push_le64(&mut v, floor_uv[d]);
        }
        v
    }

    fn build_classic_adt(count: u32, tables: u32, two_die: bool) -> KVVec<u8> {
        let mut states = KVVec::new();
        let mut sram = KVVec::new();
        for t in 0..tables {
            for i in 0..count {
                let hz = if i == 0 { 0 } else { (300 + i * 50) * 1_000_000 };
                // For count == 14 (lay9), pair indices (4,5),(6,7),(8,9),(10,11),(12,13) share volts.
                let v_idx = if count == 14 && i >= 4 {
                    (i - 4) / 2 + 4
                } else {
                    i
                };
                let mv = 600 + t * 10 + v_idx * 15;
                let smv = 720 + t * 5 + v_idx * 10;
                push_le32(&mut states, hz);
                push_le32(&mut states, mv);
                push_le32(&mut sram, hz);
                push_le32(&mut sram, smv);
            }
        }

        let dies = if two_die { 2 } else { 1 };
        let cs = build_aux_blob(dies, 3, [720_500, 730_900], 400);
        let afr = build_aux_blob(dies, 2, [700_000, 710_000], 500);

        let mut mcc_reg = KVVec::new();
        // Leading non-0x200_0000 entry should be skipped cleanly.
        push_le64(&mut mcc_reg, 0x1_0000_0000);
        push_le64(&mut mcc_reg, 0x10_0000);
        // Die 0: 2 MCC windows of 0x200_0000.
        push_le64(&mut mcc_reg, 0x2_0000_0000);
        push_le64(&mut mcc_reg, 0x200_0000);
        push_le64(&mut mcc_reg, 0x2_0200_0000);
        push_le64(&mut mcc_reg, 0x200_0000);
        if two_die {
            push_le64(&mut mcc_reg, 0x2_0000_0000 + ADT_DIE_STRIDE);
            push_le64(&mut mcc_reg, 0x200_0000);
            push_le64(&mut mcc_reg, 0x2_0200_0000 + ADT_DIE_STRIDE);
            push_le64(&mut mcc_reg, 0x200_0000);
        }

        let mut buf = KVVec::new();
        // Root node: 0 props, 1 child ("arm-io")
        push_le32(&mut buf, 0);
        push_le32(&mut buf, 1);

        // arm-io: 1 prop ("name"), 3 children ("sgx", "mcc", "pmgr")
        push_le32(&mut buf, 1);
        push_le32(&mut buf, 3);
        push_prop(&mut buf, b"name", b"arm-io\0");

        // sgx: 8 props, 0 children
        push_le32(&mut buf, 8);
        push_le32(&mut buf, 0);
        push_prop(&mut buf, b"name", b"sgx\0");
        push_prop(&mut buf, b"perf-state-count", &count.to_le_bytes());
        push_prop(&mut buf, b"perf-state-table-count", &tables.to_le_bytes());
        push_prop(&mut buf, b"perf-states", &states);
        push_prop(&mut buf, b"perf-states-sram", &sram);
        push_prop(&mut buf, b"cs-perf-states", &cs);
        push_prop(&mut buf, b"afr-perf-states", &afr);
        push_prop(&mut buf, b"gpu-pwr-sample-period-aic-clks", &24000u32.to_le_bytes());

        // mcc: 2 props, 0 children
        push_le32(&mut buf, 2);
        push_le32(&mut buf, 0);
        push_prop(&mut buf, b"name", b"mcc\0");
        push_prop(&mut buf, b"reg", &mcc_reg);

        // pmgr: 1 prop, 1 child ("clpc")
        push_le32(&mut buf, 1);
        push_le32(&mut buf, 1);
        push_prop(&mut buf, b"name", b"pmgr\0");

        // clpc: 2 props, 0 children
        push_le32(&mut buf, 2);
        push_le32(&mut buf, 0);
        push_prop(&mut buf, b"name", b"clpc\0");
        push_prop(&mut buf, b"cpu-avg-limiter-input-tc", &500u32.to_le_bytes());

        buf
    }

    #[test]
    fn adt_parse_lay9_two_die() {
        let blob = build_classic_adt(14, 2, true);
        let mut out = KBox::init(pin_init::zeroed::<AdtGpuClassic>(), GFP_KERNEL).unwrap();
        let rows = adt_parse_gpu_classic(&blob, &mut out);
        assert_eq!(rows, 9);
        assert_eq!(out.rows, 9);
        assert_eq!(out.tables, 2);
        assert_eq!(out.freq_mhz[0], 0);
        assert_eq!(out.freq_mhz[4], 300 + 5 * 50);
        assert_eq!(out.aux_freq_mhz[4], 300 + 4 * 50);
        assert_eq!(out.volt_mv[0][4], 600 + 4 * 15);
        assert_eq!(out.volt_mv[1][4], 610 + 4 * 15);
        assert_eq!(out.cs_dies, 2);
        assert_eq!(out.cs_count, 3);
        assert_eq!(out.cs_sram_floor_mv, [720, 730]);
        assert_eq!(out.cs_volt_mv[0][0], 651);
        assert_eq!(out.cs_volt_mv[1][0], 661);
        assert_eq!(out.afr_dies, 2);
        assert_eq!(out.afr_count, 2);
        assert_eq!(out.memory_controllers, 4);
        assert_eq!(out.power_sample_clks, 24000);
        assert_eq!(out.avg_power_filter_tc_ms, 500);
    }

    #[test]
    fn adt_parse_direct_and_malformed() {
        let blob = build_classic_adt(5, 1, false);
        let mut out = KBox::init(pin_init::zeroed::<AdtGpuClassic>(), GFP_KERNEL).unwrap();
        assert_eq!(adt_parse_gpu_classic(&blob, &mut out), 5);
        assert_eq!(out.memory_controllers, 2);

        // Truncated blob must safely return 0 without panicking.
        let mut bad = KBox::init(pin_init::zeroed::<AdtGpuClassic>(), GFP_KERNEL).unwrap();
        assert_eq!(adt_parse_gpu_classic(&blob[..12], &mut bad), 0);
    }

    #[test]
    fn null_dev_and_bounds_contracts() {
        let null_dev = core::ptr::null_mut();
        assert_eq!(mem_region_count(null_dev), 0);
        assert_eq!(mem_region_bounds_at(null_dev, 0), Err(EINVAL));
        assert!(mem_region_map(null_dev, c"foo").is_none());

        let mut u32s = [0u32; 2];
        let mut u64s = [0u64; 2];
        assert_eq!(of_read_u32_array(null_dev, c"x", &mut u32s), ENODEV.to_errno());
        assert_eq!(
            of_read_u32_array_exact(null_dev, c"x", &mut u32s),
            ENODEV.to_errno()
        );
        assert_eq!(
            of_read_u64_array_exact(null_dev, c"x", &mut u64s),
            ENODEV.to_errno()
        );
        assert_eq!(of_read_u32_var(null_dev, c"x", &mut u32s), 0);

        let mut empty_str = [];
        assert_eq!(of_read_chosen_string(c"x", &mut empty_str), EINVAL.to_errno());

        let mut f = [0u32; 4];
        let mut v = [0u32; 4];
        let mut s = [0u32; 4];
        let mut v1 = [0u32; 4];
        let mut s1 = [0u32; 4];
        assert_eq!(
            of_read_opps(null_dev, &mut f, &mut v, &mut s, &mut v1, &mut s1),
            (0, 1)
        );
        assert_eq!(of_read_aux_opps(null_dev, &mut f, &mut v, &mut v1), (0, 1, 0));

        let mut hz = [0u64; 2];
        let mut core_uv = [[0u32; 2]; 2];
        let mut sram_uv = [[0u32; 2]; 2];
        let mut cells = [0u32; 2];
        let mut scells = [0u32; 2];
        assert_eq!(
            of_read_opp_cells(
                null_dev,
                c"operating-points-v2",
                &mut hz,
                &mut core_uv,
                &mut sram_uv,
                &mut cells,
                &mut scells
            ),
            Err(ENODEV)
        );

        let mut pwr = [0u32; 2];
        let mut vm = [0u32; 4];
        assert_eq!(
            of_read_v27_2_opps(null_dev, c"t", &mut hz, &mut pwr, &mut vm, &mut cells, 0),
            EINVAL.to_errno()
        );
        assert_eq!(
            of_read_v27_2_opps(null_dev, c"t", &mut hz, &mut pwr, &mut vm, &mut cells, 2),
            EINVAL.to_errno()
        );
    }
}
