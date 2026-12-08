// SPDX-License-Identifier: GPL-2.0-only

//! Per-client DRM file state and all 12 pure v2.0 Aurora UAPI ioctl handlers.
//!
//! Locking contract:
//!   - `GET_INFO` and `GET_TIME`: 100% LOCKLESS.
//!   - `VM_BIND`: brief per-file lookup lock -> drop -> per-VM `Mutex`.
//!   - `KICK`: brief per-file lookup lock -> drop -> per-queue `Mutex`.
//!   - ZERO global device mutex on any ioctl hot path.

#![allow(dead_code)]

use core::sync::atomic::Ordering;
use kernel::bindings;
use kernel::dma_fence::{Fence, FenceChain, RawDmaFence};
use kernel::drm;
use kernel::drm::gem::BaseObject;
use kernel::drm::syncobj::SyncObj;
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::sync::{new_mutex, Arc, Mutex};
use kernel::uapi;
use kernel::uaccess::UserSlice;

use crate::chip::MAX_QUEUES_PER_FILE;
use crate::driver::{AuroraDrmDevice, AuroraDrmDriver, AuroraRegData};
use crate::gem::{self, AuroraBo};
use crate::queue::Queue;
use crate::vm::Vm;

const MAX_VMS_PER_FILE: usize = 16;
const MAX_VM_BIND_OPS: usize = 1024;
const MAX_KICK_SYNCS: usize = 4096;

#[pin_data]
pub(crate) struct AuroraFile {
    #[pin]
    vms: Mutex<KVec<Arc<Vm>>>,
    #[pin]
    queues: Mutex<KVec<Arc<Queue>>>,
}

impl drm::file::DriverFile for AuroraFile {
    type Driver = AuroraDrmDriver;

    fn open(_device: &AuroraDrmDevice<drm::Registered>) -> Result<Pin<KBox<Self>>> {
        KBox::pin_init(
            pin_init!(Self {
                vms <- new_mutex!(KVec::new()),
                queues <- new_mutex!(KVec::new()),
            }),
            GFP_KERNEL,
        )
    }

    fn as_raw(&self) -> *mut bindings::drm_file {
        core::ptr::null_mut()
    }
}

impl AuroraFile {
    fn find_vm(&self, vm_id: u32) -> Result<Arc<Vm>> {
        let g = self.vms.lock();
        g.iter()
            .find(|v| v.id == vm_id)
            .cloned()
            .ok_or(ENOENT)
    }

    fn find_queue(&self, queue_id: u32) -> Result<Arc<Queue>> {
        let g = self.queues.lock();
        g.iter()
            .find(|q| q.id == queue_id)
            .cloned()
            .ok_or(ENOENT)
    }

    /* 1. DRM_IOCTL_AURORA_GET_INFO (LOCKLESS) */
    pub(crate) fn get_info(
        _dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_device_info,
        _file: &drm::File<Self>,
    ) -> Result<u32> {
        let req_size = args.size;
        let expected = core::mem::size_of::<uapi::drm_aurora_device_info>() as u32;
        if req_size != 0 && req_size < expected {
            return Err(EINVAL);
        }
        reg.topo.fill_device_info(reg.spec, reg.fw.fw_version(), args);
        Ok(0)
    }

    /* 2. DRM_IOCTL_AURORA_GET_TIME (LOCKLESS) */
    pub(crate) fn get_time(
        _dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_get_time,
        _file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 {
            return Err(EINVAL);
        }
        let (ticks, ns) = reg.topo.read_time();
        args.gpu_timestamp = ticks;
        args.tv_nsec = ns;
        Ok(0)
    }

    /* 3. DRM_IOCTL_AURORA_VM_CREATE */
    pub(crate) fn vm_create(
        dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_vm_create,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 {
            return Err(EINVAL);
        }
        {
            if file.inner().vms.lock().len() >= MAX_VMS_PER_FILE {
                return Err(ENOSPC);
            }
        }
        let vm_id = reg.next_vm_id.fetch_add(1, Ordering::Relaxed);
        let raw_file = (file as *const drm::File<Self>) as *mut bindings::drm_file;
        let vm = Vm::new(
            dev,
            reg.raw_dev,
            raw_file,
            reg.spec,
            reg.uat.clone(),
            vm_id,
            args.kernel_start,
            args.kernel_end,
            reg.fw.reset_generation(),
        )?;
        let status_off = vm.status_mmap_offset;
        let kstart = vm.kernel_start;
        let kend = vm.kernel_end;

        let inner = file.inner();
        let mut g = inner.vms.lock();
        if g.len() >= MAX_VMS_PER_FILE {
            return Err(ENOSPC);
        }
        g.push(vm, GFP_KERNEL)?;

        args.vm_id = vm_id;
        args.kernel_start = kstart;
        args.kernel_end = kend;
        args.status_mmap_offset = status_off;
        Ok(0)
    }

    /* 4. DRM_IOCTL_AURORA_VM_DESTROY */
    pub(crate) fn vm_destroy(
        _dev: &AuroraDrmDevice<drm::Registered>,
        _reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_vm_destroy,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 {
            return Err(EINVAL);
        }
        let inner = file.inner();
        let mut g = inner.vms.lock();
        let pos = g.iter().position(|v| v.id == args.vm_id).ok_or(ENOENT)?;
        let _removed = g.swap_remove(pos);
        Ok(0)
    }

    /* 5. DRM_IOCTL_AURORA_VM_BIND (single per-VM lock + single coalesced TLBI + optional syncs) */
    pub(crate) fn vm_bind(
        dev: &AuroraDrmDevice<drm::Registered>,
        _reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_vm_bind,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 || args.num_ops == 0 || (args.num_ops as usize) > MAX_VM_BIND_OPS {
            return Err(EINVAL);
        }
        let total_syncs = (args.in_sync_count as usize)
            .checked_add(args.out_sync_count as usize)
            .ok_or(EINVAL)?;
        if total_syncs > MAX_KICK_SYNCS || (total_syncs > 0 && args.syncs_ptr == 0) {
            return Err(EINVAL);
        }
        let expected_stride = core::mem::size_of::<uapi::drm_aurora_vm_bind_op>() as u32;
        let stride = if args.op_stride == 0 {
            expected_stride
        } else if args.op_stride != expected_stride {
            return Err(EINVAL);
        } else {
            args.op_stride
        };

        let vm = file.inner().find_vm(args.vm_id)?;

        /* Validate and look up optional wait/signal syncobjs upfront before mutating page tables */
        let in_count = args.in_sync_count as usize;
        let out_count = args.out_sync_count as usize;
        let mut wait_fences: KVec<Fence> = KVec::with_capacity(in_count, GFP_KERNEL)?;
        let mut out_objs: KVec<(SyncObj, u32, u64, Option<FenceChain>)> =
            KVec::with_capacity(out_count, GFP_KERNEL)?;
        let mut anchor_idx: Option<usize> = None;

        if total_syncs > 0 {
            let sync_sz = core::mem::size_of::<uapi::drm_aurora_sync>();
            let mut sreader = UserSlice::new(
                kernel::uaccess::UserPtr::from_addr(args.syncs_ptr as usize),
                total_syncs * sync_sz,
            )
            .reader();
            for idx in 0..total_syncs {
                let mut raw = [0u8; core::mem::size_of::<uapi::drm_aurora_sync>()];
                sreader.read_slice(&mut raw)?;
                // SAFETY: `drm_aurora_sync` is a UAPI POD struct.
                let s: uapi::drm_aurora_sync =
                    unsafe { core::ptr::read_unaligned(raw.as_ptr().cast()) };
                let obj = SyncObj::lookup_handle(file, s.handle)?;
                if idx < in_count {
                    match s.sync_type {
                        uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_SYNCOBJ => {
                            if s.timeline_value != 0 {
                                return Err(EINVAL);
                            }
                            if let Some(f) = obj.fence_get() {
                                wait_fences.push(f, GFP_KERNEL)?;
                            }
                        }
                        uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ => {
                            if s.timeline_value != 0 {
                                if let Some(f) = obj.fence_get() {
                                    if let Some(found) = f.chain_find_seqno(s.timeline_value)? {
                                        wait_fences.push(found, GFP_KERNEL)?;
                                    }
                                }
                            }
                        }
                        _ => return Err(EINVAL),
                    }
                } else {
                    let oi = idx - in_count;
                    match s.sync_type {
                        uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_SYNCOBJ => {
                            if s.timeline_value != 0 {
                                return Err(EINVAL);
                            }
                            out_objs.push((obj, s.sync_type, 0, None), GFP_KERNEL)?;
                        }
                        uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ => {
                            if s.timeline_value == 0 {
                                return Err(EINVAL);
                            }
                            let chain = FenceChain::new()?;
                            out_objs.push((obj, s.sync_type, s.timeline_value, Some(chain)), GFP_KERNEL)?;
                        }
                        uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_CUMULATIVE => {
                            if s.timeline_value == 0 || anchor_idx.is_some() {
                                return Err(EINVAL);
                            }
                            let chain = FenceChain::new()?;
                            anchor_idx = Some(oi);
                            out_objs.push((obj, s.sync_type, s.timeline_value, Some(chain)), GFP_KERNEL)?;
                        }
                        _ => return Err(EINVAL),
                    }
                }
            }
            if let Some(aidx) = anchor_idx {
                let anchor_raw = out_objs[aidx].0.as_raw();
                for (i, (obj, _, _, _)) in out_objs.iter().enumerate() {
                    if i != aidx && obj.as_raw() == anchor_raw {
                        return Err(EINVAL);
                    }
                }
            }
        }

        let mut reader = UserSlice::new(
            kernel::uaccess::UserPtr::from_addr(args.ops_ptr as usize),
            (args.num_ops as usize) * (stride as usize),
        )
        .reader();

        let mut ops: KVec<(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)> =
            KVec::with_capacity(args.num_ops as usize, GFP_KERNEL)?;

        for _ in 0..args.num_ops {
            let mut raw = [0u8; core::mem::size_of::<uapi::drm_aurora_vm_bind_op>()];
            reader.read_slice(&mut raw)?;
            // SAFETY: `drm_aurora_vm_bind_op` is a UAPI POD struct; all bit patterns are valid.
            let op: uapi::drm_aurora_vm_bind_op =
                unsafe { core::ptr::read_unaligned(raw.as_ptr().cast()) };
            if op.pad != 0 {
                return Err(EINVAL);
            }
            let bo_opt = match op.op {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP
                | uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE => {
                    let bo = AuroraBo::lookup_handle(file, op.handle)?;
                    if bo.owner_vm_id != 0 && bo.owner_vm_id != vm.id {
                        return Err(EACCES);
                    }
                    if (bo.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_USERPTR_RO) != 0
                        && (op.prot & uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE) != 0
                    {
                        return Err(EACCES);
                    }
                    Some(bo)
                }
                _ => None,
            };
            ops.push((op, bo_opt), GFP_KERNEL)?;
        }

        /* Wait on input syncobjs before mutating page tables */
        if !wait_fences.is_empty() {
            let wait_ms = crate::module_parameters::hang_timeout_ms
                .value()
                .clamp(500, 60_000);
            for f in wait_fences.iter() {
                if crate::shim::fence_is_signaled(f.raw()) {
                    continue;
                }
                // SAFETY: `f.raw()` is a live referenced `struct dma_fence`.
                let ret = unsafe {
                    bindings::dma_fence_wait_timeout(
                        f.raw(),
                        true,
                        bindings::__msecs_to_jiffies(wait_ms) as isize,
                    )
                };
                if ret < 0 {
                    return Err(Error::from_errno(ret as i32));
                }
                if ret == 0 {
                    return Err(ETIMEDOUT);
                }
            }
        }

        let bound_dev: &kernel::device::Device<kernel::device::Bound> = dev.as_ref().as_ref();
        vm.bind_batch(bound_dev, &ops)?;

        /* Signal output syncobjs once page-table updates and TLBI are complete */
        if !out_objs.is_empty() {
            let final_fence = vm.new_signaled_fence()?;
            let exported_fence = if let Some(aidx) = anchor_idx {
                let (ref obj, _, point, ref mut chain_opt) = out_objs[aidx];
                if let Some(chain) = chain_opt.take() {
                    obj.add_point(chain, &final_fence, point);
                }
                obj.fence_get().unwrap_or_else(|| final_fence.clone())
            } else {
                final_fence.clone()
            };
            for (i, (obj, stype, point, chain_opt)) in out_objs.into_iter().enumerate() {
                if Some(i) == anchor_idx {
                    continue;
                }
                if stype == uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ {
                    if let Some(chain) = chain_opt {
                        obj.add_point(chain, &final_fence, point);
                    }
                } else {
                    obj.replace_fence(Some(&exported_fence));
                }
            }
        }
        Ok(0)
    }

    /* 6. DRM_IOCTL_AURORA_GEM_CREATE (+ optional atomic BIND_ON_CREATE) */
    pub(crate) fn gem_create(
        dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_gem_create,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        let valid_flags = uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_WRITEBACK
            | uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE
            | uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_BIND_ON_CREATE;
        if (args.flags & !valid_flags) != 0 || args.size == 0 {
            return Err(EINVAL);
        }

        let bind_on_create =
            (args.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_BIND_ON_CREATE) != 0;
        let vm_private =
            (args.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE) != 0;
        let owner_vm_id = if vm_private { args.vm_id } else { 0 };

        let vm_opt = if bind_on_create || vm_private {
            if args.vm_id == 0 {
                return Err(EINVAL);
            }
            Some(file.inner().find_vm(args.vm_id)?)
        } else {
            None
        };

        let bo = gem::create_user_bo(
            dev,
            args.size as usize,
            args.flags,
            owner_vm_id,
            &reg.mem_bytes,
            reg.topo.memory_limit,
        )?;
        let aligned_size = bo.size() as u64;
        let has_ro_shadow = bind_on_create && args.bind_ro_shadow_va != 0;
        if has_ro_shadow {
            let pri_end = args.bind_va.checked_add(aligned_size).ok_or(EINVAL)?;
            let ro_end = args.bind_ro_shadow_va.checked_add(aligned_size).ok_or(EINVAL)?;
            if args.bind_va < ro_end && args.bind_ro_shadow_va < pri_end {
                return Err(EINVAL);
            }
        }

        if bind_on_create {
            if let Some(ref vm) = vm_opt {
                let bound_dev: &kernel::device::Device<kernel::device::Bound> =
                    dev.as_ref().as_ref();
                vm.bind_bo(bound_dev, &bo, args.bind_va, 0, aligned_size, args.bind_prot, false)?;
                if has_ro_shadow {
                    let ro_prot =
                        args.bind_prot & !uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
                    if let Err(e) = vm.bind_bo(
                        bound_dev,
                        &bo,
                        args.bind_ro_shadow_va,
                        0,
                        aligned_size,
                        ro_prot,
                        false,
                    ) {
                        let unmap = uapi::drm_aurora_vm_bind_op {
                            op: uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
                            va: args.bind_va,
                            size: aligned_size,
                            ..Default::default()
                        };
                        let _ = vm.bind_batch(bound_dev, &[(unmap, None)]);
                        return Err(e);
                    }
                }
            }
        }

        let handle = match bo.create_handle(file) {
            Ok(h) => h,
            Err(e) => {
                if bind_on_create {
                    if let Some(ref vm) = vm_opt {
                        let bound_dev: &kernel::device::Device<kernel::device::Bound> =
                            dev.as_ref().as_ref();
                        let unmap_pri = uapi::drm_aurora_vm_bind_op {
                            op: uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
                            va: args.bind_va,
                            size: aligned_size,
                            ..Default::default()
                        };
                        if has_ro_shadow {
                            let unmap_ro = uapi::drm_aurora_vm_bind_op {
                                op: uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
                                va: args.bind_ro_shadow_va,
                                size: aligned_size,
                                ..Default::default()
                            };
                            let _ = vm.bind_batch(bound_dev, &[(unmap_pri, None), (unmap_ro, None)]);
                        } else {
                            let _ = vm.bind_batch(bound_dev, &[(unmap_pri, None)]);
                        }
                    }
                }
                return Err(e);
            }
        };
        args.handle = handle;
        args.size = aligned_size;
        Ok(0)
    }

    /* 7. DRM_IOCTL_AURORA_GEM_USERPTR */
    pub(crate) fn gem_userptr(
        dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_gem_userptr,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        let valid_flags = uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE
            | uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_USERPTR_RO
            | uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_BIND_ON_CREATE;
        if (args.flags & !valid_flags) != 0 || args.size == 0 {
            return Err(EINVAL);
        }
        let bind_on_create =
            (args.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_BIND_ON_CREATE) != 0;
        let vm_private =
            (args.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE) != 0;
        let readonly =
            (args.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_USERPTR_RO) != 0;
        if bind_on_create
            && readonly
            && (args.bind_prot & uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE) != 0
        {
            return Err(EACCES);
        }

        let owner_vm_id = if vm_private { args.vm_id } else { 0 };
        let vm_opt = if vm_private || bind_on_create {
            if args.vm_id == 0 {
                return Err(EINVAL);
            }
            Some(file.inner().find_vm(args.vm_id)?)
        } else {
            None
        };

        let bo = gem::create_userptr_bo(
            dev,
            reg.raw_dev,
            args.userptr,
            args.size,
            args.flags,
            owner_vm_id,
            &reg.mem_bytes,
            reg.topo.memory_limit,
        )?;
        if bind_on_create {
            if let Some(ref vm) = vm_opt {
                let bound_dev: &kernel::device::Device<kernel::device::Bound> =
                    dev.as_ref().as_ref();
                vm.bind_bo(bound_dev, &bo, args.bind_va, 0, args.size, args.bind_prot, false)?;
            }
        }
        args.handle = match bo.create_handle(file) {
            Ok(h) => h,
            Err(e) => {
                if bind_on_create {
                    if let Some(ref vm) = vm_opt {
                        let unmap = uapi::drm_aurora_vm_bind_op {
                            op: uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
                            va: args.bind_va,
                            size: args.size,
                            ..Default::default()
                        };
                        let bound_dev: &kernel::device::Device<kernel::device::Bound> =
                            dev.as_ref().as_ref();
                        let _ = vm.bind_batch(bound_dev, &[(unmap, None)]);
                    }
                }
                return Err(e);
            }
        };
        Ok(0)
    }

    /* 8. DRM_IOCTL_AURORA_GEM_MMAP_OFFSET */
    pub(crate) fn gem_mmap_offset(
        _dev: &AuroraDrmDevice<drm::Registered>,
        _reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_gem_mmap_offset,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 {
            return Err(EINVAL);
        }
        let bo = AuroraBo::lookup_handle(file, args.handle)?;
        if bo.userptr.is_some() {
            return Err(EINVAL);
        }
        args.offset = bo.create_mmap_offset()?;
        Ok(0)
    }

    /* 9. DRM_IOCTL_AURORA_GEM_CONTROL */
    pub(crate) fn gem_control(
        _dev: &AuroraDrmDevice<drm::Registered>,
        _reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_gem_control,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.pad != 0 {
            return Err(EINVAL);
        }
        let bo = AuroraBo::lookup_handle(file, args.handle)?;
        match args.op {
            uapi::drm_aurora_gem_control_op_DRM_AURORA_GEM_CTRL_MADVISE_WILLNEED => {
                if bo.userptr.is_some() {
                    return Err(EINVAL);
                }
                let retained = bo.madvise(0);
                bo.purged.store(!retained, Ordering::Relaxed);
                args.retained = u32::from(retained);
            }
            uapi::drm_aurora_gem_control_op_DRM_AURORA_GEM_CTRL_MADVISE_DONTNEED => {
                if bo.userptr.is_some() {
                    return Err(EINVAL);
                }
                let retained = bo.madvise(1);
                args.retained = u32::from(retained);
            }
            uapi::drm_aurora_gem_control_op_DRM_AURORA_GEM_CTRL_RESIDENCY_NORMAL
            | uapi::drm_aurora_gem_control_op_DRM_AURORA_GEM_CTRL_RESIDENCY_KEEP => {
                bo.residency.store(args.op, Ordering::Relaxed);
                args.retained = 1;
            }
            _ => return Err(EINVAL),
        }
        Ok(0)
    }

    /* 10. DRM_IOCTL_AURORA_QUEUE_CREATE */
    pub(crate) fn queue_create(
        dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_queue_create,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 {
            return Err(EINVAL);
        }
        {
            if file.inner().queues.lock().len() >= MAX_QUEUES_PER_FILE as usize {
                return Err(ENOSPC);
            }
        }
        let vm = file.inner().find_vm(args.vm_id)?;
        let queue_id = reg.next_queue_id.fetch_add(1, Ordering::Relaxed);
        let raw_file = (file as *const drm::File<Self>) as *mut bindings::drm_file;
        let q = Queue::new(
            dev,
            raw_file,
            reg.spec,
            reg.topo.num_clusters_total,
            reg.fw.clone(),
            vm,
            queue_id,
            args.priority,
            args.usc_exec_base,
            args.compute_timeout_ms,
            args.ring_bytes,
        )?;
        let ring_off = q.ring_mmap_offset;
        let prog_off = q.progress_mmap_offset;
        let ring_sz = q.ring_bytes;

        let inner = file.inner();
        let mut g = inner.queues.lock();
        if g.len() >= MAX_QUEUES_PER_FILE as usize {
            return Err(ENOSPC);
        }
        g.push(q, GFP_KERNEL)?;

        args.queue_id = queue_id;
        args.ring_bytes = ring_sz;
        args.ring_mmap_offset = ring_off;
        args.progress_mmap_offset = prog_off;
        Ok(0)
    }

    /* 11. DRM_IOCTL_AURORA_QUEUE_DESTROY */
    pub(crate) fn queue_destroy(
        _dev: &AuroraDrmDevice<drm::Registered>,
        _reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_queue_destroy,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 {
            return Err(EINVAL);
        }
        let removed = {
            let inner = file.inner();
            let mut g = inner.queues.lock();
            let pos = g.iter().position(|q| q.id == args.queue_id).ok_or(ENOENT)?;
            g.swap_remove(pos)
        };
        removed.destroy();
        Ok(0)
    }

    /* 12. DRM_IOCTL_AURORA_KICK (32-byte doorbell, zero global lock) */
    pub(crate) fn kick(
        dev: &AuroraDrmDevice<drm::Registered>,
        _reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_kick,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 {
            return Err(EINVAL);
        }
        let total = (args.in_sync_count as usize)
            .checked_add(args.out_sync_count as usize)
            .ok_or(EINVAL)?;
        if total > MAX_KICK_SYNCS {
            return Err(EINVAL);
        }

        let q = file.inner().find_queue(args.queue_id)?;
        let in_count = args.in_sync_count as usize;

        const STACK_SYNCS: usize = 8;
        if total == 0 {
            q.kick(dev, file, args.prod_bytes, &[], &[])?;
            return Ok(0);
        }
        if args.syncs_ptr == 0 {
            return Err(EINVAL);
        }
        let sz = core::mem::size_of::<uapi::drm_aurora_sync>();
        let mut reader = UserSlice::new(
            kernel::uaccess::UserPtr::from_addr(args.syncs_ptr as usize),
            total * sz,
        )
        .reader();

        if total <= STACK_SYNCS {
            // SAFETY: `drm_aurora_sync` is a plain-old-data UAPI struct.
            let mut stack_syncs: [uapi::drm_aurora_sync; STACK_SYNCS] =
                unsafe { core::mem::zeroed() };
            // SAFETY: `stack_syncs` is contiguous POD memory covering `total * sz` bytes.
            let raw_bytes = unsafe {
                core::slice::from_raw_parts_mut(
                    stack_syncs.as_mut_ptr().cast::<u8>(),
                    total * sz,
                )
            };
            reader.read_slice(raw_bytes)?;
            q.kick(
                dev,
                file,
                args.prod_bytes,
                &stack_syncs[..in_count],
                &stack_syncs[in_count..total],
            )?;
            return Ok(0);
        }

        let mut syncs: KVec<uapi::drm_aurora_sync> = KVec::with_capacity(total, GFP_KERNEL)?;
        for _ in 0..total {
            let mut raw = [0u8; core::mem::size_of::<uapi::drm_aurora_sync>()];
            reader.read_slice(&mut raw)?;
            // SAFETY: `drm_aurora_sync` is a UAPI POD struct.
            let s: uapi::drm_aurora_sync =
                unsafe { core::ptr::read_unaligned(raw.as_ptr().cast()) };
            syncs.push(s, GFP_KERNEL)?;
        }

        q.kick(dev, file, args.prod_bytes, &syncs[..in_count], &syncs[in_count..])?;
        Ok(0)
    }
}
