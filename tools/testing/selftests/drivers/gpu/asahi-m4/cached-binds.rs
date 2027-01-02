// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Mock GPU, page table and GPUVM for test-cached-binds.py, which fills in the driver's bodies.
#![allow(dead_code, unused_variables, unexpected_cfgs, unused_unsafe, clippy::all)]
use core::mem::ManuallyDrop;
use std::collections::{BTreeMap, BTreeSet};
use std::ops::{Deref, DerefMut, Range};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Condvar as StdCondvar, Mutex as StdMutex, MutexGuard as StdGuard};
use std::time::{Duration, Instant};

type Error = i32;
type Result<T = (), E = Error> = std::result::Result<T, E>;
const EINVAL: i32 = 22;
const EIO: i32 = 5;
const ENOENT: i32 = 2;
const ENOMEM: i32 = 12;
const EOVERFLOW: i32 = 75;
const GFP_KERNEL: () = ();
const PG: u64 = 0x4000;
const UAT_NUM_CTX: usize = 64;
const TTBR_VALID: u64 = 1;
const TTBR_ASID_SHIFT: usize = 48;
const GPUVA_BYTES: u64 = 0;
const GPUVA_CACHED: u32 = 1 << 4;
const ROOT: u64 = 0x8_0400_0000;

macro_rules! pr_err { ($($t:tt)*) => { panic!("the driver reported an error: {}", format!($($t)*)) }; }
macro_rules! dev_err { ($($t:tt)*) => { panic!("the driver reported an error") }; }
macro_rules! mod_dev_dbg { ($($t:tt)*) => { () }; }

// ---- Locks: a lock that is not free after five seconds is a deadlock.
struct Mutex<T>(StdMutex<T>);
struct MutexGuard<'a, T>(Option<StdGuard<'a, T>>);
impl<T> Deref for MutexGuard<'_, T> {
    type Target = T;
    fn deref(&self) -> &T {
        self.0.as_ref().unwrap()
    }
}
impl<T> DerefMut for MutexGuard<'_, T> {
    fn deref_mut(&mut self) -> &mut T {
        self.0.as_mut().unwrap()
    }
}
impl<T> Mutex<T> {
    fn lock(&self) -> MutexGuard<'_, T> {
        let start = Instant::now();
        loop {
            match self.0.try_lock() {
                Ok(guard) => return MutexGuard(Some(guard)),
                Err(std::sync::TryLockError::Poisoned(_)) => panic!("another thread failed"),
                Err(_) => assert!(start.elapsed() < Duration::from_secs(5), "deadlock"),
            }
            std::thread::yield_now();
        }
    }
}
struct CondVar(StdCondvar);
impl CondVar {
    fn new() -> Self {
        Self(StdCondvar::new())
    }
    fn wait<T>(&self, guard: &mut MutexGuard<'_, T>) {
        let g = guard.0.take().unwrap();
        let (g, wait) = self.0.wait_timeout(g, Duration::from_secs(5)).unwrap();
        guard.0 = Some(g);
        assert!(!wait.timed_out(), "deadlock");
    }
    fn notify_all(&self) {
        self.0.notify_all();
    }
}

#[derive(Clone)]
struct KVec<T>(Vec<T>);
impl<T> KVec<T> {
    fn new() -> Self {
        Self(Vec::new())
    }
    fn push(&mut self, value: T, _: ()) -> Result {
        self.0.push(value);
        Ok(())
    }
    fn reserve(&mut self, count: usize, _: ()) -> Result {
        self.0.reserve(count);
        Ok(())
    }
    fn push_within_capacity(&mut self, value: T) -> Result<(), T> {
        self.0.push(value);
        Ok(())
    }
}
type KVVec<T> = KVec<T>;
impl<T> Default for KVec<T> {
    fn default() -> Self {
        Self::new()
    }
}
impl<T> Deref for KVec<T> {
    type Target = Vec<T>;
    fn deref(&self) -> &Vec<T> {
        &self.0
    }
}
impl<T> DerefMut for KVec<T> {
    fn deref_mut(&mut self) -> &mut Vec<T> {
        &mut self.0
    }
}
impl<T> IntoIterator for KVec<T> {
    type Item = T;
    type IntoIter = std::vec::IntoIter<T>;
    fn into_iter(self) -> Self::IntoIter {
        self.0.into_iter()
    }
}
struct ScopeGuard<F: FnOnce()>(ManuallyDrop<F>);
impl<F: FnOnce()> ScopeGuard<F> {
    fn new(f: F) -> Self {
        Self(ManuallyDrop::new(f))
    }
}
impl<F: FnOnce()> Drop for ScopeGuard<F> {
    fn drop(&mut self) {
        unsafe { ManuallyDrop::take(&mut self.0)() }
    }
}
mod kernel {
    pub mod types {
        pub(crate) use crate::ScopeGuard;
    }
}
mod memacct {
    #[derive(Clone)]
    pub struct Usage;
    impl Usage {
        pub fn try_fork(&self, _: u64) -> crate::Result<Usage> {
            Ok(Usage)
        }
        pub fn transfer_copy(&self) -> Usage {
            Usage
        }
    }
}
mod device {
    pub struct Device<T>(T);
}
struct Bound;

// ---- The GPU.
#[derive(Clone, Copy, Debug, PartialEq)]
struct Prot {
    cached: bool,
}
const PROT_GPU_SHARED_RW: Prot = Prot { cached: false };
impl Prot {
    fn is_gpu_cached(&self) -> bool {
        self.cached
    }
    fn as_uncached(&self) -> Self {
        Prot { cached: false }
    }
}
impl Default for Prot {
    fn default() -> Self {
        PROT_GPU_SHARED_RW
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
struct Leaf {
    page: u64,
    prot: Prot,
}
#[derive(Default)]
struct Gpu {
    /// The leaves below [`ROOT`], the only root of these tests.
    table: BTreeMap<u64, Leaf>,
    tlb: BTreeMap<(u8, u64), Leaf>,
    /// The jobs that left lines of a page dirty.
    dirty: BTreeMap<u64, BTreeSet<u32>>,
    freed: BTreeSet<u64>,
    next_page: u64,
}
static GPU: StdMutex<Option<Gpu>> = StdMutex::new(None);
fn gpu<R>(f: impl FnOnce(&mut Gpu) -> R) -> R {
    let mut gpu = GPU.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
    f(gpu.get_or_insert_with(Gpu::default))
}
impl Gpu {
    fn write(&mut self, job: u32, asid: u8, va: u64) -> bool {
        let Some(leaf) = self.tlb.get(&(asid, va)).or(self.table.get(&va)).copied() else {
            return false;
        };
        self.tlb.insert((asid, va), leaf);
        assert!(!self.freed.contains(&leaf.page), "write to a freed page");
        if leaf.prot.cached {
            self.dirty.entry(leaf.page).or_default().insert(job);
        }
        true
    }
    /// The end of a job writes back what it left dirty.
    fn retire(&mut self, job: u32) {
        for (page, jobs) in self.dirty.iter_mut() {
            if jobs.remove(&job) {
                assert!(!self.freed.contains(page), "write-back to a freed page");
            }
        }
        self.dirty.retain(|_, jobs| !jobs.is_empty());
    }
    fn free(&mut self, page: u64) {
        assert!(!self.dirty.contains_key(&page), "page freed under dirty lines");
        assert!(!self.table.values().any(|leaf| leaf.page == page), "mapped page freed");
        assert!(!self.tlb.values().any(|leaf| leaf.page == page), "page freed under a translation");
        assert!(self.freed.insert(page), "page freed twice");
    }
}
mod mem {
    pub fn sync() {}
    pub fn tlbi_range(asid: u8, va: usize, size: usize) {
        let range = va as u64..va as u64 + size as u64;
        super::gpu(|gpu| gpu.tlb.retain(|&(a, va), _| a != asid || !range.contains(&va)));
    }
    pub fn tlbi_range_or_asid(asid: u8, va: usize, size: usize) {
        tlbi_range(asid, va, size)
    }
    pub fn tlbi_asid(asid: u8) {
        super::gpu(|gpu| gpu.tlb.retain(|&(a, _), _| a != asid));
    }
    pub fn may_be_global(_: usize) -> bool {
        false
    }
}

/// Runs once, in the middle of the next downgrade: what another CPU does during a commit.
static DURING_DOWNGRADE: StdMutex<Option<Box<dyn FnOnce() + Send>>> = StdMutex::new(None);

struct PageTable;
impl PageTable {
    fn ttb(&self) -> u64 {
        ROOT
    }
    fn reprot_pages(&mut self, range: Range<u64>, prot: Prot) -> Result {
        let during = DURING_DOWNGRADE.lock().unwrap().take();
        if let Some(during) = during {
            during();
        }
        gpu(|gpu| {
            for va in range.step_by(PG as usize) {
                gpu.table.get_mut(&va).expect("downgrade of an unmapped page").prot = prot;
            }
        });
        Ok(())
    }
    fn unmap_pages(&mut self, range: Range<u64>) -> Result {
        gpu(|gpu| {
            for va in range.step_by(PG as usize) {
                let leaf = gpu.table.remove(&va).expect("page unmapped twice");
                assert!(!leaf.prot.cached, "cached leaf unmapped without a downgrade");
                let stale = gpu.tlb.iter().any(|(&(_, v), leaf)| v == va && leaf.prot.cached);
                assert!(!stale, "downgrade not invalidated in every context");
            }
        });
        Ok(())
    }
    fn discard_partial_map(&mut self, _: Range<u64>) -> Result {
        unreachable!("nothing is evicted here")
    }
}

// ---- Objects.
mod gem {
    use super::*;
    pub struct Object {
        pub refs: AtomicUsize,
        pub pages: Vec<u64>,
    }
    impl Object {
        /// An object with its handle as the only reference.
        pub fn new(pages: usize) -> ARef<Object> {
            let pages = gpu(|gpu| {
                gpu.next_page += pages as u64;
                (gpu.next_page - pages as u64..gpu.next_page).collect()
            });
            ARef(Box::into_raw(Box::new(Object { refs: AtomicUsize::new(1), pages })))
        }
    }
}
struct ARef<T>(*mut T);
unsafe impl<T> Send for ARef<T> {}
unsafe impl<T> Sync for ARef<T> {}
impl Deref for ARef<gem::Object> {
    type Target = gem::Object;
    fn deref(&self) -> &gem::Object {
        unsafe { &*self.0 }
    }
}
impl From<&gem::Object> for ARef<gem::Object> {
    fn from(object: &gem::Object) -> Self {
        assert!(object.refs.fetch_add(1, Ordering::Relaxed) != 0, "reference to a freed object");
        ARef(core::ptr::from_ref(object).cast_mut())
    }
}
impl<T> Drop for ARef<T> {
    fn drop(&mut self) {
        // Objects are leaked, so that a stale reference shows in `refs`.
        let object = unsafe { &*self.0.cast::<gem::Object>() };
        if object.refs.fetch_sub(1, Ordering::AcqRel) == 1 && !std::thread::panicking() {
            gpu(|gpu| object.pages.iter().for_each(|&page| gpu.free(page)));
        }
    }
}

// ---- GPUVM.
#[derive(Clone, Copy, PartialEq)]
struct GpuVaFlags(u32);
struct GpuVaFlag;
impl GpuVaFlag {
    const INVALIDATED: GpuVaFlags = GpuVaFlags(1);
}
impl GpuVaFlags {
    fn contains(self, flag: GpuVaFlags) -> bool {
        self.0 & flag.0 != 0
    }
}
impl From<GpuVaFlags> for u32 {
    fn from(flags: GpuVaFlags) -> u32 {
        flags.0
    }
}
struct VmGpuVa {
    prot: Option<Prot>,
    bind_sequence: u64,
    _charge: Option<memacct::Usage>,
}
mod gpuvm {
    use super::*;
    pub struct GpuVa<T> {
        pub start: u64,
        pub len: u64,
        pub offset: u64,
        pub flags: GpuVaFlags,
        pub gem: ARef<gem::Object>,
        pub data: VmGpuVa,
        pub vm: std::marker::PhantomData<fn(T)>,
    }
    impl<T> GpuVa<T> {
        pub fn addr(&self) -> u64 {
            self.start
        }
        pub fn length(&self) -> u64 {
            self.len
        }
        pub fn flags(&self) -> GpuVaFlags {
            self.flags
        }
        pub fn data(&self) -> &VmGpuVa {
            &self.data
        }
        pub fn obj(&self) -> &gem::Object {
            &self.gem
        }
    }
}
type Va = gpuvm::GpuVa<VmInner>;
struct OpUnmap<'op, T>(&'op gpuvm::GpuVa<T>);
struct OpUnmapped<'op, T>(std::marker::PhantomData<&'op T>);
impl<'op, T> OpUnmap<'op, T> {
    fn va(&self) -> &gpuvm::GpuVa<T> {
        self.0
    }
    fn remove(self) -> (OpUnmapped<'op, T>, ()) {
        (OpUnmapped(std::marker::PhantomData), ())
    }
}
struct Piece(Range<u64>);
impl Piece {
    fn addr(&self) -> u64 {
        self.0.start
    }
    fn length(&self) -> u64 {
        self.0.end - self.0.start
    }
}
struct OpRemap<'op, T> {
    va: &'op gpuvm::GpuVa<T>,
    prev: Option<Piece>,
    next: Option<Piece>,
    kept: &'op mut Vec<(Range<u64>, VmGpuVa)>,
}
struct OpRemapped<'op, T>(std::marker::PhantomData<&'op T>);
struct OpRemapRet {
    unmapped_va: (),
    unused_va: Option<GpuVaAlloc>,
}
struct GpuVaAlloc;
impl<'op, T> OpRemap<'op, T> {
    fn va_to_unmap(&self) -> &gpuvm::GpuVa<T> {
        self.va
    }
    fn prev(&self) -> Option<&Piece> {
        self.prev.as_ref()
    }
    fn next(&self) -> Option<&Piece> {
        self.next.as_ref()
    }
    fn remap(self, _: [GpuVaAlloc; 2], a: VmGpuVa, b: VmGpuVa) -> (OpRemapped<'op, T>, OpRemapRet) {
        self.kept.extend(self.prev.map(|piece| (piece.0, a)));
        self.kept.extend(self.next.map(|piece| (piece.0, b)));
        (OpRemapped(std::marker::PhantomData), OpRemapRet { unmapped_va: (), unused_va: None })
    }
}
trait DriverGpuVm: Sized {
    type SmContext<'ctx>;
    fn sm_step_unmap<'op, 'ctx>(
        &mut self, op: OpUnmap<'op, Self>, ctx: &mut Self::SmContext<'ctx>,
    ) -> Result<OpUnmapped<'op, Self>, Error>;
    fn sm_step_remap<'op, 'ctx>(
        &mut self, op: OpRemap<'op, Self>, ctx: &mut Self::SmContext<'ctx>,
    ) -> Result<OpRemapped<'op, Self>, Error>;
}

struct VmOpResources;
impl VmOpResources {
    fn for_unmap() -> Result<Self> {
        Ok(Self)
    }
    fn without_gpuvas() -> Self {
        Self
    }
}
struct StepContext<'ctx> {
    lifetime: Option<&'ctx lifetime::VmLifetime>,
}
impl<'ctx> StepContext<'ctx> {
    fn new(
        _: Option<&'ctx device::Device<Bound>>, _: Prot, _: &'ctx mut VmOpResources,
    ) -> Result<Self> {
        Ok(Self { lifetime: None })
    }
    fn preallocated_gpuva(&mut self) -> Result<GpuVaAlloc> {
        Ok(GpuVaAlloc)
    }
    fn return_preallocated_gpuva(&mut self, _: GpuVaAlloc) {}
    fn preallocated_split_charge(&mut self) -> Option<memacct::Usage> {
        None
    }
    /* @context */
}

// ---- The driver's MMU state.
#[derive(Clone, Copy, PartialEq)]
enum UatFirmware {
    Handoff,
    PublishedRoots {},
}
impl UatFirmware {
    /* @is_no_peer */
}
struct SlotTTBS {
    ttb0: AtomicU64,
}
struct UatShared([SlotTTBS; UAT_NUM_CTX]);
impl UatShared {
    fn ttbs(&self) -> &[SlotTTBS; UAT_NUM_CTX] {
        &self.0
    }
    /* @roots */
}
/* @tagged_root */
struct UatInner {
    firmware: UatFirmware,
    m4_adopted: bool,
    shared: Mutex<UatShared>,
}
impl UatInner {
    fn lock(&self) -> MutexGuard<'_, UatShared> {
        self.shared.lock()
    }
    fn lock_m4_upper(&self, upper: bool) -> Result<Option<MutexGuard<'_, UatShared>>> {
        Ok((upper && self.m4_adopted).then(|| self.lock()))
    }
}
struct VmInner {
    is_kernel: bool,
    page_table: PageTable,
    uat_inner: Arc<UatInner>,
    deferred_tlbi: Option<KVec<(u64, u64)>>,
    slot: Option<u32>,
}
/* @merge */
/* @batch */
impl VmInner {
    fn ttb(&self) -> u64 {
        self.page_table.ttb()
    }
    fn slot(&self) -> Option<u32> {
        self.slot
    }
    fn mapping_mutation(&mut self) {}
    fn mapping_addition(&mut self) {}
    /* @inner */
}
impl DriverGpuVm for VmInner {
    type SmContext<'ctx> = StepContext<'ctx>;
    /* @steps */
}

/// What the VM reservation protects.
struct Mappings {
    inner: VmInner,
    vas: Vec<Va>,
    /// References GPUVM drops in its deferred cleanup.
    unlinked: Vec<ARef<gem::Object>>,
}
impl Mappings {
    fn sm_unmap(&mut self, addr: u64, size: u64, ctx: &mut StepContext<'_>) -> Result {
        let end = addr + size;
        for va in std::mem::take(&mut self.vas) {
            let (start, stop) = (va.start, va.start + va.len);
            if stop <= addr || start >= end {
                self.vas.push(va);
                continue;
            }
            let mut kept = Vec::new();
            if addr <= start && stop <= end {
                self.inner.sm_step_unmap(OpUnmap(&va), ctx)?;
            } else {
                let prev = (start < addr).then(|| Piece(start..addr));
                let next = (end < stop).then(|| Piece(end..stop));
                let op = OpRemap { va: &va, prev, next, kept: &mut kept };
                self.inner.sm_step_remap(op, ctx)?;
            }
            for (range, data) in kept {
                self.vas.push(gpuvm::GpuVa {
                    start: range.start,
                    len: range.end - range.start,
                    offset: va.offset + range.start - start,
                    flags: va.flags,
                    gem: (&*va.gem).into(),
                    data,
                    vm: std::marker::PhantomData,
                });
            }
            self.unlinked.push(va.gem);
        }
        Ok(())
    }
    fn unmap_where(
        &mut self, pred: impl Fn(&Va) -> bool, mut unmap: impl FnMut(&mut VmInner, &Va) -> Result,
    ) -> Result {
        for va in std::mem::take(&mut self.vas) {
            if pred(&va) {
                unmap(&mut self.inner, &va)?;
                self.unlinked.push(va.gem);
            } else {
                self.vas.push(va);
            }
        }
        Ok(())
    }
}
struct Reservation<'a>(MutexGuard<'a, Mappings>);
impl Reservation<'_> {
    fn unmap_all(&mut self, unmap: impl Fn(&mut VmInner, &Va) -> Result) -> Result {
        self.0.unmap_where(|_| true, unmap)
    }
    fn sm_unmap(&mut self, addr: u64, size: u64, ctx: &mut StepContext<'_>) -> Result {
        self.0.sm_unmap(addr, size, ctx)
    }
    fn find_bo(&self, gem: &gem::Object) -> Option<VmBo> {
        let of_gem = |va: &&Va| core::ptr::eq(va.obj(), gem);
        let newest = self.0.vas.iter().filter(of_gem).map(|va| va.data.bind_sequence).max()?;
        Some(VmBo { newest_bind: AtomicU64::new(newest), gem: gem.into() })
    }
    fn bo_unmap(&mut self, ctx: &mut StepContext<'_>, bo: &VmBo) -> Result {
        let of_bo = |va: &Va| core::ptr::eq(va.obj(), &*bo.gem);
        self.0.unmap_where(of_bo, |inner, va| inner.sm_step_unmap(OpUnmap(va), ctx).map(|_| ()))
    }
    fn unmap_object_where(
        &mut self, gem: &gem::Object, matches: impl Fn(&Va) -> bool,
        unmap: impl FnMut(&mut VmInner, &Va) -> Result,
    ) -> Result {
        self.0.unmap_where(|va| core::ptr::eq(va.obj(), gem) && matches(va), unmap)
    }
}
impl UnmapBatch for Reservation<'_> {
    fn inner(&mut self) -> &mut VmInner {
        &mut self.0.inner
    }
}
struct VmBo {
    newest_bind: AtomicU64,
    gem: ARef<gem::Object>,
}
impl VmBo {
    fn data(&self) -> &Self {
        self
    }
}
struct VmExec<'a> {
    unique_gpuvm: Reservation<'a>,
}
struct GpuVm(Mutex<Mappings>);
impl GpuVm {
    fn lock_inner(&self) -> Reservation<'_> {
        Reservation(self.0.lock())
    }
    unsafe fn exec_lock_vm(&self, _: Option<()>, _: bool) -> Result<VmExec<'_>> {
        Ok(VmExec { unique_gpuvm: self.lock_inner() })
    }
}

// ---- mmu/lifetime.rs.
mod bind {
    pub struct PreparedUserUnmap {
        pub iova: u64,
        pub size: u64,
    }
}
mod g17 {
    pub mod status {
        pub struct VmStatus;
        impl VmStatus {
            pub fn get(&self) -> u32 {
                0
            }
            pub fn reported_error(&self) -> u32 {
                0
            }
            pub fn record(&self, _: i32) {
                panic!("cleanup failed")
            }
        }
    }
}
mod residency {
    pub struct Lease;
    pub struct Gate;
    impl Gate {
        pub fn needs_slow_enter(&self) -> bool {
            false
        }
    }
}
mod lifetime {
    use super::*;
    /* @closed_object */
    /* @state */
    /* @state_impl */
    pub struct VmLifetime {
        pub(super) state: Mutex<State>,
        pub(super) has_active: AtomicBool,
        pub(super) closed: AtomicBool,
        pub(super) changed: CondVar,
        pub(super) purge_state: Mutex<usize>,
        pub(super) purge_active: AtomicBool,
        pub(super) purge_done: CondVar,
    }
    impl VmLifetime {
        pub fn new() -> Arc<Self> {
            Arc::new(Self {
                state: Mutex(StdMutex::new(/* @new_state */)),
                has_active: AtomicBool::new(false),
                closed: AtomicBool::new(false),
                changed: CondVar::new(),
                purge_state: Mutex(StdMutex::new(0)),
                purge_active: AtomicBool::new(false),
                purge_done: CondVar::new(),
            })
        }
        /* @lifetime */
    }
    /* @job_guard */
    /* @job_drop */
    pub struct MappingCommit {
        lifetime: Arc<VmLifetime>,
    }
    /* @commit_drop */

    #[derive(Clone)]
    pub struct Vm {
        pub gpuvm: Arc<GpuVm>,
        pub uat_inner: Arc<UatInner>,
        pub bind_sequence: Arc<AtomicU64>,
        pub lifetime: Option<Arc<VmLifetime>>,
        pub status: Option<Arc<g17::status::VmStatus>>,
        pub residency: Option<Arc<residency::Gate>>,
    }
    impl Vm {
        fn current_bind_sequence(&self) -> u64 {
            self.bind_sequence.load(Ordering::Acquire)
        }
        fn enter_retirement_residency(&self) {}
        fn enter_residency(&self) -> Result<Option<residency::Lease>> {
            Ok(None)
        }
        fn untrack_shared_range(&self, _: u64, _: u64) {}
        fn untrack_shared_object_before(&self, _: &gem::Object, _: u64) {}
        fn defer_unmap(&self, _: u64, _: u64) -> Result<bool> {
            Ok(false)
        }
        fn drop_mappings_now(&self, _: &gem::Object) -> Result {
            unreachable!("these VMs have a lifetime")
        }
        fn unmap_prepared_locked(
            &self, _: &mut Reservation<'_>, _: &mut bind::PreparedUserUnmap,
        ) -> Result {
            unreachable!("no VM is quarantined")
        }
        pub fn bo_deferred_cleanup(&self) {
            let unlinked = std::mem::take(&mut self.gpuvm.0.lock().unlinked);
            drop(unlinked);
        }
        /* @vm */
    }

// ---- What a client does.
const CONTEXTS: [usize; 2] = [4, 9];
static JOBS: AtomicUsize = AtomicUsize::new(1);

struct Job(u32, Option<VmJobGuard>);
impl Vm {
    /// Two contexts name the root: the bind slot and one an earlier binding left behind.
    fn create(firmware: UatFirmware, m4_adopted: bool) -> Self {
        let ttbs = std::array::from_fn(|ctx| SlotTTBS {
            ttb0: AtomicU64::new(if CONTEXTS.contains(&ctx) { tagged_root(ROOT, ctx) } else { 0 }),
        });
        let uat_inner = Arc::new(UatInner {
            firmware,
            m4_adopted,
            shared: Mutex(StdMutex::new(UatShared(ttbs))),
        });
        let inner = VmInner {
            is_kernel: false,
            page_table: PageTable,
            uat_inner: uat_inner.clone(),
            deferred_tlbi: None,
            slot: Some(CONTEXTS[0] as u32),
        };
        let mappings = Mappings { inner, vas: Vec::new(), unlinked: Vec::new() };
        Vm {
            gpuvm: Arc::new(GpuVm(Mutex(StdMutex::new(mappings)))),
            uat_inner,
            bind_sequence: Arc::new(AtomicU64::new(0)),
            lifetime: Some(VmLifetime::new()),
            status: None,
            residency: None,
        }
    }
    fn bind(&self, gem: &gem::Object, addr: u64, cached: bool) {
        assert!(!cached || self.cached_user_binds());
        let bind_sequence = self.bind_sequence.fetch_add(1, Ordering::AcqRel) + 1;
        let mut mappings = self.gpuvm.0.lock();
        gpu(|gpu| {
            for (i, &page) in gem.pages.iter().enumerate() {
                let leaf = Leaf { page, prot: Prot { cached } };
                assert!(gpu.table.insert(addr + i as u64 * PG, leaf).is_none());
            }
        });
        mappings.vas.push(gpuvm::GpuVa {
            start: addr,
            len: gem.pages.len() as u64 * PG,
            offset: 0,
            flags: GpuVaFlags(if cached { GPUVA_CACHED } else { 0 }),
            gem: gem.into(),
            data: VmGpuVa { prot: Some(Prot { cached }), bind_sequence, _charge: None },
            vm: std::marker::PhantomData,
        });
    }
    /// VM_BIND with one unmap.
    fn unbind(&self, addr: u64, pages: u64) {
        self.unmap_range_commit(None, addr, pages * PG, true).unwrap();
        self.bo_deferred_cleanup();
    }
    /// VM_DESTROY, or the end of the file.
    fn destroy(&self) {
        self.unmap_user_ranges(0..1 << 40, 0..0).unwrap();
        self.bo_deferred_cleanup();
    }
    /// GEM_CLOSE. A destroyed VM is not in the file's table and does not hear of it.
    fn close(&self, handle: ARef<gem::Object>) {
        if !self.lifetime.as_ref().unwrap().closed.load(Ordering::Acquire) {
            self.drop_mappings(&handle).unwrap();
        }
    }
    /// SUBMIT. `None` once the VM is destroyed.
    fn submit(&self) -> Option<Job> {
        let guard = self.retain_job().ok()?;
        let id = JOBS.fetch_add(1, Ordering::Relaxed) as u32;
        self.release_submitted();
        Some(Job(id, Some(guard)))
    }
    /// What the ioctl does with the VM once the queue has the job.
    fn release_submitted(&self) {
        /* @submitted */
    }
    fn held(&self) -> usize {
        self.lifetime.as_ref().unwrap().state.lock().held.len()
    }
}
impl Job {
    /// Writes `pages` pages through every context. Returns whether all were mapped.
    fn write(&self, addr: u64, pages: u64) -> bool {
        (0..pages).fold(true, |mapped, i| {
            CONTEXTS.iter().fold(mapped, |mapped, &ctx| {
                gpu(|gpu| gpu.write(self.0, ctx as u8, addr + i * PG)) && mapped
            })
        })
    }
}
impl Drop for Job {
    fn drop(&mut self) {
        // The firmware reports a job complete after the write-back.
        gpu(|gpu| gpu.retire(self.0));
        self.1.take();
    }
}

fn reset() {
    *GPU.lock().unwrap_or_else(|poisoned| poisoned.into_inner()) = None;
}
fn freed(pages: &[u64]) -> bool {
    gpu(|gpu| pages.iter().all(|page| gpu.freed.contains(page)))
}
fn mapped() -> usize {
    gpu(|gpu| gpu.table.len())
}
/// The UATs that take cached user mappings: an adopted M4 one and published roots.
const UATS: [(UatFirmware, bool); 2] =
    [(UatFirmware::Handoff, true), (UatFirmware::PublishedRoots {}, false)];
const VA: u64 = 0x100_0000;

#[test]
fn cached_binds_need_a_uat_that_can_invalidate_every_context() {
    assert!(Vm::create(UatFirmware::Handoff, true).cached_user_binds());
    assert!(Vm::create(UatFirmware::PublishedRoots {}, false).cached_user_binds());
    assert!(!Vm::create(UatFirmware::Handoff, false).cached_user_binds());
}

#[test]
fn an_unmap_downgrades_and_invalidates_and_an_idle_vm_holds_nothing() {
    for (firmware, m4) in UATS {
        reset();
        let vm = Vm::create(firmware, m4);
        let gem = gem::Object::new(4);
        let pages = gem.pages.clone();
        vm.bind(&gem, VA, true);
        let job = vm.submit().unwrap();
        assert!(job.write(VA, 4));
        drop(job);
        vm.unbind(VA, 4);
        assert_eq!((mapped(), vm.held()), (0, 0));
        assert!(!freed(&pages), "the handle still holds it");
        vm.close(gem);
        assert!(freed(&pages));
    }
}

#[test]
fn a_hole_and_its_surviving_pieces_are_downgraded() {
    for (firmware, m4) in UATS {
        reset();
        let vm = Vm::create(firmware, m4);
        let gem = gem::Object::new(8);
        let pages = gem.pages.clone();
        vm.bind(&gem, VA, true);
        let job = vm.submit().unwrap();
        assert!(job.write(VA, 8));
        vm.unbind(VA + 2 * PG, 3);
        assert_eq!((mapped(), vm.held()), (5, 1));
        // The pieces stay cached, and go like any cached mapping.
        assert!(gpu(|gpu| gpu.table.values().all(|leaf| leaf.prot.cached)));
        assert!(job.write(VA, 2) && !job.write(VA + 2 * PG, 1) && job.write(VA + 5 * PG, 3));
        vm.unbind(VA, 8);
        assert_eq!((mapped(), vm.held()), (0, 1), "held once");
        vm.destroy();
        vm.close(gem);
        assert!(!freed(&pages));
        drop(job);
        assert!(freed(&pages));
    }
}

/// The VM no longer maps the object, does not hear of its handle close, and its job runs on.
#[test]
fn an_object_unmapped_under_a_running_job_outlives_it() {
    for (firmware, m4) in UATS {
        for destroy_first in [false, true] {
            reset();
            let vm = Vm::create(firmware, m4);
            let gem = gem::Object::new(4);
            let pages = gem.pages.clone();
            vm.bind(&gem, VA, true);
            let jobs = [vm.submit().unwrap(), vm.submit().unwrap()];
            assert!(jobs[0].write(VA, 4) && jobs[1].write(VA, 1));
            vm.unbind(VA, 4);
            if destroy_first {
                vm.destroy();
                vm.close(gem);
            } else {
                vm.close(gem);
                vm.destroy();
            }
            let [first, last] = jobs;
            drop(first);
            assert!(!freed(&pages));
            drop(last);
            assert!(freed(&pages));
            assert_eq!(vm.held(), 0);
        }
    }
}

/// Without a cached leaf the invalidation ends all writes, so nothing is kept longer than before.
#[test]
fn an_uncached_mapping_is_not_held() {
    reset();
    let vm = Vm::create(UatFirmware::Handoff, true);
    let gem = gem::Object::new(4);
    let pages = gem.pages.clone();
    vm.bind(&gem, VA, false);
    let job = vm.submit().unwrap();
    assert!(job.write(VA, 4));
    vm.unbind(VA, 4);
    assert_eq!(vm.held(), 0);
    vm.destroy();
    vm.close(gem);
    assert!(freed(&pages));
    drop(job);
}

/// Closing the VM or the handles of a file, in any order and with a job running, as at SIGKILL.
#[test]
fn closing_a_vm_keeps_cached_leaves_until_its_jobs_end() {
    for (firmware, m4) in UATS {
        for (running, handle_first) in [(false, false), (false, true), (true, false), (true, true)] {
            reset();
            let vm = Vm::create(firmware, m4);
            let gem = gem::Object::new(4);
            let pages = gem.pages.clone();
            vm.bind(&gem, VA, true);
            let job = vm.submit().unwrap();
            assert!(job.write(VA, 4));
            let job = running.then_some(job);
            if handle_first {
                vm.close(gem);
                assert_eq!(mapped(), if running { 4 } else { 0 });
                vm.destroy();
            } else {
                vm.destroy();
                vm.close(gem);
            }
            assert_eq!(freed(&pages), !running);
            assert!(vm.submit().is_none());
            drop(job);
            assert!(freed(&pages));
            assert_eq!(mapped(), 0);
        }
    }
}

/// The VM is idle when the unmap starts, and a job gets in before the leaf changes.
#[test]
fn a_job_admitted_during_the_unmap_is_waited_for() {
    for (firmware, m4) in UATS {
        reset();
        let vm = Vm::create(firmware, m4);
        let gem = gem::Object::new(1);
        let pages = gem.pages.clone();
        vm.bind(&gem, VA, true);
        let started = Arc::new(StdMutex::new(None));
        let (other, slot) = (vm.clone(), started.clone());
        *DURING_DOWNGRADE.lock().unwrap() = Some(Box::new(move || {
            let job = other.submit().unwrap();
            assert!(job.write(VA, 1));
            *slot.lock().unwrap() = Some(job);
        }));
        vm.unbind(VA, 1);
        vm.destroy();
        vm.close(gem);
        assert!(!freed(&pages));
        let job = started.lock().unwrap().take().unwrap();
        drop(job);
        assert!(freed(&pages));
    }
}

/// The last job retires while the unmap runs, and another thread submits the next one at once. The
/// retirement must not give the object back while the next job could still use its leaves.
#[test]
fn a_retirement_during_the_unmap_waits_for_it() {
    for (firmware, m4) in UATS {
        reset();
        let vm = Vm::create(firmware, m4);
        let gem = gem::Object::new(1);
        let pages = gem.pages.clone();
        vm.bind(&gem, VA, true);
        let job = vm.submit().unwrap();
        assert!(job.write(VA, 1));
        let threads = Arc::new(StdMutex::new(None));
        let (other, slot) = (vm.clone(), threads.clone());
        *DURING_DOWNGRADE.lock().unwrap() = Some(Box::new(move || {
            let retirement = std::thread::spawn(move || drop(job));
            while other.lifetime.as_ref().unwrap().state.lock().active != 0 {
                std::thread::yield_now();
            }
            let submission = std::thread::spawn(move || {
                let job = other.submit().unwrap();
                job.write(VA, 1);
                job
            });
            std::thread::sleep(Duration::from_millis(50));
            *slot.lock().unwrap() = Some((retirement, submission));
        }));
        vm.unbind(VA, 1);
        let (retirement, submission) = threads.lock().unwrap().take().unwrap();
        retirement.join().unwrap();
        let job = submission.join().unwrap();
        vm.destroy();
        vm.close(gem);
        drop(job);
        assert!(freed(&pages));
        assert_eq!(vm.held(), 0);
    }
}

#[test]
fn the_last_job_releases_what_was_held_and_the_vm_goes_on() {
    reset();
    let vm = Vm::create(UATS[0].0, UATS[0].1);
    let gem = gem::Object::new(2);
    let pages = gem.pages.clone();
    for round in 0..3 {
        vm.bind(&gem, VA, true);
        let job = vm.submit().unwrap();
        assert!(job.write(VA, 2));
        vm.unbind(VA, 1);
        vm.unbind(VA + PG, 1);
        drop(job);
        assert_eq!(vm.held(), 0);
    }
    vm.close(gem);
    assert!(freed(&pages));
}

/// A game whose frames overlap: the GPU always has a job. Each frame uses its own object, which the
/// client closes once that frame is done.
#[test]
fn a_vm_that_is_never_idle_gives_closed_objects_back() {
    for (firmware, m4) in UATS {
        for cached in [false, true] {
            reset();
            let vm = Vm::create(firmware, m4);
            let mut frames = std::collections::VecDeque::new();
            let mut closed = Vec::new();
            let mut most = 0;
            for frame in 0..100 {
                let gem = gem::Object::new(4);
                let addr = VA + frame * 16 * PG;
                vm.bind(&gem, addr, cached);
                let job = vm.submit().unwrap();
                assert!(job.write(addr, 4));
                frames.push_back((job, gem));
                if frames.len() > 2 {
                    let (job, gem) = frames.pop_front().unwrap();
                    drop(job);
                    closed.push(gem.pages.clone());
                    vm.close(gem);
                }
                most = most.max(closed.iter().filter(|pages| !freed(pages)).count());
            }
            // An object waits for the frames in flight, and a cached one once more for those that
            // started before its unmap.
            assert!(most <= 12, "{most} of {} closed objects kept", closed.len());
            frames.into_iter().for_each(|(job, gem)| {
                drop(job);
                vm.close(gem);
            });
            gpu(|gpu| assert_eq!(gpu.freed.len() as u64, gpu.next_page));
        }
    }
}

/// Later jobs do not extend the wait, and only the end of the earlier ones ends it, in any order.
#[test]
fn a_closed_object_waits_for_the_jobs_accepted_before_the_close() {
    for (firmware, m4) in UATS {
        for newer_first in [false, true] {
            reset();
            let vm = Vm::create(firmware, m4);
            let gem = gem::Object::new(4);
            let pages = gem.pages.clone();
            vm.bind(&gem, VA, false);
            let mut jobs = vec![vm.submit().unwrap(), vm.submit().unwrap()];
            vm.close(gem);
            let mut later = vec![vm.submit().unwrap()];
            drop(jobs.remove(usize::from(newer_first)));
            for _ in 0..4 {
                later.push(vm.submit().unwrap());
                assert!(jobs[0].write(VA, 4), "unmapped under a job that can use it");
            }
            drop(jobs);
            later.push(vm.submit().unwrap());
            assert!(freed(&pages) && mapped() == 0);
        }
    }
}

/// Nothing stops a client from using an object after it closed the handle.
#[test]
fn a_job_that_wrote_through_a_closed_cached_mapping_is_waited_for() {
    for (firmware, m4) in UATS {
        for newer_binding in [false, true] {
            reset();
            let vm = Vm::create(firmware, m4);
            let gem = gem::Object::new(4);
            let pages = gem.pages.clone();
            vm.bind(&gem, VA, true);
            let other_handle = newer_binding.then(|| ARef::from(&*gem));
            let before = vm.submit().unwrap();
            vm.close(gem);
            if let Some(gem) = &other_handle {
                vm.bind(gem, VA + 16 * PG, true);
            }
            let after = vm.submit().unwrap();
            assert!(after.write(VA, 4));
            drop(before);
            let mut later = vec![vm.submit().unwrap()];
            assert_eq!(mapped(), if newer_binding { 4 } else { 0 }, "only what the close covers");
            other_handle.into_iter().for_each(|handle| vm.close(handle));
            later.push(vm.submit().unwrap());
            assert!(!freed(&pages));
            drop(after);
            // What the second close covers waits for the jobs before that one.
            for _ in 0..8 {
                later.push(vm.submit().unwrap());
                drop(later.remove(0));
            }
            assert!(freed(&pages) && mapped() == 0);
        }
    }
}

/// The same with a newer binding of the object, which the close does not cover.
#[test]
fn a_newer_binding_does_not_end_the_wait_for_such_a_job() {
    for (firmware, m4) in UATS {
        reset();
        let vm = Vm::create(firmware, m4);
        let gem = gem::Object::new(4);
        let pages = gem.pages.clone();
        vm.bind(&gem, VA, true);
        let other_handle = ARef::from(&*gem);
        let before = vm.submit().unwrap();
        vm.close(gem);
        vm.bind(&other_handle, VA + 16 * PG, false);
        let after = vm.submit().unwrap();
        assert!(after.write(VA, 4));
        drop(before);
        let later = vm.submit().unwrap();
        assert!(mapped() == 4 && later.write(VA + 16 * PG, 4));
        vm.unbind(VA + 16 * PG, 4);
        vm.destroy();
        vm.close(other_handle);
        drop(later);
        assert!(!freed(&pages));
        drop(after);
        assert!(freed(&pages));
    }
}

/// The first job reference of a submission is taken before its commands are checked, the others
/// after. The mappings they were checked against stay until the last command is done.
#[test]
fn all_commands_of_a_submission_keep_what_the_first_one_kept() {
    reset();
    let vm = Vm::create(UATS[0].0, UATS[0].1);
    let gem = gem::Object::new(4);
    let pages = gem.pages.clone();
    vm.bind(&gem, VA, true);
    let mut commands = KVec::new();
    commands.push(vm.retain_job().unwrap(), GFP_KERNEL).unwrap();
    vm.close(gem);
    let mut later = vec![vm.submit().unwrap()];
    vm.retain_jobs(1, &mut commands).unwrap();
    drop(commands.remove(0));
    later.push(vm.submit().unwrap());
    assert!(later[1].write(VA, 4), "unmapped under the second command");
    drop(commands);
    for _ in 0..4 {
        later.push(vm.submit().unwrap());
        drop(later.remove(0));
    }
    assert!(freed(&pages));
}

/// A failed job may still run, so nothing is unmapped before the VM is idle.
#[test]
fn a_blocked_vm_unmaps_nothing_until_its_last_job() {
    reset();
    let vm = Vm::create(UATS[0].0, UATS[0].1);
    let gem = gem::Object::new(4);
    let pages = gem.pages.clone();
    vm.bind(&gem, VA, true);
    let before = vm.submit().unwrap();
    vm.close(gem);
    let failed = vm.submit().unwrap();
    vm.lifetime.as_ref().unwrap().state.lock().blocked = true;
    drop(before);
    vm.release_submitted();
    assert!(vm.submit().is_none() && mapped() == 4);
    drop(failed);
    assert!(freed(&pages) && mapped() == 0);
    assert!(vm.submit().is_some());
}

/// The last job retires while a submission unmaps what was closed. It leaves the object to the
/// unmap, and an idle client may never submit again.
#[test]
fn a_retirement_during_the_release_leaves_nothing_held() {
    for (firmware, m4) in UATS {
        reset();
        let vm = Vm::create(firmware, m4);
        let gem = gem::Object::new(4);
        let pages = gem.pages.clone();
        vm.bind(&gem, VA, true);
        let before = vm.submit().unwrap();
        vm.close(gem);
        let last = vm.submit().unwrap();
        drop(before);
        let thread = Arc::new(StdMutex::new(None));
        let (other, slot) = (vm.clone(), thread.clone());
        *DURING_DOWNGRADE.lock().unwrap() = Some(Box::new(move || {
            let retirement = std::thread::spawn(move || drop(last));
            while other.lifetime.as_ref().unwrap().state.lock().active != 0 {
                std::thread::yield_now();
            }
            *slot.lock().unwrap() = Some(retirement);
        }));
        vm.release_submitted();
        // Without a release there was no unmap, and the job must not reach the next test.
        let unused = DURING_DOWNGRADE.lock().unwrap().take();
        drop(unused);
        thread.lock().unwrap().take().expect("no unmap").join().unwrap();
        assert!(freed(&pages) && mapped() == 0);
    }
}

/// Threads of one client: two submit, two bind, unbind and close.
#[test]
fn threads_neither_free_early_nor_leak_nor_deadlock() {
    for (firmware, m4) in UATS {
        reset();
        let vm = Vm::create(firmware, m4);
        std::thread::scope(|scope| {
            for thread in 0..2 {
                let vm = &vm;
                scope.spawn(move || {
                    let mut jobs = std::collections::VecDeque::new();
                    for i in 0..2000 {
                        let job = vm.submit().unwrap();
                        job.write(VA + (i % 8) * 16 * PG, 4);
                        jobs.push_back(job);
                        if jobs.len() > 2 + thread {
                            jobs.pop_front();
                        }
                    }
                });
                scope.spawn(move || {
                    for i in 0..1000 {
                        let addr = VA + (thread as u64 * 4096 + i) * 16 * PG;
                        let gem = gem::Object::new(4);
                        vm.bind(&gem, addr, i % 3 != 0);
                        vm.submit().unwrap().write(addr, 4);
                        if i % 4 == 0 {
                            vm.unbind(addr + PG, 2);
                        }
                        vm.close(gem);
                    }
                });
            }
        });
        assert_eq!((mapped(), vm.held()), (0, 0));
        gpu(|gpu| assert_eq!(gpu.freed.len() as u64, gpu.next_page, "leaked pages"));
    }
}

/// Random clients: whatever the order, no page is freed early and none is kept in the end.
#[test]
fn random_clients_neither_free_early_nor_leak() {
    let mut seed = 0x9e37_79b9_7f4a_7c15_u64;
    let mut rand = |n: u64| {
        seed = seed.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        (seed >> 33) % n
    };
    for client in 0..400 {
        reset();
        let (firmware, m4) = UATS[client % UATS.len()];
        let vm = Vm::create(firmware, m4);
        let mut handles: Vec<Option<ARef<gem::Object>>> = (0..6).map(|_| None).collect();
        let mut jobs: Vec<Job> = Vec::new();
        let slot_va = |slot: usize| VA + slot as u64 * 16 * PG;
        for _ in 0..80 {
            let slot = rand(6) as usize;
            match rand(6) {
                0 | 1 if handles[slot].is_none() => {
                    vm.unbind(slot_va(slot), 16);
                    let gem = gem::Object::new(1 + rand(8) as usize);
                    vm.bind(&gem, slot_va(slot), rand(4) != 0);
                    handles[slot] = Some(gem);
                }
                0 | 1 => vm.unbind(slot_va(slot) + rand(8) * PG, 1 + rand(4)),
                2 => jobs.extend(vm.submit()),
                3 if !jobs.is_empty() => drop(jobs.swap_remove(rand(jobs.len() as u64) as usize)),
                4 => handles[slot].take().into_iter().for_each(|handle| vm.close(handle)),
                _ => jobs.iter().for_each(|job| {
                    job.write(slot_va(slot), 8);
                }),
            }
        }
        vm.destroy();
        handles.into_iter().flatten().for_each(|handle| vm.close(handle));
        jobs.clear();
        assert_eq!((mapped(), vm.held()), (0, 0));
        gpu(|gpu| assert_eq!(gpu.freed.len() as u64, gpu.next_page, "leaked pages"));
    }
}
}
