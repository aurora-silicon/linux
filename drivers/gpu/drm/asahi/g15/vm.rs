// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! User VMs on G15.
//!
//! A user VM is a shared-layer [`mmu::Vm`] created by the adopted UAT, with tracked status
//! ([`mmu::Vm::with_tracked_status`]: VM_STATUS, mirror, job guards, deferred close; no residency
//! reclaim). At creation:
//!
//! - install the client aliases of the firmware objects marked for every user VM
//!   ([`object::Objects::clients`]) as driver mappings at their fixed GVAs, and reserve
//!   [`super::hw::client::CLIENT_APERTURE`], the pass-slot range and the PB page list
//!   (`vm.install_driver_mappings`): user binds there fail (EINVAL). The aperture holds the
//!   whole PB range. Map the initial posting and reserve here, then catch up with growth
//!   before publication (`Firmware::map_pb`) and at refill for the running VM
//!   ([`VmState::map_heap`], [`VmState::map_chunk`]);
//! - leave it unbound until a runnable job needs a TTBAT slot. Each published job holds
//!   its binding through completion; failed published jobs retain theirs until their last
//!   reference drops (until reboot for jobs retained after a fail-stop).
//!
//! The registry keeps a VM's state while its client handle is open. Queues and jobs retain
//! closed VMs until their last reference drops.
//!
//! User page tables are cleaned to the point of coherency by the shared `pgtable.rs` (enabled by
//! the adopted UAT); user objects are prepared at creation (`gpu::Gpu::prepare_new_objects`).
//! User leaves use the shared GPU-shared protections (AttrIndex 2) for NC and WRITEBACK objects
//! alike.

use core::ops::Range;
use core::sync::atomic::{AtomicU64, Ordering};
use kernel::{
    drm::gem::BaseObject,
    new_mutex,
    prelude::*,
    sync::{aref::ARef, Arc, Mutex},
};

use super::{hw, object, Gpu};
use crate::{debug::*, g17::status::VmStatus, gem, mmu};

const DEBUG_CLASS: DebugFlags = DebugFlags::Mmu;

/// Descriptor bits the shared page-table code adds to every user leaf: valid page, non-global.
const USER_LEAF_BITS: u64 = 0x803;

/// A firmware object aliased at a fixed GVA in every user VM.
struct ClientAlias {
    /// The object (a GEM kernel object); its first `size` bytes are mapped.
    gem: ARef<gem::Object>,
    /// Page-aligned client GVA of the object's first page.
    gva: u64,
    /// Mapped size, whole pages.
    size: usize,
    /// The exact client leaf word ([`hw::pte::LEAF_NC`], [`hw::pte::LEAF_CACHED`] or
    /// [`hw::pte::LEAF_PB_LIST`]).
    leaf: u64,
}

impl ClientAlias {
    /// The client aliases of the firmware object allocator, validated: whole pages of the
    /// object, inside a range reserved for the kernel, and a leaf word that round-trips exactly
    /// through the shared page-table code.
    fn collect(objects: &object::Objects) -> Result<KVec<ClientAlias>> {
        let clients = objects.clients();
        let mut aliases = KVec::with_capacity(clients.len(), GFP_KERNEL)?;
        for object in clients {
            let Some((gva, leaf)) = object.client() else {
                continue;
            };
            let alias = ClientAlias {
                gem: object.gem(),
                gva,
                size: object.bytes(),
                leaf,
            };
            alias.check()?;
            aliases.push(alias, GFP_KERNEL)?;
        }
        Ok(aliases)
    }

    fn check(&self) -> Result {
        let end = self.gva.checked_add(self.size as u64).ok_or(EINVAL)?;
        let leaf = mmu::Prot::from_pte(self.leaf).leaf_bits() | USER_LEAF_BITS;
        if self.size == 0
            || (self.gva | self.size as u64) & mmu::UAT_PGMSK as u64 != 0
            || self.size > self.gem.size()
            || leaf != self.leaf
            || !reserved_ranges()
                .iter()
                .any(|range| range.start <= self.gva && end <= range.end)
        {
            pr_err!(
                "G15: refusing client alias {:#x}+{:#x} leaf {:#x}\n",
                self.gva,
                self.size,
                self.leaf
            );
            return Err(EINVAL);
        }
        Ok(())
    }
}

/// A PB heap chunk mapped in a VM at its fixed GVA ([`super::pools::chunk_gva`]).
struct HeapMapping {
    gem: ARef<gem::Object>,
    _mapping: mmu::KernelMapping,
}

/// The PB heap chunks mapped in a VM, in heap order (chunk `i` at `chunk_gva(i)`). After
/// registration, changes require the device lock (refill, publication, idle reclaim).
#[pin_data]
struct HeapMappings {
    #[pin]
    list: Mutex<KVec<HeapMapping>>,
}

/// G15 state of one user VM, shared by the registry, its queues and its jobs.
pub(crate) struct VmState {
    /// The `mmu::Vm` identifier (`Gpu::ids.vm`).
    pub(crate) id: u64,
    /// The sticky status (shared with `file.rs`).
    pub(crate) status: Arc<VmStatus>,
    /// The VM: span checks, stream reads and job guards.
    pub(crate) vm: mmu::Vm,
    /// The adopted UAT, used to bind published jobs without waiting for a slot.
    uat: Arc<mmu::Uat>,
    registry: Arc<Registry>,
    /// The PB heap chunks mapped in this VM.
    heap: Arc<HeapMappings>,
    /// Moving average (1/4 weight per sample) of this VM's prefixes from publication to
    /// retirement, ns; 0 before the first. The engine reads it to keep only short-prefix VMs
    /// ahead of others ([`super::engine`]'s affinity).
    pub(crate) prefix_ns: AtomicU64,
}

impl VmState {
    pub(crate) fn try_bind(&self) -> Result<mmu::VmBind> {
        self.uat.try_bind(&self.vm)
    }

    /// Drops the registry's references to closed VMs (the queues call this when destroyed).
    pub(crate) fn prune_registry(&self) {
        self.registry.prune();
    }

    /// Maps PB heap chunk `i`, the next one this VM lacks, at its GVA. The alias is held only
    /// once it is in the list.
    fn map_one(&self, heap: &mut KVec<HeapMapping>, i: usize, gem: ARef<gem::Object>) -> Result {
        if i != heap.len() {
            return Err(EINVAL);
        }
        if i == heap.capacity() {
            return Err(ENOSPC);
        }
        let mapping = self.vm.map_at(
            super::pools::chunk_gva(i),
            super::pools::CHUNK_BYTES,
            &gem,
            mmu::Prot::from_pte(hw::pte::LEAF_CACHED),
            false,
        )?;
        heap.push_within_capacity(HeapMapping {
            gem,
            _mapping: mapping,
        })
        .map_err(|_| ENOMEM)
    }

    /// Maps the backed chunks (`gems`, in heap order) this VM does not hold yet. A chunk whose
    /// object changed since (freed and backed again) is unmapped first, with everything above
    /// it, and so are chunks past the backing.
    pub(crate) fn map_heap(&self, gems: impl Iterator<Item = ARef<gem::Object>>) -> Result {
        let mut heap = self.heap.list.lock();
        let mut n = 0;
        for (i, gem) in gems.enumerate() {
            n = i + 1;
            if let Some(have) = heap.get(i) {
                if core::ptr::eq(&*have.gem, &*gem) {
                    continue;
                }
                heap.truncate(i);
            }
            self.map_one(&mut heap, i, gem)?;
        }
        heap.truncate(n);
        Ok(())
    }

    /// Maps the newly backed chunk `i` into this VM (the VM of a flight, at a refill).
    pub(crate) fn map_chunk(&self, i: usize, gem: ARef<gem::Object>) -> Result {
        let mut heap = self.heap.list.lock();
        if i < heap.len() {
            // Already mapped (a flight of the same VM came first).
            return Ok(());
        }
        self.map_one(&mut heap, i, gem)
    }

    /// Unmaps the heap chunks from index `keep` on.
    pub(crate) fn unmap_heap_above(&self, keep: usize) {
        self.heap.list.lock().truncate(keep);
    }
}

/// The VMs whose client handle is open.
#[pin_data]
pub(crate) struct Registry {
    /// The graph's immutable mappings, collected before the device lock is shared.
    aliases: KVec<ClientAlias>,
    initial_heap: KVec<ARef<gem::Object>>,
    #[pin]
    vms: Mutex<KVec<Arc<VmState>>>,
}

impl Registry {
    pub(crate) fn new(objects: &object::Objects, pools: &super::pools::Pools) -> Result<Arc<Self>> {
        let aliases = ClientAlias::collect(objects)?;
        let initial_heap = pools.initial_chunks()?;
        Arc::pin_init(
            pin_init!(Self {
                aliases,
                initial_heap,
                vms <- new_mutex!(KVec::new(), "g15::Registry::vms"),
            }),
            GFP_KERNEL,
        )
    }

    /// Drops the registry's references to VMs whose client handle is closed. Called on VM close
    /// ([`closed`]), on queue destruction and before a new VM is created: a closed VM's page
    /// tables and bound objects go as soon as its last queue or job is gone.
    fn prune(&self) {
        // Fail-stop needs this lock. Remove one reference at a time without
        // allocating, and let any VM teardown take reservation locks outside it.
        let mut index = 0;
        loop {
            let mut vms = self.vms.lock();
            while index < vms.len() && !vms[index].vm.is_closed() {
                index += 1;
            }
            if index >= vms.len() {
                return;
            }
            // Registry order is immaterial. Recheck this slot after the swap.
            let closed = vms.swap_remove(index);
            drop(vms);
            drop(closed);
        }
    }

    /// The driver mappings and reserved ranges of a new VM.
    fn driver_mappings(
        &self,
        vm: &mmu::Vm,
    ) -> Result<(KVec<mmu::KernelMapping>, KVec<Range<u64>>)> {
        let mut maps = KVec::with_capacity(self.aliases.len(), GFP_KERNEL)?;
        for alias in self.aliases.iter() {
            let prot = mmu::Prot::from_pte(alias.leaf);
            maps.push((alias.gva, alias.size, &*alias.gem, prot), GFP_KERNEL)?;
        }
        let mappings = vm.map_at_many(&maps)?;
        let ranges = reserved_ranges();
        let mut reserved = KVec::with_capacity(ranges.len(), GFP_KERNEL)?;
        for range in ranges {
            reserved.push(range, GFP_KERNEL)?;
        }
        Ok((mappings, reserved))
    }

    /// The state of a VM whose client handle is open.
    pub(crate) fn find(&self, vm: &mmu::Vm) -> Result<Arc<VmState>> {
        let id = vm.id();
        self.vms
            .lock()
            .iter()
            .find(|state| state.id == id)
            .cloned()
            .ok_or(ENOENT)
    }

    /// The VMs whose client handle is open (and the closed ones not pruned yet), for a walk
    /// that takes VM locks: not under the registry lock.
    pub(crate) fn open(&self) -> Result<KVec<Arc<VmState>>> {
        let vms = self.vms.lock();
        // Idle reclaim holds the device lock. A failed snapshot leaves each VM
        // to discard stale aliases at its next publication.
        let mut out = KVec::with_capacity(vms.len(), GFP_NOWAIT)?;
        for state in vms.iter() {
            out.push_within_capacity(state.clone())?;
        }
        Ok(out)
    }

    /// Latches `error` on every VM whose client handle is open. The fail-stop path calls it under
    /// the device lock.
    pub(crate) fn fail_all(&self, error: Error) {
        for state in self.vms.lock().iter() {
            state.status.record(error);
        }
    }
}

/// User VA ranges that belong to the kernel in every VM: the client aperture, the render pass
/// slots and the PB page list (the last two need 32-bit compact pointers). Every client alias
/// lies inside one of them ([`ClientAlias::check`]).
pub(crate) fn reserved_ranges() -> [Range<u64>; 3] {
    use hw::client::*;
    [
        CLIENT_APERTURE,
        PRE0_PAGE..PRE0_PAGE + hw::sizes::RENDER_SLOTS as u64 * PASS_STRIDE,
        PB_PAGE_LIST..PB_PAGE_LIST + PB_PAGE_LIST_SIZE,
    ]
}

/// Creates a user VM (`gpu::Gpu::new_vm`).
pub(crate) fn new_vm(gpu: &Gpu, kernel_range: Range<u64>) -> Result<mmu::Vm> {
    if gpu.shared.crashed.load(Ordering::Acquire) {
        return Err(EIO);
    }
    let registry = gpu.shared.state.lock().as_ref().ok_or(ENODEV)?.vms.clone();
    registry.prune();
    let id = gpu.ids.vm.next();
    let vm = gpu.uat.new_vm(id, kernel_range)?.with_tracked_status()?;
    let status = vm.status().ok_or(EINVAL)?.clone();
    let (mappings, reserved) = registry.driver_mappings(&vm)?;
    let list = KVec::with_capacity(super::pools::MAX_CHUNKS as usize, GFP_KERNEL)?;
    let heap = Arc::pin_init(
        pin_init!(HeapMappings {
            list <- new_mutex!(list, "g15::HeapMappings::list"),
        }),
        GFP_KERNEL,
    )?;
    let state = Arc::new(
        VmState {
            id,
            status,
            vm: vm.clone(),
            uat: gpu.uat.clone(),
            registry: registry.clone(),
            heap,
            prefix_ns: AtomicU64::new(0),
        },
        GFP_KERNEL,
    )?;
    // Without growth the first publication now only checks object identities.
    // Both the mapping work and any rollback run before the VM can accept jobs.
    state.map_heap(registry.initial_heap.iter().cloned())?;
    vm.install_driver_mappings(mappings, reserved)?;
    // Fail-stop takes this lock. Keep a reference across the insertion so that a
    // failed push cannot tear down the VM while the registry is locked.
    registry.vms.lock().push(state.clone(), GFP_NOWAIT)?;
    mod_pr_debug!("G15: VM {} created\n", id);
    Ok(vm)
}

/// A client's VM handle is gone (`gpu::Gpu::vm_closed`): drop the registry's references to
/// closed VMs now, outside the device lock, instead of at the next VM creation.
pub(crate) fn closed(gpu: &Gpu) {
    let registry = gpu
        .shared
        .state
        .lock()
        .as_ref()
        .map(|firmware| firmware.vms.clone());
    if let Some(registry) = registry {
        registry.prune();
    }
}

/// The state of a VM for a new queue.
pub(crate) fn lookup(gpu: &Gpu, vm: &mmu::Vm) -> Result<Arc<VmState>> {
    let registry = gpu.shared.state.lock().as_ref().ok_or(ENODEV)?.vms.clone();
    registry.find(vm)
}
