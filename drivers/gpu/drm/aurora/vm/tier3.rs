// SPDX-License-Identifier: GPL-2.0-only

//! Tier 3 (G13/G14) render scratch and compute preemption buffer mappings.

use super::*;

pub(super) struct VmTier3RenderScratch {
    pub(super) mem: GrownPages,
    ext_mem: Option<GrownPages>,
    pub(super) mapped_slots: usize,
    pub(super) multi_cluster: bool,
    pub(super) large_tpc: Option<GrownPages>,
    pub(super) large_tilemap: Option<GrownPages>,
}

impl Vm {
    fn map_tier3_render_scratch_slots(
        &self,
        mem: &PinnedPages,
        slot_start: usize,
        slot_count: usize,
        multi_cluster: bool,
    ) -> Result {
        use crate::v27_2_rt as t3;
        let slot_bytes = t3::tier3_render_scratch_slot_bytes(multi_cluster);
        let entries = slot_count * if multi_cluster { 6 } else { 4 };
        let mut batch: KVec<(u64, &[u64], u64)> = KVec::with_capacity(entries, GFP_KERNEL)?;
        for i in 0..slot_count {
            let s = slot_start + i;
            let base = i * slot_bytes;
            let va_off = (s as u64) * t3::TIER3_RENDER_SLOT_STRIDE;
            batch.push(
                (
                    t3::TIER3_RENDER_SCENE_SCRATCH_VA + va_off,
                    mem.range(base, t3::RENDER_SCENE_SCRATCH_BYTES)?,
                    PTE_GPU_SHARED_RW,
                ),
                GFP_KERNEL,
            )?;
            /* `tpc_buf` is FW-writable while staying per-ASID in user TTB0. */
            batch.push(
                (
                    t3::TIER3_RENDER_TPC_VA + va_off,
                    mem.range(base + t3::RENDER_SCRATCH_TPC_OFF, t3::RENDER_TPC_BYTES)?,
                    PTE_GPU_FW_USER_RW,
                ),
                GFP_KERNEL,
            )?;
            batch.push(
                (
                    t3::TIER3_RENDER_TILEMAP_VA + va_off,
                    mem.range(
                        base + t3::RENDER_SCRATCH_TILEMAP_OFF,
                        t3::RENDER_TILEMAP_BYTES,
                    )?,
                    PTE_GPU_SHARED_RW,
                ),
                GFP_KERNEL,
            )?;
            batch.push(
                (
                    t3::TIER3_RENDER_AUX_FB_VA + va_off,
                    mem.range(
                        base + t3::RENDER_SCRATCH_AUX_FB_OFF,
                        t3::RENDER_AUX_FB_BYTES,
                    )?,
                    PTE_GPU_SHARED_RW,
                ),
                GFP_KERNEL,
            )?;
            if multi_cluster {
                batch.push(
                    (
                        t3::TIER3_RENDER_CLUSTER_TILEMAPS_VA + va_off,
                        mem.range(
                            base + t3::RENDER_SCRATCH_CL_TILEMAPS_OFF,
                            t3::RENDER_CLUSTER_TILEMAPS_BYTES,
                        )?,
                        PTE_GPU_SHARED_RW,
                    ),
                    GFP_KERNEL,
                )?;
                batch.push(
                    (
                        t3::TIER3_RENDER_CLUSTER_META_VA + va_off,
                        mem.range(
                            base + t3::RENDER_SCRATCH_CL_META_OFF,
                            t3::RENDER_CLUSTER_META_BYTES,
                        )?,
                        PTE_GPU_SHARED_RW,
                    ),
                    GFP_KERNEL,
                )?;
            }
        }
        self.map_internal_batch(&batch)?;
        let mut tpc_ranges = [(0u64, 0u64); t3::RENDER_PASS_SLOTS];
        for (i, dst) in tpc_ranges.iter_mut().take(slot_count).enumerate() {
            let va_off = ((slot_start + i) as u64) * t3::TIER3_RENDER_SLOT_STRIDE;
            *dst = (t3::TIER3_RENDER_TPC_VA + va_off, t3::RENDER_TPC_BYTES as u64);
        }
        self.record_cached_internal_ranges(&tpc_ranges[..slot_count]);
        Ok(())
    }

    #[inline]
    pub(crate) fn tier3_render_mapped_slots(&self) -> usize {
        self.tier3_render_mapped_slots.load(Ordering::Acquire) as usize
    }

    /// Lazily allocate and map private per-VM Tier 3 render scratch buffers
    /// (`scene_scratch`, `tpc_buf`, `tilemap_buf`, `aux_fb`, plus multi-cluster buffers).
    /// Initially backs only `RENDER_PASS_SLOTS_BASE` (4) slots so idle or shallow VMs do
    /// not pin all 8 slots upfront; slots `4..8` are expanded on demand by
    /// `expand_tier3_render_scratch`.
    /// When `recovery_epoch` advances after a GPU recovery, zeroes the VM's scratch outside
    /// the device submit lock before reuse.
    pub(crate) fn ensure_tier3_render_scratch(
        &self,
        multi_cluster: bool,
        epoch: &AtomicU64,
    ) -> Result<u64> {
        let recovery_epoch = epoch.load(Ordering::Acquire);
        if self.tier3_render_epoch.load(Ordering::Acquire) == recovery_epoch {
            return Ok(recovery_epoch);
        }
        let mut slot = self.tier3_render_scratch.lock();
        // Another queue may already be using this VM's scratch after recovery.
        // Never scrub it on behalf of a generation sampled before the lock.
        let recovery_epoch = epoch.load(Ordering::Acquire);
        if self.tier3_render_epoch.load(Ordering::Acquire) == recovery_epoch {
            return Ok(recovery_epoch);
        }
        if let Some(ref sc) = *slot {
            sc.mem.zero(0, sc.mem.size())?;
            if let Some(ref ext) = sc.ext_mem {
                ext.zero(0, ext.size())?;
            }
            if let Some(ref p) = sc.large_tpc {
                p.zero(0, p.size())?;
            }
            if let Some(ref p) = sc.large_tilemap {
                p.zero(0, p.size())?;
            }
            self.tier3_render_epoch
                .store(recovery_epoch, Ordering::Release);
            return Ok(recovery_epoch);
        }
        use crate::v27_2_rt as t3;
        let base_slots = t3::RENDER_PASS_SLOTS_BASE;
        let base_bytes = t3::tier3_render_scratch_slots_bytes(multi_cluster, base_slots);
        let mem = self.grown_pages(base_bytes)?;
        self.map_tier3_render_scratch_slots(&mem, 0, base_slots, multi_cluster)?;
        *slot = Some(VmTier3RenderScratch {
            mem,
            ext_mem: None,
            mapped_slots: base_slots,
            multi_cluster,
            large_tpc: None,
            large_tilemap: None,
        });
        self.tier3_render_mapped_slots
            .store(base_slots as u8, Ordering::Release);
        self.tier3_render_epoch
            .store(recovery_epoch, Ordering::Release);
        Ok(recovery_epoch)
    }

    /// Lazily allocate and map the upper render scratch slots
    /// (`RENDER_PASS_SLOTS_BASE..RENDER_PASS_SLOTS`) for an already-live VM when a
    /// concurrent burst exceeds the initial 4 slots.
    pub(crate) fn expand_tier3_render_scratch(&self) -> Result {
        use crate::v27_2_rt as t3;
        let mut slot = self.tier3_render_scratch.lock();
        let Some(ref mut sc) = *slot else {
            return Err(EINVAL);
        };
        if sc.ext_mem.is_some() {
            return Ok(());
        }
        let ext_slots = t3::RENDER_PASS_SLOTS - t3::RENDER_PASS_SLOTS_BASE;
        let ext_bytes = t3::tier3_render_scratch_slots_bytes(sc.multi_cluster, ext_slots);
        let ext = self.grown_pages(ext_bytes)?;
        self.map_tier3_render_scratch_slots(
            &ext,
            t3::RENDER_PASS_SLOTS_BASE,
            ext_slots,
            sc.multi_cluster,
        )?;
        sc.ext_mem = Some(ext);
        sc.mapped_slots = t3::RENDER_PASS_SLOTS;
        self.tier3_render_mapped_slots
            .store(t3::RENDER_PASS_SLOTS as u8, Ordering::Release);
        Ok(())
    }

    /// Lazily allocate or grow on-demand oversized Tier 3 render scratch buffers
    /// (`TIER3_RENDER_LARGE_TPC_VA` / `TIER3_RENDER_LARGE_TILEMAP_VA`) when a render exceeds
    /// the per-slot 1 MiB TPC or 4 MiB tilemap size. Callers must ensure no Tier 3 render is
    /// in flight on this VM before growing or remapping either range.
    pub(crate) fn ensure_tier3_large_render_scratch(
        &self,
        need_tpc: usize,
        need_tilemap: usize,
    ) -> Result {
        use crate::v27_2_rt as t3;
        let want_tpc = need_tpc.checked_next_multiple_of(PAGE_SIZE).ok_or(ENOMEM)?;
        let want_tilemap = need_tilemap
            .checked_next_multiple_of(PAGE_SIZE)
            .ok_or(ENOMEM)?;
        if want_tpc > t3::RENDER_LARGE_TPC_MAX_BYTES
            || want_tilemap > t3::RENDER_LARGE_TILEMAP_MAX_BYTES
        {
            return Err(ENOMEM);
        }
        let mut slot = self.tier3_render_scratch.lock();
        let sc = (*slot).as_mut().ok_or(ENODEV)?;
        let grow_tpc = want_tpc > 0
            && sc
                .large_tpc
                .as_ref()
                .is_none_or(|p| p.size() < want_tpc);
        let grow_tilemap = want_tilemap > 0
            && sc
                .large_tilemap
                .as_ref()
                .is_none_or(|p| p.size() < want_tilemap);
        if !grow_tpc && !grow_tilemap {
            return Ok(());
        }
        let new_tpc = if grow_tpc {
            Some(self.grown_pages(want_tpc)?)
        } else {
            None
        };
        let new_tilemap = if grow_tilemap {
            Some(self.grown_pages(want_tilemap)?)
        } else {
            None
        };

        let mut batch: KVec<(u64, &[u64], u64)> = KVec::with_capacity(2, GFP_KERNEL)?;
        let mut unmap = [(0u64, 0u64); 2];
        let mut un = 0usize;
        let old_tpc = if grow_tpc { sc.large_tpc.take() } else { None };
        if let Some(ref old) = old_tpc {
            unmap[un] = (t3::TIER3_RENDER_LARGE_TPC_VA, old.size() as u64);
            un += 1;
        }
        let old_tilemap = if grow_tilemap {
            sc.large_tilemap.take()
        } else {
            None
        };
        if let Some(ref old) = old_tilemap {
            unmap[un] = (t3::TIER3_RENDER_LARGE_TILEMAP_VA, old.size() as u64);
            un += 1;
        }
        if un > 0 {
            self.unmap_internal_ranges(&unmap[..un]);
        }
        drop(old_tpc);
        drop(old_tilemap);

        let mut new_ranges = [(0u64, 0u64); 2];
        let mut nr = 0usize;
        if let Some(ref p) = new_tpc {
            batch.push(
                (t3::TIER3_RENDER_LARGE_TPC_VA, p.pages(), PTE_GPU_FW_USER_RW),
                GFP_KERNEL,
            )?;
            new_ranges[nr] = (t3::TIER3_RENDER_LARGE_TPC_VA, p.size() as u64);
            nr += 1;
        }
        if let Some(ref p) = new_tilemap {
            batch.push(
                (
                    t3::TIER3_RENDER_LARGE_TILEMAP_VA,
                    p.pages(),
                    PTE_GPU_SHARED_RW,
                ),
                GFP_KERNEL,
            )?;
            new_ranges[nr] = (t3::TIER3_RENDER_LARGE_TILEMAP_VA, p.size() as u64);
            nr += 1;
        }
        if let Err(e) = self.map_internal_batch(&batch) {
            self.unmap_internal_ranges(&new_ranges[..nr]);
            return Err(e);
        }
        drop(batch);
        if let Some(p) = new_tpc {
            self.record_cached_internal_ranges(&[(
                t3::TIER3_RENDER_LARGE_TPC_VA,
                p.size() as u64,
            )]);
            sc.large_tpc = Some(p);
        }
        if let Some(p) = new_tilemap {
            sc.large_tilemap = Some(p);
        }
        Ok(())
    }

    /// Zero all mapped pipelined `tpc_buf` slots for this VM before answering a Tier 3
    /// recovery round that reports a stopped tiler.
    pub(crate) fn zero_tier3_render_tpc(&self) -> Result {
        use crate::v27_2_rt as t3;
        let slot = self.tier3_render_scratch.lock();
        let Some(ref sc) = *slot else {
            return Ok(());
        };
        let slot_bytes = t3::tier3_render_scratch_slot_bytes(sc.multi_cluster);
        for s in 0..t3::RENDER_PASS_SLOTS_BASE {
            sc.mem
                .zero(s * slot_bytes + t3::RENDER_SCRATCH_TPC_OFF, t3::RENDER_TPC_BYTES)?;
        }
        if let Some(ref ext) = sc.ext_mem {
            for i in 0..(t3::RENDER_PASS_SLOTS - t3::RENDER_PASS_SLOTS_BASE) {
                ext.zero(
                    i * slot_bytes + t3::RENDER_SCRATCH_TPC_OFF,
                    t3::RENDER_TPC_BYTES,
                )?;
            }
        }
        if let Some(ref p) = sc.large_tpc {
            p.zero(0, p.size())?;
        }
        Ok(())
    }

    /// Lazily allocate and map a private per-VM Tier 3 compute preemption buffer
    /// (covering all `COMP_QUEUES` hardware compute queues) outside the global submit
    /// lock, eliminating cross-VM compute serialization and preemption-buffer scrubbing.
    pub(crate) fn ensure_tier3_comp_preempt(&self, gva: u64, size: usize) -> Result {
        if self.tier3_comp_preempt_mapped.load(Ordering::Acquire) {
            return Ok(());
        }
        let mut slot = self.tier3_comp_preempt.lock();
        if self.tier3_comp_preempt_mapped.load(Ordering::Acquire) {
            return Ok(());
        }
        let mem = PinnedPages::new(self.raw_dev, size)?;
        self.map_internal_cached_pages(gva, mem.pages())?;
        self.record_cached_internal_ranges(&[(gva, mem.size() as u64)]);
        *slot = Some((gva, mem));
        self.tier3_comp_preempt_mapped.store(true, Ordering::Release);
        Ok(())
    }
}
