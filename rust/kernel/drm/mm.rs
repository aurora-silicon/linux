// SPDX-License-Identifier: GPL-2.0 OR MIT

//! DRM MM range allocator
//!
//! C header: [`include/drm/drm_mm.h`](srctree/include/drm/drm_mm.h)

use crate::{
    alloc::flags::*,
    bindings,
    error::{
        code::{EINVAL, EOVERFLOW},
        to_result, Result,
    },
    sync::{new_mutex, Arc, Mutex, UniqueArc},
    types::Opaque,
};

use crate::init::InPlaceInit;
use crate::prelude::KBox;

use core::{
    marker::{PhantomData, PhantomPinned},
    ops::{Deref, Range},
    pin::Pin,
};

/// Type alias representing a DRM MM node.
pub type Node<A, T> = Pin<KBox<NodeData<A, T>>>;

/// Trait which must be implemented by the inner allocator state type provided by the user.
pub trait AllocInner<T> {
    /// Notification that a node was dropped from the allocator.
    fn drop_object(&mut self, _start: u64, _size: u64, _color: usize, _object: &mut T) {}
}

impl<T> AllocInner<T> for () {}

/// Wrapper type for a `struct drm_mm` plus user AllocInner object.
///
/// # Invariants
/// The `drm_mm` struct is valid and initialized.
struct MmInner<A: AllocInner<T>, T>(Opaque<bindings::drm_mm>, A, PhantomData<T>);

/// Represents a single allocated node in the MM allocator.
///
/// # Invariants
///
/// * When `self.valid` is `true`, `self.node` is an allocated `struct drm_mm_node` linked into
///   `self.mm`, and `self` is pinned so its address does not change while linked.
pub struct NodeData<A: AllocInner<T>, T> {
    node: bindings::drm_mm_node,
    mm: Arc<Mutex<MmInner<A, T>>>,
    valid: bool,
    /// A drm_mm_node needs to be pinned because nodes reference each other in a linked list.
    _pin: PhantomPinned,
    inner: T,
}

// SAFETY: `drm_mm_node` has no thread-affine state; allocator operations (including list-link
// updates on neighboring nodes) take `self.mm`'s mutex, `node.{start,size,color}` mutations
// require exclusive `Pin<&mut Self>`, and `A: Send` + `T: Send` permit dropping `self` (and
// invoking `AllocInner::drop_object`) on another thread.
unsafe impl<A: Send + AllocInner<T>, T: Send> Send for NodeData<A, T> {}
// SAFETY: Shared `&self` access only reads `node.{start,size,color}` (mutated only under exclusive
// `Pin<&mut Self>`), locks `self.mm` (protected by `Mutex` with `A: Send`), and borrows `inner`
// (`T: Sync`).
unsafe impl<A: Send + AllocInner<T>, T: Sync> Sync for NodeData<A, T> {}

/// Available MM node insertion modes
#[repr(u32)]
pub enum InsertMode {
    /// Search for the smallest hole (within the search range) that fits the desired node.
    ///
    /// Allocates the node from the bottom of the found hole.
    Best = bindings::drm_mm_insert_mode_DRM_MM_INSERT_BEST,

    /// Search for the lowest hole (address closest to 0, within the search range) that fits the
    /// desired node.
    ///
    /// Allocates the node from the bottom of the found hole.
    Low = bindings::drm_mm_insert_mode_DRM_MM_INSERT_LOW,

    /// Search for the highest hole (address closest to U64_MAX, within the search range) that fits
    /// the desired node.
    ///
    /// Allocates the node from the top of the found hole. The specified alignment for the node is
    /// applied to the base of the node (`Node.start()`).
    High = bindings::drm_mm_insert_mode_DRM_MM_INSERT_HIGH,

    /// Search for the most recently evicted hole (within the search range) that fits the desired
    /// node. This is appropriate for use immediately after performing an eviction scan and removing
    /// the selected nodes to form a hole.
    ///
    /// Allocates the node from the bottom of the found hole.
    Evict = bindings::drm_mm_insert_mode_DRM_MM_INSERT_EVICT,
}

/// A clonable, interlocked reference to the allocator state.
///
/// This is useful to perform actions on the user-supplied `AllocInner<T>` type given just a Node,
/// without immediately taking the lock.
#[derive(Clone)]
pub struct InnerRef<A: AllocInner<T>, T>(Arc<Mutex<MmInner<A, T>>>);

impl<A: AllocInner<T>, T> InnerRef<A, T> {
    /// Operate on the user `AllocInner<T>` implementation, taking the lock.
    pub fn with<RetVal>(&self, cb: impl FnOnce(&mut A) -> RetVal) -> RetVal {
        let mut l = self.0.lock();
        cb(&mut l.1)
    }
}

impl<A: AllocInner<T>, T> NodeData<A, T> {
    /// Returns the color of the node (an opaque value)
    pub fn color(&self) -> usize {
        self.node.color as usize
    }

    /// Returns the start address of the node
    pub fn start(&self) -> u64 {
        self.node.start
    }

    /// Returns the size of the node in bytes
    pub fn size(&self) -> u64 {
        self.node.size
    }

    /// Operate on the user `AllocInner<T>` implementation associated with this node's allocator.
    pub fn with_inner<RetVal>(&self, cb: impl FnOnce(&mut A) -> RetVal) -> RetVal {
        let mut l = self.mm.lock();
        cb(&mut l.1)
    }

    /// Return a clonable, detached reference to the allocator inner data.
    pub fn alloc_ref(&self) -> InnerRef<A, T> {
        InnerRef(self.mm.clone())
    }

    /// Return a mutable reference to the inner data.
    pub fn inner_mut(self: Pin<&mut Self>) -> &mut T {
        // SAFETY: This is okay because inner is not structural
        unsafe { &mut self.get_unchecked_mut().inner }
    }
}

impl<A: AllocInner<T>, T> Deref for NodeData<A, T> {
    type Target = T;

    fn deref(&self) -> &Self::Target {
        &self.inner
    }
}

impl<T> NodeData<(), T> {
    /// Split a trailing reservation while retaining ownership of every address.
    ///
    /// This is restricted to allocators without callbacks. The caller decides
    /// whether its payload can be split; no payload or page-table state is
    /// copied. Allocation precedes mutation, and both new reservations become
    /// visible under the same allocator mutex.
    pub fn split_tail(self: Pin<&mut Self>, size: u64, inner: T) -> Result<Node<(), T>> {
        if !self.valid || size == 0 || size >= self.node.size {
            return Err(EINVAL);
        }
        let mut tail = KBox::new(
            NodeData {
                // SAFETY: The native node starts empty before reservation.
                node: unsafe { core::mem::zeroed() },
                mm: self.mm.clone(),
                valid: false,
                _pin: PhantomPinned,
                inner,
            },
            GFP_KERNEL,
        )?;
        // SAFETY: Neither pinned node nor its payload moves. Only allocator
        // bookkeeping fields are changed while holding the allocator mutex.
        let front = unsafe { self.get_unchecked_mut() };
        let guard = front.mm.lock();
        // SAFETY: The allocator is initialized and protected by guard.
        if unsafe { (*guard.0.get()).color_adjust.is_some() } {
            return Err(EINVAL);
        }
        let old_size = front.node.size;
        tail.node.start = front.node.start + old_size - size;
        tail.node.size = size;
        tail.node.color = front.node.color;
        // SAFETY: Both node allocations remain at fixed addresses. The
        // smaller front and adjacent tail partition the original reservation.
        unsafe {
            bindings::drm_mm_remove_node(&mut front.node);
            front.node.size = old_size - size;
            let first = bindings::drm_mm_reserve_node(guard.0.get(), &mut front.node);
            if first != 0 {
                front.node.size = old_size;
                assert_eq!(
                    bindings::drm_mm_reserve_node(guard.0.get(), &mut front.node),
                    0
                );
                return to_result(first).map(|_| unreachable!());
            }
            let second = bindings::drm_mm_reserve_node(guard.0.get(), &mut tail.node);
            if second != 0 {
                bindings::drm_mm_remove_node(&mut front.node);
                front.node.size = old_size;
                assert_eq!(
                    bindings::drm_mm_reserve_node(guard.0.get(), &mut front.node),
                    0
                );
                return to_result(second).map(|_| unreachable!());
            }
        }
        tail.valid = true;
        Ok(Pin::from(tail))
    }

    /// Rejoin an adjacent tail without allocation. On success the tail is
    /// detached and may only be dropped; its payload is not destroyed here.
    /// Errors leave both reservations unchanged.
    pub fn rejoin_tail(self: Pin<&mut Self>, tail: Pin<&mut Self>) -> Result {
        if !self.valid
            || !tail.valid
            || !core::ptr::eq(&*self.mm, &*tail.mm)
            || self.node.start.checked_add(self.node.size) != Some(tail.node.start)
            || self.node.color != tail.node.color
        {
            return Err(EINVAL);
        }
        let combined = self
            .node
            .size
            .checked_add(tail.node.size)
            .ok_or(EOVERFLOW)?;
        // SAFETY: Exclusive pinned access permits field mutation, not moving
        // the linked native node. The mutex excludes every other MM operation.
        let front = unsafe { self.get_unchecked_mut() };
        // SAFETY: Same as above for `tail`.
        let tail = unsafe { tail.get_unchecked_mut() };
        let guard = front.mm.lock();
        // SAFETY: The allocator remains initialized and locked.
        if unsafe { (*guard.0.get()).color_adjust.is_some() } {
            return Err(EINVAL);
        }
        let old_size = front.node.size;
        // SAFETY: The two adjacent reservations cover exactly combined bytes.
        // No other node can enter the temporary hole while the mutex is held.
        unsafe {
            bindings::drm_mm_remove_node(&mut tail.node);
            bindings::drm_mm_remove_node(&mut front.node);
            front.node.size = combined;
            let result = bindings::drm_mm_reserve_node(guard.0.get(), &mut front.node);
            if result != 0 {
                front.node.size = old_size;
                assert_eq!(
                    bindings::drm_mm_reserve_node(guard.0.get(), &mut front.node),
                    0
                );
                assert_eq!(
                    bindings::drm_mm_reserve_node(guard.0.get(), &mut tail.node),
                    0
                );
                return to_result(result);
            }
        }
        tail.valid = false;
        Ok(())
    }
}

impl<A: AllocInner<T>, T> Drop for NodeData<A, T> {
    fn drop(&mut self) {
        if self.valid {
            let mut guard = self.mm.lock();

            // Inform the user allocator that a node is being dropped.
            guard
                .1
                .drop_object(self.start(), self.size(), self.color(), &mut self.inner);
            // SAFETY: The MM lock is still taken, so we can safely remove the node.
            unsafe { bindings::drm_mm_remove_node(&mut self.node) };
        }
    }
}

/// An instance of a DRM MM range allocator.
pub struct Allocator<A: AllocInner<T>, T> {
    mm: Arc<Mutex<MmInner<A, T>>>,
    _p: PhantomData<T>,
}

impl<A: AllocInner<T>, T> Allocator<A, T> {
    /// Return the first allocator reservation intersecting an address range.
    /// Unlike a page-table walk, this includes unmapped guard space retained
    /// inside a node. The interval query and its result are protected by the
    /// allocator mutex; no probe node is inserted into the live VA space.
    pub fn first_overlap(&self, range: Range<u64>) -> Result<Option<Range<u64>>> {
        if range.start >= range.end {
            return Err(EINVAL);
        }
        let guard = self.mm.lock();
        // The DRM interval query requires both endpoints to lie inside its
        // allocator. head_node is the end sentinel; its wrapping size is the
        // negated allocator span.
        // SAFETY: `self` retains the initialized allocator and its mutex is held.
        let head = unsafe { &(*guard.0.get()).head_node };
        let allocator_start = head.start.wrapping_add(head.size);
        if range.start < allocator_start || range.end > head.start {
            return Err(EINVAL);
        }
        // SAFETY: The allocator is initialized for the lifetime of `self`.
        // Its mutex prevents node removal while the returned pointer is read.
        // drm_mm returns its end sentinel when no interval intersects.
        let node =
            unsafe { bindings::__drm_mm_interval_first(guard.0.get(), range.start, range.end - 1) };
        // SAFETY: drm_mm_interval_first returns a valid node or the allocator
        // end sentinel, both of which remain live while `guard` is held.
        let node = unsafe { node.as_ref().ok_or(EINVAL)? };
        if node.start >= range.end {
            return Ok(None);
        }
        Ok(Some(node.start..node.start.saturating_add(node.size)))
    }

    /// Create a new range allocator for the given start and size range of addresses.
    ///
    /// The user may optionally provide an inner object representing allocator state, which will
    /// be protected by the same lock. If not required, `()` can be used.
    #[track_caller]
    pub fn new(start: u64, size: u64, inner: A) -> Result<Allocator<A, T>> {
        let mm = UniqueArc::pin_init(
            new_mutex!(MmInner(Opaque::zeroed(), inner, PhantomData)),
            GFP_KERNEL,
        )?;

        // SAFETY: `mm` is uniquely owned and `self.0` was zero-initialized above as required by
        // `drm_mm_init()`, establishing `MmInner`'s initialized invariant before `mm` is shared.
        unsafe {
            bindings::drm_mm_init(mm.lock().0.get(), start, size);
        }

        Ok(Allocator {
            mm: mm.into(),
            _p: PhantomData,
        })
    }

    /// Insert a new node into the allocator of a given size.
    ///
    /// `node` is the user `T` type data to store into the node.
    pub fn insert_node(&mut self, node: T, size: u64) -> Result<Node<A, T>> {
        self.insert_node_generic(node, size, 0, 0, InsertMode::Best)
    }

    /// Insert a new node into the allocator of a given size, with configurable alignment,
    /// color, and insertion mode.
    ///
    /// `node` is the user `T` type data to store into the node.
    pub fn insert_node_generic(
        &mut self,
        node: T,
        size: u64,
        alignment: u64,
        color: usize,
        mode: InsertMode,
    ) -> Result<Node<A, T>> {
        self.insert_node_in_range(node, size, alignment, color, 0, u64::MAX, mode)
    }

    /// Insert a new node into the allocator of a given size, with configurable alignment,
    /// color, insertion mode, and sub-range to allocate from.
    ///
    /// `node` is the user `T` type data to store into the node.
    #[allow(clippy::too_many_arguments)]
    pub fn insert_node_in_range(
        &mut self,
        node: T,
        size: u64,
        alignment: u64,
        color: usize,
        start: u64,
        end: u64,
        mode: InsertMode,
    ) -> Result<Node<A, T>> {
        let mut mm_node = KBox::new(
            NodeData {
                // SAFETY: This C struct should be zero-initialized.
                node: unsafe { core::mem::zeroed() },
                valid: false,
                inner: node,
                mm: self.mm.clone(),
                _pin: PhantomPinned,
            },
            GFP_KERNEL,
        )?;

        let guard = self.mm.lock();
        // SAFETY: We hold the lock and all pointers are valid.
        to_result(unsafe {
            bindings::drm_mm_insert_node_in_range(
                guard.0.get(),
                &mut mm_node.node,
                size,
                alignment,
                color,
                start,
                end,
                mode as u32,
            )
        })?;

        mm_node.valid = true;

        Ok(Pin::from(mm_node))
    }

    /// Insert a node into the allocator at a fixed start address.
    ///
    /// `node` is the user `T` type data to store into the node.
    pub fn reserve_node(
        &mut self,
        node: T,
        start: u64,
        size: u64,
        color: usize,
    ) -> Result<Node<A, T>> {
        let mut mm_node = KBox::new(
            NodeData {
                // SAFETY: This C struct should be zero-initialized.
                node: unsafe { core::mem::zeroed() },
                valid: false,
                inner: node,
                mm: self.mm.clone(),
                _pin: PhantomPinned,
            },
            GFP_KERNEL,
        )?;

        mm_node.node.start = start;
        mm_node.node.size = size;
        mm_node.node.color = color as crate::ffi::c_ulong;

        let guard = self.mm.lock();
        // SAFETY: We hold the lock and all pointers are valid.
        to_result(unsafe { bindings::drm_mm_reserve_node(guard.0.get(), &mut mm_node.node) })?;

        mm_node.valid = true;

        Ok(Pin::from(mm_node))
    }

    /// Operate on the inner user type `A`, taking the allocator lock
    pub fn with_inner<RetVal>(&self, cb: impl FnOnce(&mut A) -> RetVal) -> RetVal {
        let mut guard = self.mm.lock();
        cb(&mut guard.1)
    }
}

impl<A: AllocInner<T>, T> Drop for MmInner<A, T> {
    fn drop(&mut self) {
        // SAFETY: If the MmInner is dropped then all nodes are gone (since they hold references),
        // so it is safe to tear down the allocator.
        unsafe {
            bindings::drm_mm_takedown(self.0.get());
        }
    }
}

// SAFETY: `struct drm_mm` has no thread-affine state, `MmInner` owns no `T` values directly, and
// `A: Send` permits moving and dropping the inner allocator state on another thread.
unsafe impl<A: Send + AllocInner<T>, T> Send for MmInner<A, T> {}
