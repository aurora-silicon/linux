// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Asahi GPU object model
//!
//! The AGX GPU includes a coprocessor that uses a large number of shared memory structures to
//! communicate with the driver. These structures contain GPU VA pointers to each other, which are
//! directly dereferenced by the firmware and are expected to always be valid for the usage
//! lifetime of the containing struct (which is an implicit contract, not explicitly managed).
//! Any faults cause an unrecoverable firmware crash, requiring a full system reboot.
//!
//! In order to manage this complexity safely, we implement a GPU object model using Rust's type
//! system to enforce GPU object lifetime relationships. GPU objects represent an allocated piece
//! of memory of a given type, mapped to the GPU (and usually also the CPU). On the CPU side,
//! these objects are associated with a pure Rust structure that contains the objects it depends
//! on (or references to them). This allows us to map Rust lifetimes into the GPU object model
//! system. Then, GPU VA pointers also inherit those lifetimes, which means the Rust borrow checker
//! can ensure that all pointers are assigned an address that is guaranteed to outlive the GPU
//! object it points to.
//!
//! Since the firmware object model does have self-referencing pointers (and there is of course no
//! underlying revocability mechanism to make it safe), we must have an escape hatch. GPU pointers
//! can be weak pointers, which do not enforce lifetimes. In those cases, it is the user's
//! responsibility to ensure that lifetime requirements are met.
//!
//! In other words, the model is necessarily leaky and there is no way to fully map Rust safety to
//! GPU firmware object safety. The goal of the model is to make it easy to model the lifetimes of
//! GPU objects and have the compiler help in avoiding mistakes, rather than to guarantee safety
//! 100% of the time as would be the case for CPU-side Rust code.

// TODO: There is a fundamental soundness issue with sharing memory with the GPU (that even affects
// C code too). Since the GPU is free to mutate that memory at any time, normal reference invariants
// cannot be enforced on the CPU side. For example, the compiler could perform an optimization that
// assumes that a given memory location does not change between two reads, and causes UB otherwise,
// and then the GPU could mutate that memory out from under the CPU.
//
// For cases where we *expect* this to happen, we use atomic types, which avoid this issue. However,
// doing so for every single field of every type is a non-starter. Right now, there seems to be no
// good solution for this that does not come with significant performance or ergonomics downsides.
//
// In *practice* we are almost always only writing GPU memory, and only reading from atomics, so the
// chances of this actually triggering UB (e.g. a security issue that can be triggered from the GPU
// side) due to a compiler optimization are very slim.
//
// Further discussion: https://github.com/rust-lang/unsafe-code-guidelines/issues/152

use kernel::{
    error::code::*,
    prelude::*, //
};

use core::fmt;
use core::fmt::Debug;
use core::fmt::Formatter;
use core::marker::PhantomData;
use core::mem::MaybeUninit;
use core::num::NonZeroU64;
use core::ops::{
    Deref,
    DerefMut,
    Index,
    IndexMut, //
};
use core::{mem, ptr, slice};

use crate::alloc::Allocation;
use crate::debug::*;
use crate::fw::types::Zeroable;
use crate::mmu;

const DEBUG_CLASS: DebugFlags = DebugFlags::Object;

/// A GPU-side strong pointer, which is a 64-bit non-zero VA with an associated lifetime.
///
/// In rare cases these pointers are not aligned, so this is `packed(1)`.
#[repr(C, packed(1))]
pub(crate) struct GpuPointer<'a, T: ?Sized>(NonZeroU64, PhantomData<&'a T>);

impl<'a, T: ?Sized> GpuPointer<'a, T> {
    /// Logical OR the pointer with an arbitrary `u64`. This is used when GPU struct fields contain
    /// misc flag fields in the upper bits. The lifetime is retained. This is GPU-unsafe in
    /// principle, but we assert that only non-implemented address bits are touched, which is safe
    /// for pointers used by the GPU (not by firmware).
    pub(crate) fn or(&self, other: u64) -> GpuPointer<'a, T> {
        // This will fail for kernel-half pointers, which should not be ORed.
        assert_eq!(self.0.get() & other, 0);
        // Assert that we only touch the high bits.
        assert_eq!(other & 0xffffffffff, 0);
        GpuPointer(self.0 | other, PhantomData)
    }

    /// Add an arbitrary offset to the pointer. This is not safe (from the GPU perspective), and
    /// should only be used via the `inner_ptr` macro to get pointers to inner fields, hence we mark
    /// it `unsafe` to discourage direct use.
    ///
    /// # Safety
    /// Do not use directly, only via `inner_ptr`.
    // NOTE: The third argument is a type inference hack.
    pub(crate) unsafe fn offset<U>(&self, off: usize, _: *const U) -> GpuPointer<'a, U> {
        let addr = self
            .0
            .get()
            .checked_add(off as u64)
            .and_then(NonZeroU64::new)
            .expect("GPU pointer offset overflow");
        GpuPointer::<'a, U>(addr, PhantomData)
    }
}

/// Validates that a GPU allocation has a non-zero start address and that
/// `[gpu_ptr, gpu_ptr + size]` does not wrap `u64` (including the one-past-end
/// address returned by `GpuOnlyArray::gpu_offset_pointer(len)`).
fn checked_gpu_range(gpu_ptr: u64, size: usize) -> Result<NonZeroU64> {
    let addr = NonZeroU64::new(gpu_ptr).ok_or(EINVAL)?;
    let size_u64 = u64::try_from(size).map_err(|_| EINVAL)?;
    gpu_ptr.checked_add(size_u64).ok_or(EINVAL)?;
    Ok(addr)
}

fn gpu_pointer_addr(
    iova: u64,
    map_size: usize,
    offset: usize,
    elem_size: usize,
) -> Result<NonZeroU64> {
    let offset_u64 = u64::try_from(offset).map_err(|_| EINVAL)?;
    let addr = iova.checked_add(offset_u64).ok_or(EINVAL)?;
    let _ = NonZeroU64::new(addr).ok_or(EINVAL)?;
    let end = offset.checked_add(elem_size).ok_or(EINVAL)?;
    if end > map_size {
        return Err(ERANGE);
    }
    checked_gpu_range(addr, elem_size)
}

impl<'a, T> GpuPointer<'a, T> {
    /// Create a GPU pointer from a KernelMapping and an offset.
    /// TODO: Change all GPU pointers to point to the raw types so size_of here is GPU-sound.
    pub(crate) fn from_mapping(
        mapping: &'a mmu::KernelMapping,
        offset: usize,
    ) -> Result<GpuPointer<'a, T>> {
        let gpu_addr =
            gpu_pointer_addr(mapping.iova(), mapping.size(), offset, mem::size_of::<T>())?;
        Ok(Self(gpu_addr, PhantomData))
    }
}

impl<'a, T: ?Sized> Debug for GpuPointer<'a, T> {
    fn fmt(&self, f: &mut Formatter<'_>) -> fmt::Result {
        let val = self.0;
        f.write_fmt(format_args!("{:#x} ({})", val, core::any::type_name::<T>()))
    }
}

impl<'a, T: ?Sized> From<GpuPointer<'a, T>> for u64 {
    fn from(value: GpuPointer<'a, T>) -> Self {
        value.0.get()
    }
}

/// Take a pointer to a sub-field within a structure pointed to by a GpuPointer, keeping the
/// lifetime.
#[macro_export]
macro_rules! inner_ptr {
    ($gpuva:expr, $($f:tt)*) => ({
        // This mirrors kernel::offset_of(), except we use type inference to avoid having to know
        // the type of the pointer explicitly.
        fn uninit_from<T: GpuStruct>(_: GpuPointer<'_, T>) -> core::mem::MaybeUninit<T::Raw<'static>> {
            core::mem::MaybeUninit::uninit()
        }
        let tmp = uninit_from($gpuva);
        let outer = tmp.as_ptr();
        // SAFETY: The pointer is valid and aligned, just not initialised; `addr_of` ensures that
        // we don't actually read from `outer` (which would be UB) nor create an intermediate
        // reference.
        let p: *const _ = unsafe { core::ptr::addr_of!((*outer).$($f)*) };
        let inner = p.cast::<u8>();
        // SAFETY: The two pointers are within the same allocation block.
        let off = unsafe { inner.offset_from(outer.cast::<u8>()) };
        // SAFETY: The resulting pointer is guaranteed to point to valid memory within the outer
        // object.
        unsafe { $gpuva.offset(off.try_into().unwrap(), p) }
    })
}

/// A GPU-side weak pointer, which is a 64-bit non-zero VA with no lifetime.
///
/// In rare cases these pointers are not aligned, so this is `packed(1)`.
#[repr(C, packed(1))]
pub(crate) struct GpuWeakPointer<T: ?Sized>(NonZeroU64, PhantomData<*const T>);

/// SAFETY: GPU weak pointers are always safe to share between threads.
unsafe impl<T: ?Sized> Send for GpuWeakPointer<T> {}
/// SAFETY: GPU weak pointers are always safe to share between threads.
unsafe impl<T: ?Sized> Sync for GpuWeakPointer<T> {}

// Weak pointers can be copied/cloned regardless of their target type.
impl<T: ?Sized> Copy for GpuWeakPointer<T> {}

impl<T: ?Sized> Clone for GpuWeakPointer<T> {
    fn clone(&self) -> Self {
        *self
    }
}

impl<T: ?Sized> GpuWeakPointer<T> {
    /// Add an arbitrary offset to the pointer. This is not safe (from the GPU perspective), and
    /// should only be used via the `inner_weak_ptr` macro to get pointers to inner fields, hence we
    /// mark it `unsafe` to discourage direct use.
    ///
    /// # Safety
    /// Do not use directly, only via `inner_weak_ptr`.
    // NOTE: The third argument is a type inference hack.
    pub(crate) unsafe fn offset<U>(&self, off: usize, _: *const U) -> GpuWeakPointer<U> {
        let addr = self
            .0
            .get()
            .checked_add(off as u64)
            .and_then(NonZeroU64::new)
            .expect("GPU weak pointer offset overflow");
        GpuWeakPointer::<U>(addr, PhantomData)
    }

    /// Upgrade a weak pointer into a strong pointer. This is not considered safe from the GPU
    /// perspective.
    ///
    /// # Safety
    /// The caller must ensure tht the data pointed to lives in the GPU at least as long as the
    /// returned lifetime.
    pub(crate) unsafe fn upgrade<'a>(&self) -> GpuPointer<'a, T> {
        GpuPointer(self.0, PhantomData)
    }
}

impl<T: ?Sized> From<GpuWeakPointer<T>> for u64 {
    fn from(value: GpuWeakPointer<T>) -> Self {
        value.0.get()
    }
}

impl<T: ?Sized> Debug for GpuWeakPointer<T> {
    fn fmt(&self, f: &mut Formatter<'_>) -> fmt::Result {
        let val = self.0;
        f.write_fmt(format_args!("{:#x} ({})", val, core::any::type_name::<T>()))
    }
}

/// Take a pointer to a sub-field within a structure pointed to by a GpuWeakPointer.
#[macro_export]
macro_rules! inner_weak_ptr {
    ($gpuva:expr, $($f:tt)*) => ({
        // See inner_ptr()
        fn uninit_from<T: GpuStruct>(_: GpuWeakPointer<T>) -> core::mem::MaybeUninit<T::Raw<'static>> {
            core::mem::MaybeUninit::uninit()
        }
        let tmp = uninit_from($gpuva);
        let outer = tmp.as_ptr();
        // SAFETY: The pointer is valid and aligned, just not initialised; `addr_of` ensures that
        // we don't actually read from `outer` (which would be UB) nor create an intermediate
        // reference.
        let p: *const _ = unsafe { core::ptr::addr_of!((*outer).$($f)*) };
        let inner = p.cast::<u8>();
        // SAFETY: The two pointers are within the same allocation block.
        let off = unsafe { inner.offset_from(outer.cast::<u8>()) };
        // SAFETY: The resulting pointer is guaranteed to point to valid memory within the outer
        // object.
        unsafe { $gpuva.offset(off.try_into().unwrap(), p) }
    })
}

/// Types that implement this trait represent a GPU structure from the CPU side.
///
/// The `Raw` type represents the actual raw structure definition on the GPU side.
///
/// Types implementing [`GpuStruct`] must have fields owning any objects (or strong references
/// to them) that GPU pointers in the `Raw` structure point to. This mechanism is used to enforce
/// lifetimes.
pub(crate) trait GpuStruct: 'static {
    /// The type of the GPU-side structure definition representing the firmware struct layout.
    type Raw<'a>;
}

/// An instance of a GPU object in memory.
///
/// # Invariants
/// `raw` must point to a valid mapping of the `T::Raw` type associated with the `alloc` allocation.
/// `gpu_ptr` must be the GPU address of the same object.
pub(crate) struct GpuObject<T: GpuStruct, U: Allocation<T>> {
    raw: *mut T::Raw<'static>,
    alloc: U,
    gpu_ptr: GpuWeakPointer<T>,
    inner: KBox<T>,
}

impl<T: GpuStruct, U: Allocation<T>> GpuObject<T, U> {
    /// Create a new GpuObject given an allocator and the inner data (a type implementing
    /// GpuStruct).
    ///
    /// The caller passes a closure that constructs the `T::Raw` type given a reference to the
    /// `GpuStruct`. This is the mechanism used to enforce lifetimes.
    pub(crate) fn new(
        alloc: U,
        inner: T,
        callback: impl for<'a> FnOnce(&'a T) -> T::Raw<'a>,
    ) -> Result<Self> {
        let size = mem::size_of::<T::Raw<'static>>();
        if size > 0x1000 {
            dev_crit!(
                alloc.device().as_ref(),
                "Allocating {} of size {:#x}, with new, please use new_boxed!\n",
                core::any::type_name::<T>(),
                size
            );
        }
        if alloc.size() < size {
            return Err(ENOMEM);
        }
        let gpu_ptr = GpuWeakPointer::<T>(checked_gpu_range(alloc.gpu_ptr(), size)?, PhantomData);
        mod_dev_dbg!(
            alloc.device(),
            "Allocating {} @ {:#x}\n",
            core::any::type_name::<T>(),
            alloc.gpu_ptr()
        );
        let p = alloc
            .ptr()
            .ok_or(EINVAL)?
            .as_ptr()
            .cast::<T::Raw<'static>>();
        if !p.is_aligned() {
            return Err(EINVAL);
        }
        let inner = KBox::new(inner, GFP_KERNEL)?;
        let mut raw = callback(&inner);
        // SAFETY: `p` is guaranteed to be valid per the Allocation invariant, alignment was
        // verified above, and the type is identical to the type of `raw` other than the lifetime.
        unsafe { p.copy_from(core::ptr::from_mut(&mut raw).cast::<u8>().cast(), 1) };
        mem::forget(raw);
        Ok(Self {
            raw: p,
            gpu_ptr,
            alloc,
            inner,
        })
    }

    /// Create a new GpuObject given an allocator and the boxed inner data (a type implementing
    /// GpuStruct).
    ///
    /// The caller passes a closure that initializes the `T::Raw` type given a reference to the
    /// `GpuStruct` and a `MaybeUninit<T::Raw>`. This is intended to be used with the place!()
    /// macro to avoid constructing the whole `T::Raw` object on the stack.
    pub(crate) fn new_boxed(
        alloc: U,
        inner: KBox<T>,
        callback: impl for<'a> FnOnce(
            &'a T,
            &'a mut MaybeUninit<T::Raw<'a>>,
        ) -> Result<&'a mut T::Raw<'a>>,
    ) -> Result<Self> {
        let size = mem::size_of::<T::Raw<'static>>();
        if alloc.size() < size {
            return Err(ENOMEM);
        }
        let gpu_ptr = GpuWeakPointer::<T>(checked_gpu_range(alloc.gpu_ptr(), size)?, PhantomData);
        mod_dev_dbg!(
            alloc.device(),
            "Allocating {} @ {:#x}\n",
            core::any::type_name::<T>(),
            alloc.gpu_ptr()
        );
        let p = alloc
            .ptr()
            .ok_or(EINVAL)?
            .as_ptr()
            .cast::<MaybeUninit<T::Raw<'_>>>();
        if !p.is_aligned() {
            return Err(EINVAL);
        }
        // SAFETY: `p` is valid per the Allocation invariant and aligned above.
        let raw = callback(&inner, unsafe { &mut *p })?;
        if !core::ptr::eq(p.cast::<T::Raw<'_>>(), raw) {
            dev_err!(
                alloc.device().as_ref(),
                "Allocation callback returned a mismatched reference ({})\n",
                core::any::type_name::<T>(),
            );
            return Err(EINVAL);
        }
        Ok(Self {
            raw: p.cast::<u8>().cast::<T::Raw<'static>>(),
            gpu_ptr,
            alloc,
            inner,
        })
    }

    /// Create a new GpuObject given an allocator and the inner data (a type implementing
    /// GpuStruct).
    ///
    /// The caller passes a closure that initializes the `T::Raw` type given a reference to the
    /// `GpuStruct` and a `MaybeUninit<T::Raw>`. This is intended to be used with the place!()
    /// macro to avoid constructing the whole `T::Raw` object on the stack.
    pub(crate) fn new_inplace(
        alloc: U,
        inner: T,
        callback: impl for<'a> FnOnce(
            &'a T,
            &'a mut MaybeUninit<T::Raw<'a>>,
        ) -> Result<&'a mut T::Raw<'a>>,
    ) -> Result<Self> {
        GpuObject::<T, U>::new_boxed(alloc, KBox::new(inner, GFP_KERNEL)?, callback)
    }

    /// Create a new GpuObject given an allocator and the boxed inner data (a type implementing
    /// GpuStruct).
    ///
    /// The caller passes a closure that initializes the `T::Raw` type given a reference to the
    /// `GpuStruct` and a `MaybeUninit<T::Raw>`. This is intended to be used with the place!()
    /// macro to avoid constructing the whole `T::Raw` object on the stack.
    pub(crate) fn new_init_prealloc<'a, I: Init<T, E>, R: PinInit<T::Raw<'a>, F>, E, F>(
        alloc: U,
        inner_init: impl FnOnce(GpuWeakPointer<T>) -> I,
        raw_init: impl FnOnce(&'a T, GpuWeakPointer<T>) -> R,
    ) -> Result<Self>
    where
        kernel::error::Error: core::convert::From<E>,
        kernel::error::Error: core::convert::From<F>,
    {
        let size = mem::size_of::<T::Raw<'static>>();
        if alloc.size() < size {
            return Err(ENOMEM);
        }
        let gpu_ptr = GpuWeakPointer::<T>(checked_gpu_range(alloc.gpu_ptr(), size)?, PhantomData);
        mod_dev_dbg!(
            alloc.device(),
            "Allocating {} @ {:#x}\n",
            core::any::type_name::<T>(),
            alloc.gpu_ptr()
        );
        let inner = inner_init(gpu_ptr);
        let p = alloc.ptr().ok_or(EINVAL)?.as_ptr().cast::<T::Raw<'_>>();
        if !p.is_aligned() {
            return Err(EINVAL);
        }
        let ret = Self {
            raw: p.cast::<u8>().cast::<T::Raw<'static>>(),
            gpu_ptr,
            alloc,
            inner: KBox::init(inner, GFP_KERNEL)?,
        };
        let q = core::ptr::from_ref::<T>(&*ret.inner);
        // SAFETY: `p` is guaranteed to be valid per the Allocation invariant.
        unsafe { pin_init::raw_try_init(p, raw_init(&*q, gpu_ptr)) }?;
        Ok(ret)
    }

    /// Returns the GPU VA of this object (as a raw [`NonZeroU64`])
    pub(crate) fn gpu_va(&self) -> NonZeroU64 {
        self.gpu_ptr.0
    }

    /// Returns a strong GPU pointer to this object, with a lifetime.
    pub(crate) fn gpu_pointer(&self) -> GpuPointer<'_, T> {
        GpuPointer(self.gpu_ptr.0, PhantomData)
    }

    /// Returns a weak GPU pointer to this object, with no lifetime.
    pub(crate) fn weak_pointer(&self) -> GpuWeakPointer<T> {
        GpuWeakPointer(self.gpu_ptr.0, PhantomData)
    }

    /// Perform a mutation to the inner `Raw` data given a user-supplied callback.
    ///
    /// The callback gets a mutable reference to the `GpuStruct` type.
    pub(crate) fn with_mut<RetVal>(
        &mut self,
        callback: impl for<'a> FnOnce(&'a mut <T as GpuStruct>::Raw<'a>, &'a mut T) -> RetVal,
    ) -> RetVal {
        // SAFETY: `self.raw` is valid per the type invariant, and the second half is just
        // converting lifetimes.
        unsafe { callback(&mut *self.raw, &mut *core::ptr::from_mut(&mut *self.inner)) }
    }

    /// Mutate the raw firmware structure through a shared `GpuObject` reference.
    ///
    /// # Safety
    ///
    /// No other CPU reference to `self.raw` may be live, and no device or firmware may access
    /// this object concurrently.
    pub(crate) unsafe fn with_raw_mut<RetVal>(
        &self,
        callback: impl for<'a> FnOnce(&'a mut <T as GpuStruct>::Raw<'a>, &'a T) -> RetVal,
    ) -> RetVal {
        // SAFETY: `self.raw` is valid per the type invariant; caller guarantees exclusive access.
        unsafe { callback(&mut *self.raw, &*core::ptr::from_ref(&*self.inner)) }
    }

    /// Re-initialize the raw firmware structure in place using `raw_init`.
    ///
    /// # Safety
    ///
    /// No other CPU reference to `self.raw` may be live, no device or firmware may access this
    /// object concurrently, and `T::Raw` must not require dropping its previous contents.
    pub(crate) unsafe fn reinit_raw<'a, R: PinInit<T::Raw<'a>, E>, E>(
        &'a self,
        raw_init: impl FnOnce(&'a T, GpuWeakPointer<T>) -> R,
    ) -> Result
    where
        kernel::error::Error: core::convert::From<E>,
    {
        let p = self.raw.cast::<T::Raw<'a>>();
        // SAFETY: `self.raw` is valid per the type invariant; caller guarantees exclusive access.
        unsafe { pin_init::raw_try_init(p, raw_init(&*self.inner, self.gpu_ptr)) }?;
        Ok(())
    }

    /// Access the inner `Raw` data given a user-supplied callback.
    ///
    /// The callback gets a reference to the `GpuStruct` type.
    pub(crate) fn with<RetVal>(
        &self,
        callback: impl for<'a> FnOnce(&'a <T as GpuStruct>::Raw<'a>, &'a T) -> RetVal,
    ) -> RetVal {
        // SAFETY: `self.raw` is valid per the type invariant, and the second half is just
        // converting lifetimes.
        unsafe { callback(&*self.raw, &*core::ptr::from_ref(&*self.inner)) }
    }
}

impl<T: GpuStruct, U: Allocation<T>> Deref for GpuObject<T, U> {
    type Target = T;

    fn deref(&self) -> &Self::Target {
        &self.inner
    }
}

impl<T: GpuStruct, U: Allocation<T>> DerefMut for GpuObject<T, U> {
    fn deref_mut(&mut self) -> &mut Self::Target {
        &mut self.inner
    }
}

impl<T: GpuStruct + Debug, U: Allocation<T>> Debug for GpuObject<T, U>
where
    <T as GpuStruct>::Raw<'static>: Debug,
{
    fn fmt(&self, f: &mut Formatter<'_>) -> fmt::Result {
        f.debug_struct(core::any::type_name::<T>())
            // SAFETY: `self.raw` is valid per the type invariant.
            .field("raw", &format_args!("{:#X?}", unsafe { &*self.raw }))
            .field("inner", &format_args!("{:#X?}", self.inner))
            .field("alloc", &format_args!("{:?}", self.alloc))
            .finish()
    }
}

impl<T: GpuStruct + Default, U: Allocation<T>> GpuObject<T, U>
where
    for<'a> <T as GpuStruct>::Raw<'a>: Default + Zeroable,
{
    /// Create a new GpuObject with default data. `T` must implement `Default` and `T::Raw` must
    /// implement `Zeroable`, since the GPU-side memory is initialized by zeroing.
    pub(crate) fn new_default(alloc: U) -> Result<Self> {
        GpuObject::<T, U>::new_inplace(alloc, Default::default(), |_inner, raw| {
            // SAFETY: `raw` is valid here, and `T::Raw` implements `Zeroable`.
            Ok(unsafe {
                ptr::write_bytes(raw, 0, 1);
                (*raw).assume_init_mut()
            })
        })
    }
}

impl<T: GpuStruct, U: Allocation<T>> Drop for GpuObject<T, U> {
    fn drop(&mut self) {
        mod_dev_dbg!(
            self.alloc.device(),
            "Dropping {} @ {:?}\n",
            core::any::type_name::<T>(),
            self.gpu_pointer()
        );
    }
}

// SAFETY: GpuObjects are Send when both the GpuStruct and backing Allocation are Send.
unsafe impl<T: GpuStruct + Send, U: Allocation<T> + Send> Send for GpuObject<T, U> {}
// SAFETY: GpuObjects are Sync when both the GpuStruct and backing Allocation are Sync.
unsafe impl<T: GpuStruct + Sync, U: Allocation<T> + Sync> Sync for GpuObject<T, U> {}

/// Trait used to erase the type of a GpuObject, used when we need to keep a list of heterogenous
/// objects around.
pub(crate) trait OpaqueGpuObject: Send + Sync {
    fn gpu_va(&self) -> NonZeroU64;
}

impl<T: GpuStruct + Sync + Send, U: Allocation<T> + Send + Sync> OpaqueGpuObject
    for GpuObject<T, U>
{
    fn gpu_va(&self) -> NonZeroU64 {
        Self::gpu_va(self)
    }
}

/// An array of raw GPU objects that is only accessible to the GPU (no CPU-side mapping required).
///
/// This must necessarily be uninitialized as far as the GPU is concerned, so it cannot be used
/// when initialization is required.
///
/// # Invariants
///
/// `alloc` is valid and at least as large as `len` times the size of one `T`.
/// `gpu_ptr` is valid and points to the allocation start.
pub(crate) struct GpuOnlyArray<T, U: Allocation<T>> {
    len: usize,
    alloc: U,
    gpu_ptr: NonZeroU64,
    _p: PhantomData<T>,
}

impl<T, U: Allocation<T>> GpuOnlyArray<T, U> {
    /// Allocate a new GPU-only array with the given length.
    pub(crate) fn new(alloc: U, count: usize) -> Result<GpuOnlyArray<T, U>> {
        let bytes = count.checked_mul(mem::size_of::<T>()).ok_or(EINVAL)?;
        let gpu_ptr = checked_gpu_range(alloc.gpu_ptr(), bytes)?;
        if alloc.size() < bytes {
            return Err(ENOMEM);
        }
        Ok(Self {
            len: count,
            alloc,
            gpu_ptr,
            _p: PhantomData,
        })
    }

    /// Returns the GPU VA of this arraw (as a raw [`NonZeroU64`])
    pub(crate) fn gpu_va(&self) -> NonZeroU64 {
        self.gpu_ptr
    }

    /// Returns a strong GPU pointer to this array, with a lifetime.
    pub(crate) fn gpu_pointer(&self) -> GpuPointer<'_, &'_ [T]> {
        GpuPointer(self.gpu_ptr, PhantomData)
    }

    /// Returns a weak GPU pointer to this array, with no lifetime.
    pub(crate) fn weak_pointer(&self) -> GpuWeakPointer<[T]> {
        GpuWeakPointer(self.gpu_ptr, PhantomData)
    }

    /// Returns a pointer to an offset within the array (as a subslice).
    pub(crate) fn gpu_offset_pointer(&self, offset: usize) -> GpuPointer<'_, &'_ [T]> {
        if offset > self.len {
            panic!("Index {} out of bounds (len: {})", offset, self.len);
        }
        let byte_off = offset
            .checked_mul(mem::size_of::<T>())
            .expect("GPU array offset overflow");
        let addr = self
            .gpu_ptr
            .get()
            .checked_add(byte_off as u64)
            .and_then(NonZeroU64::new)
            .expect("GPU array pointer overflow");
        GpuPointer(addr, PhantomData)
    }

    /* Not used yet
    /// Returns a weak pointer to an offset within the array (as a subslice).
    pub(crate) fn weak_offset_pointer(&self, offset: usize) -> GpuWeakPointer<[T]> {
        if offset > self.len {
            panic!("Index {} out of bounds (len: {})", offset, self.len);
        }
        GpuWeakPointer(
            NonZeroU64::new(self.gpu_ptr.get() + (offset * mem::size_of::<T>()) as u64).unwrap(),
            PhantomData,
        )
    }

    /// Returns a pointer to an element within the array.
    pub(crate) fn gpu_item_pointer(&self, index: usize) -> GpuPointer<'_, &'_ T> {
        if index >= self.len {
            panic!("Index {} out of bounds (len: {})", index, self.len);
        }
        GpuPointer(
            NonZeroU64::new(self.gpu_ptr.get() + (index * mem::size_of::<T>()) as u64).unwrap(),
            PhantomData,
        )
    }
    */

    /// Returns a weak pointer to an element within the array.
    pub(crate) fn weak_item_pointer(&self, index: usize) -> GpuWeakPointer<T> {
        if index >= self.len {
            panic!("Index {} out of bounds (len: {})", index, self.len);
        }
        let byte_off = index
            .checked_mul(mem::size_of::<T>())
            .expect("GPU array index overflow");
        let addr = self
            .gpu_ptr
            .get()
            .checked_add(byte_off as u64)
            .and_then(NonZeroU64::new)
            .expect("GPU array weak pointer overflow");
        GpuWeakPointer(addr, PhantomData)
    }

    /// Returns the length of the array.
    pub(crate) fn len(&self) -> usize {
        self.len
    }
}

impl<T: Debug, U: Allocation<T>> Debug for GpuOnlyArray<T, U> {
    fn fmt(&self, f: &mut Formatter<'_>) -> fmt::Result {
        f.debug_struct(core::any::type_name::<T>())
            .field("len", &format_args!("{:#X?}", self.len()))
            .finish()
    }
}

impl<T, U: Allocation<T>> Drop for GpuOnlyArray<T, U> {
    fn drop(&mut self) {
        mod_dev_dbg!(
            self.alloc.device(),
            "Dropping {} @ {:?}\n",
            core::any::type_name::<T>(),
            self.gpu_pointer()
        );
    }
}

/// An array of raw GPU objects that is also CPU-accessible.
///
/// # Invariants
///
/// `raw` is valid and points to the CPU-side view of the array (which must have one).
pub(crate) struct GpuArray<T, U: Allocation<T>> {
    raw: *mut T,
    array: GpuOnlyArray<T, U>,
}

impl<T: Default, U: Allocation<T>> GpuArray<T, U> {
    /// Allocate a new GPU array, initializing each element to its default.
    pub(crate) fn empty(alloc: U, count: usize) -> Result<GpuArray<T, U>> {
        let bytes = count.checked_mul(mem::size_of::<T>()).ok_or(EINVAL)?;
        if bytes > isize::MAX as usize {
            return Err(EINVAL);
        }
        let p = alloc.ptr().ok_or(EINVAL)?.as_ptr();
        if !p.is_aligned() {
            return Err(EINVAL);
        }
        let inner = GpuOnlyArray::new(alloc, count)?;
        let mut pi = p;
        for _i in 0..count {
            // SAFETY: `pi` is valid per the Allocation type invariant, `bytes <= isize::MAX`,
            // and GpuOnlyArray guarantees that it can never iterate beyond the buffer length.
            unsafe {
                pi.write(Default::default());
                pi = pi.add(1);
            }
        }
        Ok(Self {
            raw: p,
            array: inner,
        })
    }
}

impl<T, U: Allocation<T>> GpuArray<T, U> {
    /// Get a slice view of the array contents.
    pub(crate) fn as_slice(&self) -> &[T] {
        // SAFETY: self.raw / self.len are valid per the type invariant
        unsafe { slice::from_raw_parts(self.raw, self.len) }
    }

    /// Get a mutable slice view of the array contents.
    pub(crate) fn as_mut_slice(&mut self) -> &mut [T] {
        // SAFETY: self.raw / self.len are valid per the type invariant
        unsafe { slice::from_raw_parts_mut(self.raw, self.len) }
    }
}

impl<U: Allocation<u8>> GpuArray<u8, U> {
    /// Zeroes the entire array through the raw CPU mapping.
    ///
    /// # Safety
    ///
    /// No CPU reference into the array may be live, and no device or firmware may access it
    /// concurrently.
    pub(crate) unsafe fn zero_all(&self) {
        // SAFETY: `self.raw` is valid for `self.len` bytes per the type invariant; caller
        // guarantees exclusive access.
        unsafe { ptr::write_bytes(self.raw, 0, self.len) };
    }
}

#[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
impl<U: Allocation<u8>> GpuArray<u8, U> {
    /// Aligned index in a shared firmware ring, accessed without borrowing its payload.
    pub(crate) fn shared_index(&self, offset: usize) -> Result<&core::sync::atomic::AtomicU32> {
        if offset.checked_add(4).is_none_or(|end| end > self.len) {
            return Err(EINVAL);
        }
        let ptr = self.raw.wrapping_add(offset).cast::<u32>();
        if !ptr.is_aligned() {
            return Err(EINVAL);
        }
        // SAFETY: bounds and alignment checked; the shared ring ABI accesses
        // this word only in aligned 32-bit transactions while the ring is live.
        Ok(unsafe { core::sync::atomic::AtomicU32::from_ptr(ptr) })
    }

    /// Zeroes the first `bytes` through the raw CPU mapping, without creating a Rust reference
    /// to the payload, and cleans them to the point of coherency for the GPU.
    ///
    /// # Safety
    ///
    /// No CPU reference into the range may be live, and no device may access it during the call.
    pub(crate) unsafe fn zero_prefix(&self, bytes: usize) -> Result {
        if bytes > self.len {
            return Err(ERANGE);
        }
        // SAFETY: `raw` is valid for `len` bytes (type invariant) and `bytes <= len`; the caller
        // guarantees that nothing else accesses the range meanwhile.
        unsafe { core::ptr::write_bytes(self.raw, 0, bytes) };
        crate::pgtable::clean_poc(self.raw.cast_const(), bytes);
        crate::pgtable::poc_barrier();
        Ok(())
    }
}

impl<T, U: Allocation<T>> Deref for GpuArray<T, U> {
    type Target = GpuOnlyArray<T, U>;

    fn deref(&self) -> &GpuOnlyArray<T, U> {
        &self.array
    }
}

impl<T, U: Allocation<T>> Index<usize> for GpuArray<T, U> {
    type Output = T;

    fn index(&self, index: usize) -> &T {
        if index >= self.len {
            panic!("Index {} out of bounds (len: {})", index, self.len);
        }
        // SAFETY: This is bounds checked above
        unsafe { &*(self.raw.add(index)) }
    }
}

impl<T, U: Allocation<T>> IndexMut<usize> for GpuArray<T, U> {
    fn index_mut(&mut self, index: usize) -> &mut T {
        if index >= self.len {
            panic!("Index {} out of bounds (len: {})", index, self.len);
        }
        // SAFETY: This is bounds checked above
        unsafe { &mut *(self.raw.add(index)) }
    }
}

// SAFETY: GpuArray is Send when both the element type and backing Allocation are Send.
unsafe impl<T: Send, U: Allocation<T> + Send> Send for GpuArray<T, U> {}
// SAFETY: GpuArray is Sync when both the element type and backing Allocation are Sync.
unsafe impl<T: Sync, U: Allocation<T> + Sync> Sync for GpuArray<T, U> {}

impl<T: Debug, U: Allocation<T>> Debug for GpuArray<T, U> {
    fn fmt(&self, f: &mut Formatter<'_>) -> fmt::Result {
        f.debug_struct(core::any::type_name::<T>())
            .field("array", &format_args!("{:#X?}", self.as_slice()))
            .finish()
    }
}

#[kunit_tests(asahi_object)]
mod tests {
    use super::*;
    use crate::driver::AsahiDevice;
    use core::ptr::NonNull;

    struct TestAlloc<T> {
        ptr: Option<NonNull<T>>,
        gpu_ptr: u64,
        size: usize,
    }

    impl<T> fmt::Debug for TestAlloc<T> {
        fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
            f.debug_struct("TestAlloc")
                .field("gpu_ptr", &self.gpu_ptr)
                .field("size", &self.size)
                .finish()
        }
    }

    // SAFETY: TestAlloc is only used synchronously inside single-threaded KUnit cases.
    unsafe impl<T> Send for TestAlloc<T> {}
    // SAFETY: TestAlloc is only used synchronously inside single-threaded KUnit cases.
    unsafe impl<T> Sync for TestAlloc<T> {}

    impl<T> Allocation<T> for TestAlloc<T> {
        fn ptr(&self) -> Option<NonNull<T>> {
            self.ptr
        }

        fn gpu_ptr(&self) -> u64 {
            self.gpu_ptr
        }

        fn size(&self) -> usize {
            self.size
        }

        fn device(&self) -> &AsahiDevice {
            unreachable!("debug logging is disabled in KUnit")
        }
    }

    struct DummyObj;

    #[repr(C, align(8))]
    #[derive(Default)]
    struct DummyRaw {
        a: u64,
        b: u64,
    }

    impl GpuStruct for DummyObj {
        type Raw<'a> = DummyRaw;
    }

    #[test]
    fn gpu_pointer_addr_rejects_zero_iova_and_overflow() {
        assert_eq!(gpu_pointer_addr(0, 0x1000, 0, 8), Err(EINVAL));
        assert_eq!(gpu_pointer_addr(u64::MAX, 0x1000, 1, 8), Err(EINVAL));
        assert_eq!(gpu_pointer_addr(0x1000, 0x1000, usize::MAX, 8), Err(EINVAL));
        assert_eq!(gpu_pointer_addr(0x1000, 16, 12, 8), Err(ERANGE));
        assert_eq!(
            gpu_pointer_addr(0x1000, 16, 8, 8).map(NonZeroU64::get),
            Ok(0x1008)
        );
    }

    #[test]
    fn gpu_only_array_rejects_size_mul_overflow_and_zero_gpu_ptr() {
        let alloc = TestAlloc::<u64> {
            ptr: None,
            gpu_ptr: 0x1000,
            size: 64,
        };
        let wrap_count = (usize::MAX / mem::size_of::<u64>()) + 1;
        assert!(matches!(
            GpuOnlyArray::<u64, _>::new(alloc, wrap_count),
            Err(EINVAL)
        ));

        let zero_va = TestAlloc::<u64> {
            ptr: None,
            gpu_ptr: 0,
            size: 64,
        };
        assert!(matches!(GpuOnlyArray::<u64, _>::new(zero_va, 4), Err(EINVAL)));

        let ok_alloc = TestAlloc::<u64> {
            ptr: None,
            gpu_ptr: 0x2000,
            size: 64,
        };
        let arr = GpuOnlyArray::<u64, _>::new(ok_alloc, 4).unwrap();
        assert_eq!(u64::from(arr.gpu_offset_pointer(2)), 0x2010);
        assert_eq!(u64::from(arr.weak_item_pointer(3)), 0x2018);
    }

    #[test]
    fn gpu_object_and_array_reject_unaligned_pointers() {
        let mut backing = [0u64; 8];
        let base = backing.as_mut_ptr().cast::<u8>();
        // SAFETY: `backing` is 64 bytes; base + 1 is in-bounds and intentionally misaligned.
        let unaligned_u8 = unsafe { base.add(1) };

        let alloc_arr = TestAlloc::<u64> {
            ptr: NonNull::new(unaligned_u8.cast::<u64>()),
            gpu_ptr: 0x3000,
            size: 32,
        };
        assert!(matches!(GpuArray::<u64, _>::empty(alloc_arr, 2), Err(EINVAL)));

        let alloc_obj = TestAlloc::<DummyObj> {
            ptr: NonNull::new(unaligned_u8.cast::<DummyObj>()),
            gpu_ptr: 0x4000,
            size: 32,
        };
        let mut cb_called = false;
        let res = GpuObject::new(alloc_obj, DummyObj, |_| {
            cb_called = true;
            DummyRaw { a: 1, b: 2 }
        });
        assert!(matches!(res, Err(EINVAL)));
        assert!(!cb_called);

        let alloc_boxed = TestAlloc::<DummyObj> {
            ptr: NonNull::new(unaligned_u8.cast::<DummyObj>()),
            gpu_ptr: 0x5000,
            size: 32,
        };
        let inner = KBox::new(DummyObj, GFP_KERNEL).unwrap();
        let res_boxed = GpuObject::new_boxed(alloc_boxed, inner, |_, slot| {
            Ok(slot.write(DummyRaw { a: 3, b: 4 }))
        });
        assert!(matches!(res_boxed, Err(EINVAL)));

        let alloc_pre = TestAlloc::<DummyObj> {
            ptr: NonNull::new(unaligned_u8.cast::<DummyObj>()),
            gpu_ptr: 0x6000,
            size: 32,
        };
        let res_pre: Result<GpuObject<DummyObj, _>> =
            GpuObject::new_init_prealloc(alloc_pre, |_| DummyObj, |_, _| DummyRaw { a: 5, b: 6 });
        assert!(matches!(res_pre, Err(EINVAL)));

        // Aligned allocation succeeds and writes cleanly.
        let aligned_alloc = TestAlloc::<DummyObj> {
            ptr: NonNull::new(base.cast::<DummyObj>()),
            gpu_ptr: 0x7000,
            size: 32,
        };
        let obj = GpuObject::new(aligned_alloc, DummyObj, |_| DummyRaw {
            a: 0x11,
            b: 0x22,
        })
        .unwrap();
        assert_eq!(obj.gpu_va().get(), 0x7000);
        drop(obj);
        assert_eq!(backing[0], 0x11);
        assert_eq!(backing[1], 0x22);
    }

    #[test]
    fn gpu_object_and_array_send_sync_require_allocation_bounds() {
        fn assert_send_sync<X: Send + Sync>() {}
        assert_send_sync::<GpuObject<DummyObj, TestAlloc<DummyObj>>>();
        assert_send_sync::<GpuArray<u64, TestAlloc<u64>>>();
    }

    #[test]
    fn gpu_va_end_overflow_rejected_at_construction() {
        // End-of-object VA wraparound is rejected in gpu_pointer_addr(), while
        // ERANGE precedence for end > map_size is preserved.
        assert_eq!(gpu_pointer_addr(u64::MAX - 7, 16, 0, 8), Err(EINVAL));
        assert_eq!(gpu_pointer_addr(u64::MAX - 7, 4, 0, 8), Err(ERANGE));
        assert_eq!(
            gpu_pointer_addr(u64::MAX - 8, 8, 0, 8).map(NonZeroU64::get),
            Ok(u64::MAX - 8)
        );

        // GpuOnlyArray::new rejects wrapping VA end and permits exact top-of-space
        // without panicking in gpu_offset_pointer(len) or weak_item_pointer().
        let wrap_arr = TestAlloc::<u64> {
            ptr: None,
            gpu_ptr: u64::MAX - 15,
            size: 16,
        };
        assert!(matches!(
            GpuOnlyArray::<u64, _>::new(wrap_arr, 2),
            Err(EINVAL)
        ));

        let top_arr = TestAlloc::<u64> {
            ptr: None,
            gpu_ptr: u64::MAX - 16,
            size: 16,
        };
        let arr = GpuOnlyArray::<u64, _>::new(top_arr, 2).unwrap();
        assert_eq!(u64::from(arr.gpu_offset_pointer(2)), u64::MAX);
        assert_eq!(u64::from(arr.weak_item_pointer(1)), u64::MAX - 8);

        // GpuObject::{new, new_boxed, new_init_prealloc} reject wrapping VA end
        // before running initialization callbacks.
        let mut backing = [0u64; 4];
        let base = backing.as_mut_ptr().cast::<DummyObj>();
        let wrap_va = u64::MAX - (mem::size_of::<DummyRaw>() as u64) + 1;

        let mut cb_called = false;
        let res_new = GpuObject::new(
            TestAlloc::<DummyObj> {
                ptr: NonNull::new(base),
                gpu_ptr: wrap_va,
                size: 32,
            },
            DummyObj,
            |_| {
                cb_called = true;
                DummyRaw { a: 1, b: 2 }
            },
        );
        assert!(matches!(res_new, Err(EINVAL)));
        assert!(!cb_called);

        let inner = KBox::new(DummyObj, GFP_KERNEL).unwrap();
        let res_boxed = GpuObject::new_boxed(
            TestAlloc::<DummyObj> {
                ptr: NonNull::new(base),
                gpu_ptr: wrap_va,
                size: 32,
            },
            inner,
            |_, slot| Ok(slot.write(DummyRaw { a: 3, b: 4 })),
        );
        assert!(matches!(res_boxed, Err(EINVAL)));

        let res_pre: Result<GpuObject<DummyObj, _>> = GpuObject::new_init_prealloc(
            TestAlloc::<DummyObj> {
                ptr: NonNull::new(base),
                gpu_ptr: wrap_va,
                size: 32,
            },
            |_| DummyObj,
            |_, _| DummyRaw { a: 5, b: 6 },
        );
        assert!(matches!(res_pre, Err(EINVAL)));

        // Valid top-of-space GpuObject succeeds and inner_ptr! does not overflow.
        let top_va = u64::MAX - (mem::size_of::<DummyRaw>() as u64);
        let obj = GpuObject::new(
            TestAlloc::<DummyObj> {
                ptr: NonNull::new(base),
                gpu_ptr: top_va,
                size: 32,
            },
            DummyObj,
            |_| DummyRaw { a: 0xaa, b: 0xbb },
        )
        .unwrap();
        assert_eq!(obj.gpu_va().get(), top_va);
        assert_eq!(u64::from(crate::inner_ptr!(obj.gpu_pointer(), b)), top_va + 8);
    }

    #[test]
    fn gpu_array_empty_rejects_over_isize_max_bytes() {
        let mut backing = [0x55u64; 4];
        let u64_over = (isize::MAX as usize / mem::size_of::<u64>()) + 1;
        let alloc_u64 = TestAlloc::<u64> {
            ptr: NonNull::new(backing.as_mut_ptr()),
            gpu_ptr: 0x1000,
            size: usize::MAX,
        };
        assert!(matches!(
            GpuArray::<u64, _>::empty(alloc_u64, u64_over),
            Err(EINVAL)
        ));
        assert!(backing.iter().all(|&v| v == 0x55));

        let mut byte_backing = [0x77u8; 8];
        let alloc_u8 = TestAlloc::<u8> {
            ptr: NonNull::new(byte_backing.as_mut_ptr()),
            gpu_ptr: 0x2000,
            size: usize::MAX,
        };
        assert!(matches!(
            GpuArray::<u8, _>::empty(alloc_u8, (isize::MAX as usize) + 1),
            Err(EINVAL)
        ));
        assert!(byte_backing.iter().all(|&v| v == 0x77));
    }
}
