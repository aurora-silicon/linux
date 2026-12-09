// SPDX-License-Identifier: GPL-2.0-only

//! M5 (HAL300) compute private-memory planning.
//!
//! A compute packet may carry the storage demand of each linked dispatch in its command
//! stream (`DRM_AURORA_SUB_RESOURCES`). The kernel folds every program into one demand,
//! sizes the queue's USC private-memory pool from it, and programs the dispatch's resource
//! control and policy words from the same plan.
//!
//! This is the stock drm/asahi G17 mechanism, ported without changing its arithmetic:
//! `fw/m5/render_demand.rs` (`RenderDemand::{new, include_compute, merge, resource_flags,
//! requirements}`), `fw/m5/pool_budget.rs` (`RenderBudget::{new, sizes}`, `Sizes::geometry`),
//! `fw/m5/pool.rs` (`PoolGeometry::g17s`) and `render_resources.rs`
//! (`M5Policy::{new, plan_compute}`), including every constant. Only the compute path
//! without SCS scratch is ported: the UAPI has no ray-query SCS layout, so
//! `compute_scs_requirements` would never add to the request.

use kernel::prelude::*;
use kernel::uapi;

use crate::chip::M5Board;

/// Configured G17S context storage per enabled core (stock `M5Policy::new` `CONTEXT_FLOOR`).
const CONTEXT_FLOOR: u32 = 96;
/// Resident warps per core and shared-memory budget per core: device policy, not API
/// limits (stock `M5Policy::plan_compute_scs` passes `96, 114688` to `include_compute`).
const RESIDENT_WARPS: u32 = 96;
const SHARED_BUDGET: u32 = 114688;
/// Resource-control word of a dispatch without a plan (stock `queue/compute.rs`
/// `plan.map_or(0x54b, ..)`): one primary unit, equal to the plan of an empty program.
pub(crate) const DEFAULT_RESOURCE_CONTROL: u64 = 0x54b;
/// Low half of the first resource-policy write; the plan's pressure fills bits 32.. (stock
/// `queue/compute.rs` `u64::from(p.pressure) << 32 | 0x0040_0020`).
const RESOURCE_POLICY_LOW: u64 = 0x0040_0020;
/// Resource-policy word of a dispatch without a plan (stock `plan.map_or(0xf5_0040_0020, ..)`).
pub(crate) const DEFAULT_RESOURCE_POLICY: u64 = 0xf5_0040_0020;
/// Bytes of a compute pool built without a plan: stock `compute_m5`'s `PoolGeometry::g17s(8)`
/// on the M5 Pro, eight 4 MiB blocks. A board with larger blocks holds the same bytes in fewer
/// ([`default_pool_blocks`]): eight of them and their directory would not fit a queue's 64 MiB
/// window. A planned pool grows to what its dispatches need.
pub(crate) const DEFAULT_POOL_BYTES: usize = 8 * 0x40_0000;

/// Blocks of a compute pool built without a plan on `board`.
pub(crate) const fn default_pool_blocks(board: &M5Board) -> usize {
    DEFAULT_POOL_BYTES / board.block_bytes()
}
/// Largest private-memory directory the ring addressing allows, in 4 KiB pages (stock
/// `pool.rs` `RING_MAX_PAGES`).
pub(crate) const RING_MAX_PAGES: u64 = 0x3ff800;
/// GPU page of the directory and block-list allocations (stock `pool.rs` `GPU_PAGE`).
const GPU_PAGE: usize = 0x4000;
const _: () = {
    assert!(crate::chip::M5_J714.block_bytes().is_power_of_two());
    assert!(crate::chip::M5_J716C.block_bytes().is_power_of_two());
    assert!(DEFAULT_POOL_BYTES % crate::chip::M5_J716C.block_bytes() == 0);
    assert!(core::mem::size_of::<uapi::drm_aurora_compute_program>() == 32);
    assert!(core::mem::size_of::<uapi::drm_aurora_sub_resources>() == 24);
};

fn add(a: u64, b: u64) -> Result<u64> {
    a.checked_add(b).ok_or(EINVAL)
}
fn mul(a: u64, b: u64) -> Result<u64> {
    a.checked_mul(b).ok_or(EINVAL)
}
fn count(value: u64) -> Result<u32> {
    value.try_into().map_err(|_| EINVAL)
}
fn pages(value: u64, size: u64) -> Result<u64> {
    Ok(add(value, size - 1)? / size)
}

/// Storage and execution width of one linked compute dispatch (stock `ComputeStorage`).
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub(crate) struct ComputeStorage {
    pub(crate) primary_bytes: u32,
    pub(crate) secondary_bytes: u32,
    pub(crate) linked_bytes: u32,
    pub(crate) minimum_primary_bytes: u32,
    pub(crate) threadgroup_bytes: u32,
    pub(crate) threads: u32,
}

impl ComputeStorage {
    /// Validate one UAPI entry: reserved words are zero and a dispatch has threads (stock
    /// `ComputePrograms::parse`).
    pub(crate) fn from_uapi(entry: &uapi::drm_aurora_compute_program) -> Result<Self> {
        if entry.flags != 0 || entry.pad != 0 || entry.threads == 0 {
            return Err(EINVAL);
        }
        Ok(Self {
            primary_bytes: entry.primary_bytes,
            secondary_bytes: entry.secondary_bytes,
            linked_bytes: entry.linked_bytes,
            minimum_primary_bytes: entry.minimum_primary_bytes,
            threadgroup_bytes: entry.threadgroup_bytes,
            threads: entry.threads,
        })
    }
}

/// One submission's maximum pressure across its linked compute programs (stock
/// `RenderDemand`, compute fields). Different programs may maximize different dimensions.
#[derive(Clone, Copy, Default)]
pub(crate) struct ComputeDemand {
    counts: [u32; 5],
    minimum_pages: u32,
    ideal_pages: u32,
    pressure: u32,
    clusters: u64,
    maximum: u64,
    total: u64,
    floor: u64,
    included: bool,
}

impl ComputeDemand {
    fn new(core_masks: &[u64], nominal_cores: u32, ptc_floor: u32) -> Result<Self> {
        let clusters = core_masks.len() as u64;
        let maximum = u64::from(core_masks.iter().map(|m| m.count_ones()).max().unwrap_or(0));
        let total = core_masks
            .iter()
            .try_fold(0u64, |n, m| add(n, u64::from(m.count_ones())))?;
        if total == 0 || ptc_floor == 0 || u64::from(nominal_cores) < total {
            return Err(EINVAL);
        }
        Ok(Self {
            counts: [0; 5],
            minimum_pages: 0,
            ideal_pages: 0,
            pressure: 0,
            clusters,
            maximum,
            total,
            floor: u64::from(ptc_floor),
            included: false,
        })
    }

    /// Compute storage is evaluated per dispatch before merging component maxima.
    pub(crate) fn include(&mut self, storage: ComputeStorage) -> Result {
        if storage.threads == 0 {
            return Err(EINVAL);
        }
        let frame = mul(
            add(
                u64::from(storage.primary_bytes),
                u64::from(storage.linked_bytes),
            )?
            .max(u64::from(storage.minimum_primary_bytes)),
            32,
        )?;
        let frame = add(frame, 0x4380)?;
        let secondary = mul(u64::from(storage.secondary_bytes), 32)?;
        let primary_large = pages(frame, 0x10000)?;
        let secondary_large = pages(secondary, 0x10000)?;
        let small = add(pages(frame, 0x1000)?, pages(secondary, 0x1000)?)?;
        let large = add(primary_large, secondary_large)?;
        let shared = u64::from(storage.threadgroup_bytes);
        let shared_small = pages(shared, 0x1000)?;
        let shared_large = pages(shared, 0x10000)?;
        let warps = pages(u64::from(storage.threads), 32)?;
        let mut groups = u64::from(RESIDENT_WARPS) / warps;
        if shared != 0 {
            let aligned_shared = mul(pages(shared, 64)?, 64)?;
            groups = groups.min(u64::from(SHARED_BUDGET) / aligned_shared);
        }
        if groups == 0 {
            return Err(EINVAL);
        }
        let pressure = add(
            add(
                mul(mul(groups, warps)?.min(96), small)?,
                mul(mul(groups, warps)?.min(10), large)?,
            )?,
            add(
                mul(groups, shared_small)?,
                mul(groups.min(8), shared_large)?,
            )?,
        )?;
        let Self {
            maximum,
            total,
            floor,
            ..
        } = *self;
        let group_large = mul(warps.min(10), large)?;
        let tile = add(shared_small, shared_large)?;
        let transient = add(add(mul(warps, small)?, group_large)?, tile)?;
        let transient = add(transient.saturating_sub(floor), tile)?;
        let base = add(mul(maximum, add(floor, 11)?)?, 58)?;
        let tail = add(add(large, shared_large)?, 64)?;
        let minimum = add(
            add(add(base, tail)?, mul(transient, maximum)?)?,
            mul(add(shared_large, group_large)?, total)?,
        )?;
        let ideal = add(
            add(base, tail)?,
            mul(pressure.saturating_sub(floor), maximum)?,
        )?;
        self.merge(
            [
                count(primary_large)?,
                count(secondary_large)?,
                count(shared_large)?,
                0,
                0,
            ],
            minimum,
            ideal,
            pressure,
        )
    }

    fn merge(&mut self, parts: [u32; 5], minimum: u64, ideal: u64, pressure: u64) -> Result {
        let clusters = self.clusters;
        // Stored page counts are signed before conversion to byte counts. Reject an
        // unrepresentable request instead of wrapping into a small pool.
        let round = |value| -> Result<u32> {
            let value = add(mul(value, clusters)?, 7)? & !7;
            if value > i32::MAX as u64 {
                return Err(EINVAL);
            }
            count(value)
        };
        let mut next = *self;
        next.minimum_pages = next.minimum_pages.max(round(minimum)?);
        next.ideal_pages = next.ideal_pages.max(round(ideal)?);
        next.pressure = next.pressure.max(count(pressure)?);
        for (out, value) in next.counts.iter_mut().zip(parts) {
            *out = (*out).max(value);
        }
        next.resource_flags()?;
        next.included = true;
        *self = next;
        Ok(())
    }

    fn resource_flags(&self) -> Result<u64> {
        let [primary, secondary, shared, imageblock, multisample] = self.counts;
        if primary > 0xff
            || secondary > 0xf
            || shared > 3
            || imageblock > 0xff
            || multisample > 0xff
        {
            return Err(EINVAL);
        }
        Ok(0x14b
            | (u64::from(primary) << 10)
            | (u64::from(secondary) << 18)
            | (u64::from(shared) << 22)
            | (u64::from(imageblock) << 24)
            | (u64::from(multisample) << 32))
    }

    fn requirements(&self) -> Result<Requirements> {
        if !self.included {
            return Err(EINVAL);
        }
        let counts = self
            .counts
            .iter()
            .try_fold(0u64, |n, &v| add(n, u64::from(v)))?;
        let render_target = mul(
            add(add(mul(self.maximum, 11)?, counts)?, 10)?,
            self.clusters,
        )?;
        Ok(Requirements {
            minimum_bytes: u64::from(self.minimum_pages) << 12,
            ideal_bytes: u64::from(self.ideal_pages) << 12,
            render_target_pages: count(render_target)?,
        })
    }
}

/// Stock `Requirements` of a compute request without SCS spill or self reservation.
#[derive(Clone, Copy)]
struct Requirements {
    minimum_bytes: u64,
    ideal_bytes: u64,
    render_target_pages: u32,
}

/// Shared-pool private-memory budget (stock `RenderBudget`): counts describe hardware and
/// simultaneous work; byte requirements come from the submitted programs.
#[derive(Clone, Copy)]
struct Budget {
    active_cores: u32,
    constant_pages: u32,
    active_kicks: u32,
    /// The board's block size, which pools are sized in.
    block: u64,
}

impl Budget {
    fn new(board: &M5Board, core_masks: &[u64], ptc_floor: u32, active_kicks: u32) -> Result<Self> {
        let mut active_cores = 0u32;
        let mut cluster_cores = 0u32;
        for mask in core_masks {
            let n = mask.count_ones();
            active_cores = active_cores.checked_add(n).ok_or(EINVAL)?;
            cluster_cores = cluster_cores.max(n);
        }
        if active_cores == 0 || active_kicks == 0 || ptc_floor == 0 {
            return Err(EINVAL);
        }
        let constant_pages = cluster_cores
            .checked_mul(ptc_floor)
            .and_then(|n| n.checked_add(32))
            .and_then(|n| n.checked_mul(u32::try_from(core_masks.len()).ok()?))
            .ok_or(EINVAL)?;
        Ok(Self {
            active_cores,
            constant_pages,
            active_kicks,
            block: board.block_bytes() as u64,
        })
    }

    /// Stock `RenderBudget::sizes` with `History::default()`: nothing is retained between
    /// plans, so live demand alone sizes the pool.
    fn sizes(&self, request: Requirements) -> Result<(u64, u64)> {
        let reserved = u64::from(request.render_target_pages) << 12;
        if request.minimum_bytes < reserved || request.ideal_bytes < reserved {
            return Err(EINVAL);
        }
        // Every enabled USC has execution-state storage (no spill state without SCS).
        let execution = mul(u64::from(self.active_cores), 64 << 12)?;
        let constant = mul(
            u64::from(self.constant_pages),
            u64::from(self.active_kicks - 1) << 12,
        )?;
        let per_kick = mul(reserved, u64::from(self.active_kicks))?;
        let size = |base: u64| -> Result<u64> {
            let base = add(base, execution)?.checked_sub(reserved).ok_or(EINVAL)?;
            add(add(base, constant)?, per_kick)
        };
        let ideal = aligned(size(request.ideal_bytes)?, self.block)?;
        let minimum = aligned(size(request.minimum_bytes)?.min(ideal), self.block)?;
        if minimum == 0 || minimum > ideal {
            return Err(EINVAL);
        }
        Ok((minimum, ideal))
    }
}

fn aligned(bytes: u64, block: u64) -> Result<u64> {
    Ok(add(bytes, block - 1)? & !(block - 1))
}

fn round_page(bytes: usize) -> Result<usize> {
    bytes
        .checked_add(GPU_PAGE - 1)
        .map(|n| n & !(GPU_PAGE - 1))
        .ok_or(EINVAL)
}

/// G17S block-pool geometry (stock `PoolGeometry` with `g17s_render_blocks`): the full
/// address inventory is reserved in the directory, only `blocks` are allocated.
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub(crate) struct PoolGeometry {
    pub(crate) blocks: usize,
    /// The board's block size (stock `render_block_bytes()`).
    pub(crate) block_bytes: usize,
    pub(crate) directory_entries: u32,
    pub(crate) pages: u32,
    pub(crate) directory_bytes: usize,
    pub(crate) freelist_bytes: usize,
}

impl PoolGeometry {
    /// `blocks` of `board`'s blocks over its inventory (stock `PoolGeometry::g17s` with the
    /// board's `render_pool`).
    pub(crate) fn g17s(board: &M5Board, blocks: usize) -> Result<Self> {
        let directory_entries = board.dir_entries();
        let block_bytes = board.block_bytes();
        let pages = blocks
            .checked_mul(block_bytes / 0x1000)
            .and_then(|n| u32::try_from(n).ok())
            .ok_or(EINVAL)?;
        if blocks == 0 || pages > directory_entries {
            return Err(EINVAL);
        }
        let directory_bytes =
            round_page((directory_entries as usize).checked_mul(8).ok_or(EINVAL)?)?;
        let freelist_bytes = round_page(blocks.checked_mul(8).ok_or(EINVAL)?)?;
        if freelist_bytes >> 12 >= 1 << 20 {
            return Err(EINVAL);
        }
        Ok(Self {
            blocks,
            block_bytes,
            directory_entries,
            pages,
            directory_bytes,
            freelist_bytes,
        })
    }

    /// Bytes of one backing holding the directory, the block list and every block.
    pub(crate) fn backing_bytes(&self) -> Result<usize> {
        self.blocks
            .checked_mul(self.block_bytes)
            .and_then(|n| n.checked_add(self.directory_bytes))
            .and_then(|n| n.checked_add(self.freelist_bytes))
            .ok_or(EINVAL)
    }
}

/// The plan of one compute packet. Plain integers, so a zeroed `DecodedCmd` stays valid.
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub(crate) struct ComputePlan {
    pub(crate) minimum_bytes: u64,
    pub(crate) ideal_bytes: u64,
    pub(crate) geometry: PoolGeometry,
    pub(crate) resource_flags: u64,
    pub(crate) pressure: u32,
}

impl ComputePlan {
    /// Second resource-control write of the dispatch (`0x0d4a1`).
    pub(crate) fn resource_control(&self) -> u64 {
        self.resource_flags
    }

    /// First resource-policy write of the dispatch (`0x0a599`).
    pub(crate) fn resource_policy(&self) -> u64 {
        (u64::from(self.pressure) << 32) | RESOURCE_POLICY_LOW
    }
}

/// Frozen device topology and queue policy (stock `M5Policy`, compute half). No allocation.
#[derive(Clone, Copy)]
pub(crate) struct ComputePolicy {
    board: &'static M5Board,
    demand: ComputeDemand,
    budgets: [Budget; 2],
}

impl ComputePolicy {
    /// `core_masks` holds the enabled cores of each physical cluster (from the SGX core-mask
    /// registers); `cores_per_cluster` is the nominal count. Pools are sized in `board`'s blocks.
    pub(crate) fn new(
        board: &'static M5Board,
        core_masks: &[u64],
        cores_per_cluster: u32,
    ) -> Result<Self> {
        let clusters = u32::try_from(core_masks.len()).map_err(|_| EINVAL)?;
        let nominal = cores_per_cluster.checked_mul(clusters).ok_or(EINVAL)?;
        Ok(Self {
            board,
            demand: ComputeDemand::new(core_masks, nominal, CONTEXT_FLOOR)?,
            budgets: [
                Budget::new(board, core_masks, CONTEXT_FLOOR, 3)?,
                Budget::new(board, core_masks, CONTEXT_FLOOR, 2)?,
            ],
        })
    }

    /// An empty demand to fold a packet's programs into ([`ComputeDemand::include`]).
    pub(crate) fn demand(&self) -> ComputeDemand {
        self.demand
    }

    /// Plan `demand` for a queue of firmware priority class `priority`. The UMA pool class
    /// of realtime (class 0) keeps three kicks resident, every other class two.
    pub(crate) fn plan(&self, demand: &ComputeDemand, priority: u8) -> Result<ComputePlan> {
        let (budget, active_kicks) = match priority {
            0 => (&self.budgets[0], 3),
            1..=3 => (&self.budgets[1], 2),
            _ => return Err(EINVAL),
        };
        let (minimum_bytes, ideal_bytes) = budget.sizes(demand.requirements()?)?;
        let block = self.board.block_bytes() as u64;
        if ideal_bytes % block != 0 {
            return Err(EINVAL);
        }
        let blocks = usize::try_from(ideal_bytes / block).map_err(|_| EINVAL)?;
        Ok(ComputePlan {
            minimum_bytes,
            ideal_bytes,
            geometry: PoolGeometry::g17s(self.board, blocks)?,
            resource_flags: demand.resource_flags()?,
            pressure: (demand.pressure / active_kicks).clamp(96, 512),
        })
    }
}
