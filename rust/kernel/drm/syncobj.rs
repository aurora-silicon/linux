// SPDX-License-Identifier: GPL-2.0 OR MIT

//! DRM Sync Objects
//!
//! C header: [`include/drm/drm_syncobj.h`](srctree/include/drm/drm_syncobj.h)

use crate::{bindings, dma_fence::*, drm, error::Result, prelude::*};

/// A DRM Sync Object.
///
/// # Invariants
///
/// * `self.ptr` is a valid pointer to a `struct drm_syncobj` and `Self` owns a reference to it.
pub struct SyncObj {
    ptr: *mut bindings::drm_syncobj,
}

impl SyncObj {
    /// Borrows the raw sync object for synchronous calls into DRM helpers.
    ///
    /// The caller must not release the owned reference or retain this pointer
    /// beyond the lifetime of `self` without taking another reference.
    #[inline(always)]
    pub fn as_raw(&self) -> *mut bindings::drm_syncobj {
        self.ptr
    }

    /// Creates an empty sync object for KUnit tests.
    #[cfg(CONFIG_KUNIT = "y")]
    pub fn new_kunit() -> Result<SyncObj> {
        let mut ptr = core::ptr::null_mut();
        // SAFETY: `ptr` is valid for writing the created `struct drm_syncobj *`. Flags `0` and a
        // null fence create an empty sync object with reference count 1 owned by the caller.
        let ret = unsafe { bindings::drm_syncobj_create(&mut ptr, 0, core::ptr::null_mut()) };
        if ret != 0 {
            Err(Error::from_errno(ret))
        } else {
            // INVARIANT: `drm_syncobj_create()` succeeded, initializing `ptr` with an owned ref.
            Ok(SyncObj { ptr })
        }
    }

    /// Looks up a sync object by its handle for a given `File`.
    pub fn lookup_handle<T: drm::file::DriverFile>(
        file: &drm::File<T>,
        handle: u32,
    ) -> Result<SyncObj> {
        // SAFETY: `file.as_raw()` is a valid open `struct drm_file` per `drm::File`'s invariants.
        // `drm_syncobj_find()` returns either NULL or a `struct drm_syncobj *` with an acquired
        // reference via `drm_syncobj_get()`.
        let ptr = unsafe { bindings::drm_syncobj_find(file.as_raw(), handle) };

        if ptr.is_null() {
            Err(ENOENT)
        } else {
            // INVARIANT: `ptr` is non-null and we own the reference taken by `drm_syncobj_find()`.
            Ok(SyncObj { ptr })
        }
    }

    /// Returns the DMA fence associated with this sync object, if any.
    pub fn fence_get(&self) -> Option<Fence> {
        // SAFETY: `self.ptr` is a valid `struct drm_syncobj` per the type invariants.
        let fence = unsafe { bindings::drm_syncobj_fence_get(self.ptr) };
        if fence.is_null() {
            None
        } else {
            // SAFETY: `fence` is non-null and `drm_syncobj_fence_get()` returned an owned
            // reference to it.
            Some(unsafe { Fence::from_raw(fence) })
        }
    }

    /// Replaces the DMA fence with a new one, or removes it if `fence` is `None`.
    pub fn replace_fence(&self, fence: Option<&Fence>) {
        // SAFETY: `self.ptr` is a valid `struct drm_syncobj` per the type invariants. When
        // `fence` is `Some`, `fence.raw()` is valid for the duration of the call and
        // `drm_syncobj_replace_fence()` acquires its own reference internally via `dma_fence_get`.
        unsafe {
            bindings::drm_syncobj_replace_fence(
                self.ptr,
                fence.map_or(core::ptr::null_mut(), |a| a.raw()),
            )
        };
    }

    /// Adds a new timeline point to the syncobj.
    pub fn add_point(&self, chain: FenceChain, fence: &Fence, point: u64) {
        // SAFETY: `self.ptr` is a valid `struct drm_syncobj` per the type invariants.
        // `chain.into_raw()` transfers ownership of the `struct dma_fence_chain` to
        // `drm_syncobj_add_point()`. `fence.raw()` is valid for the duration of the call and
        // `drm_syncobj_add_point()` acquires its own reference internally via `dma_fence_get`.
        unsafe { bindings::drm_syncobj_add_point(self.ptr, chain.into_raw(), fence.raw(), point) };
    }
}

impl Drop for SyncObj {
    fn drop(&mut self) {
        // SAFETY: `self.ptr` is valid per the type invariants and `Self` owns a reference to it.
        unsafe { bindings::drm_syncobj_put(self.ptr) };
    }
}

impl Clone for SyncObj {
    fn clone(&self) -> Self {
        // SAFETY: `self.ptr` is valid per the type invariants and `Self` owns a reference to it.
        unsafe { bindings::drm_syncobj_get(self.ptr) };
        // INVARIANT: `drm_syncobj_get()` acquired an additional reference for the clone.
        SyncObj { ptr: self.ptr }
    }
}

// SAFETY: `struct drm_syncobj` is reference-counted and all operations exposed by `SyncObj`
// synchronize access internally via `syncobj->lock` and RCU.
unsafe impl Sync for SyncObj {}
// SAFETY: `struct drm_syncobj` has no thread-affine state and may be used or dropped from any
// thread.
unsafe impl Send for SyncObj {}
