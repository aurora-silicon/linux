// SPDX-License-Identifier: GPL-2.0 OR MIT

//! DRM MM range allocator
//!
//! C header: [`include/drm/drm_mm.h`](../../../../include/drm/drm_mm.h)

use crate::{
    alloc::flags::*,
    bindings,
    error::{code::{EBUSY, EINVAL, EOVERFLOW}, to_result, Result},
    sync::{new_mutex, Arc, Mutex, MutexGuard, UniqueArc},
    types::Opaque,
};

use crate::init::InPlaceInit;
use crate::prelude::{KBox, KVec};

use core::{
    cell::RefCell,
    marker::{PhantomData, PhantomPinned},
    ops::{Deref, Range},
    pin::Pin,
    ptr::NonNull,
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

/// Represents a single allocated node in the MM allocator
pub struct NodeData<A: AllocInner<T>, T> {
    /// Changed by the allocator under its lock, also while borrowed (an eviction [`Scan`]).
    node: Opaque<bindings::drm_mm_node>,
    mm: Arc<Mutex<MmInner<A, T>>>,
    valid: bool,
    /// A drm_mm_node needs to be pinned because nodes reference each other in a linked list.
    _pin: PhantomPinned,
    inner: T,
}

// SAFETY: Allocator ops take the mutex; node mutation requires exclusive pinned access.
unsafe impl<A: Send + AllocInner<T>, T: Send> Send for NodeData<A, T> {}
// SAFETY: Allocator ops take the mutex; node mutation requires exclusive pinned access.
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
        // SAFETY: The node is valid; its color only changes with exclusive access.
        unsafe { (*self.node.get()).color as usize }
    }

    /// Returns the start address of the node
    pub fn start(&self) -> u64 {
        // SAFETY: The node is valid; its start only changes with exclusive access.
        unsafe { (*self.node.get()).start }
    }

    /// Returns the size of the node in bytes
    pub fn size(&self) -> u64 {
        // SAFETY: The node is valid; its size only changes with exclusive access.
        unsafe { (*self.node.get()).size }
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
        if !self.valid || size == 0 || size >= self.size() {
            return Err(EINVAL);
        }
        let mut tail = KBox::new(
            NodeData {
                // The native node starts empty before reservation.
                node: Opaque::zeroed(),
                mm: self.mm.clone(), valid: false, _pin: PhantomPinned, inner,
            },
            GFP_KERNEL,
        )?;
        // SAFETY: Neither pinned node nor its payload moves. Only allocator
        // bookkeeping fields are changed while holding the allocator mutex.
        let front = unsafe { self.get_unchecked_mut() };
        let guard = front.mm.lock();
        // SAFETY: The allocator is initialized and protected by guard.
        if unsafe { (*guard.0.get()).color_adjust.is_some() } { return Err(EINVAL); }
        let (front_node, tail_node) = (front.node.get(), tail.node.get());
        // SAFETY: Both node allocations remain at fixed addresses. The
        // smaller front and adjacent tail partition the original reservation.
        unsafe {
            let old_size = (*front_node).size;
            (*tail_node).start = (*front_node).start + old_size - size;
            (*tail_node).size = size;
            (*tail_node).color = (*front_node).color;
            bindings::drm_mm_remove_node(front_node);
            (*front_node).size = old_size - size;
            let first = bindings::drm_mm_reserve_node(guard.0.get(), front_node);
            if first != 0 {
                (*front_node).size = old_size;
                assert_eq!(bindings::drm_mm_reserve_node(guard.0.get(), front_node), 0);
                return to_result(first).map(|_| unreachable!());
            }
            let second = bindings::drm_mm_reserve_node(guard.0.get(), tail_node);
            if second != 0 {
                bindings::drm_mm_remove_node(front_node);
                (*front_node).size = old_size;
                assert_eq!(bindings::drm_mm_reserve_node(guard.0.get(), front_node), 0);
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
        if !self.valid || !tail.valid || !core::ptr::eq(&*self.mm, &*tail.mm)
            || self.start().checked_add(self.size()) != Some(tail.start())
            || self.color() != tail.color() {
            return Err(EINVAL);
        }
        let combined = self.size().checked_add(tail.size()).ok_or(EOVERFLOW)?;
        // SAFETY: Exclusive pinned access permits field mutation, not moving
        // the linked native nodes. The mutex excludes every other MM operation.
        let front = unsafe { self.get_unchecked_mut() };
        let tail = unsafe { tail.get_unchecked_mut() };
        let guard = front.mm.lock();
        // SAFETY: The allocator remains initialized and locked.
        if unsafe { (*guard.0.get()).color_adjust.is_some() } { return Err(EINVAL); }
        let (front_node, tail_node) = (front.node.get(), tail.node.get());
        // SAFETY: The two adjacent reservations cover exactly combined bytes.
        // No other node can enter the temporary hole while the mutex is held.
        unsafe {
            let old_size = (*front_node).size;
            bindings::drm_mm_remove_node(tail_node);
            bindings::drm_mm_remove_node(front_node);
            (*front_node).size = combined;
            let result = bindings::drm_mm_reserve_node(guard.0.get(), front_node);
            if result != 0 {
                (*front_node).size = old_size;
                assert_eq!(bindings::drm_mm_reserve_node(guard.0.get(), front_node), 0);
                assert_eq!(bindings::drm_mm_reserve_node(guard.0.get(), tail_node), 0);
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
            unsafe { bindings::drm_mm_remove_node(self.node.get()) };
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
        let node = unsafe {
            bindings::__drm_mm_interval_first(
                guard.0.get(), range.start, range.end - 1,
            )
        };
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
        // SAFETY: We call `Mutex::init_lock` below.
        let mm = UniqueArc::pin_init(
            new_mutex!(MmInner(Opaque::uninit(), inner, PhantomData)),
            GFP_KERNEL,
        )?;

        // SAFETY: The Opaque instance provides a valid pointer, and it is initialized after
        // this call.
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
                // This C struct should be zero-initialized.
                node: Opaque::zeroed(),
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
                mm_node.node.get(),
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
                // This C struct should be zero-initialized.
                node: Opaque::zeroed(),
                valid: false,
                inner: node,
                mm: self.mm.clone(),
                _pin: PhantomPinned,
            },
            GFP_KERNEL,
        )?;

        let raw = mm_node.node.get();
        // SAFETY: The node is not in any allocator yet: nothing else accesses it.
        unsafe {
            (*raw).start = start;
            (*raw).size = size;
            (*raw).color = color as crate::ffi::c_ulong;
        }

        let guard = self.mm.lock();
        // SAFETY: We hold the lock and all pointers are valid.
        to_result(unsafe { bindings::drm_mm_reserve_node(guard.0.get(), raw) })?;

        mm_node.valid = true;

        Ok(Pin::from(mm_node))
    }

    /// Operate on the inner user type `A`, taking the allocator lock
    pub fn with_inner<RetVal>(&self, cb: impl FnOnce(&mut A) -> RetVal) -> RetVal {
        let mut guard = self.mm.lock();
        cb(&mut guard.1)
    }

    /// Starts an eviction scan for a hole of `size` bytes in `range`, placed as
    /// [`Self::insert_node_in_range`] would place it with `alignment`, `color` and `mode`
    /// ([`Scan`]). The allocator stays locked until the scan is dropped.
    ///
    /// EINVAL for a size that does not fit `range`, or for an allocator with `color_adjust`.
    pub fn scan(
        &self,
        size: u64,
        alignment: u64,
        color: usize,
        range: Range<u64>,
        mode: InsertMode,
    ) -> Result<Scan<'_, A, T>> {
        if size == 0 || range.start >= range.end || size > range.end - range.start {
            return Err(EINVAL);
        }
        let guard = self.mm.lock();
        // SAFETY: The allocator is initialized and locked.
        if unsafe { (*guard.0.get()).color_adjust.is_some() } {
            return Err(EINVAL);
        }
        let scan = Opaque::<bindings::drm_mm_scan>::zeroed();
        // SAFETY: The allocator is initialized and locked, and no scan is active on it: every
        // [`Scan`] takes its blocks back out before it unlocks.
        unsafe {
            bindings::drm_mm_scan_init_with_range(
                scan.get(),
                guard.0.get(),
                size,
                alignment,
                color as crate::ffi::c_ulong,
                range.start,
                range.end,
                mode as u32,
            )
        };
        Ok(Scan { guard, scan, blocks: RefCell::new(KVec::new()) })
    }
}

/// An eviction scan of an [`Allocator`] ([`Allocator::scan`]): which allocated nodes to remove,
/// taken in the caller's order (least recently used first, as a rule), so that a hole fits.
///
/// The caller lists the nodes ([`Scan::nodes`]), adds those it may remove ([`Scan::add`]) until
/// one reports a hole, then [`Scan::finish`] names the added nodes the hole overlaps. The allocator
/// is locked for the scan's life, so no node is inserted or removed meanwhile, and every added node
/// is taken back out of the scan, latest first, before the lock is released (also when the scan is
/// dropped unfinished). Removing the named nodes and then inserting with [`InsertMode::Evict`]
/// places the new node in that hole.
pub struct Scan<'a, A: AllocInner<T>, T> {
    guard: MutexGuard<'a, MmInner<A, T>>,
    scan: Opaque<bindings::drm_mm_scan>,
    /// Added nodes, in order.
    blocks: RefCell<KVec<NonNull<NodeData<A, T>>>>,
}

impl<A: AllocInner<T>, T> Scan<'_, A, T> {
    /// The allocator's nodes in address order, listed before any is added (EBUSY after: an
    /// added node leaves the allocator's list until the scan takes it back).
    pub fn nodes(&self) -> Result<KVec<&NodeData<A, T>>> {
        if !self.blocks.borrow().is_empty() {
            return Err(EBUSY);
        }
        let mut nodes = KVec::new();
        // SAFETY: The allocator is initialized and locked: its node list does not change.
        let head = unsafe { &raw mut (*self.guard.0.get()).head_node.node_list };
        // SAFETY: `head` is a valid list head.
        let mut entry = unsafe { (*head).next };
        while entry != head {
            // SAFETY: Every entry of the list is the `node_list` of a node in this allocator, and
            // every such node is the `node` of a `NodeData<A, T>`: only this binding inserts into
            // it. The lock keeps them allocated while the scan lives.
            let data = unsafe {
                let node = crate::container_of!(entry, bindings::drm_mm_node, node_list);
                &*crate::container_of!(node.cast::<Opaque<bindings::drm_mm_node>>(), NodeData<A, T>, node)
            };
            nodes.push(data, GFP_KERNEL)?;
            // SAFETY: `entry` is a valid list entry.
            entry = unsafe { (*entry).next };
        }
        Ok(nodes)
    }

    /// Adds `node` to the nodes the hole may take: whether removing all added so far makes room.
    /// EINVAL for a node of another allocator or one already added.
    pub fn add(&self, node: &NodeData<A, T>) -> Result<bool> {
        let raw = node.node.get();
        // SAFETY: The node is valid; under the allocator lock its fields are stable.
        let (mm, flags) = unsafe { ((*raw).mm, (*raw).flags) };
        if !node.valid
            || mm != self.guard.0.get()
            || flags & (1 << bindings::DRM_MM_NODE_SCANNED_BIT) != 0
        {
            return Err(EINVAL);
        }
        let mut blocks = self.blocks.borrow_mut();
        blocks.reserve(1, GFP_KERNEL)?;
        // SAFETY: The scan and the node belong to this locked allocator, and the node is
        // allocated and not added yet.
        let found = unsafe { bindings::drm_mm_scan_add_block(self.scan.get(), raw) };
        if blocks.push_within_capacity(NonNull::from(node)).is_err() {
            unreachable!();
        }
        Ok(found)
    }

    /// Takes every added node back out of the scan, latest first, and calls `evict` for each the
    /// hole overlaps: none if no hole was found.
    pub fn finish(self, mut evict: impl FnMut(&NodeData<A, T>)) {
        self.unwind(&mut evict);
    }

    fn unwind(&self, evict: &mut dyn FnMut(&NodeData<A, T>)) {
        let mut blocks = self.blocks.borrow_mut();
        while let Some(node) = blocks.pop() {
            // SAFETY: Added nodes stay allocated while the allocator is locked.
            let node = unsafe { node.as_ref() };
            // SAFETY: Nodes are taken back in the reverse order of `add`.
            if unsafe { bindings::drm_mm_scan_remove_block(self.scan.get(), node.node.get()) } {
                evict(node);
            }
        }
    }
}

impl<A: AllocInner<T>, T> Drop for Scan<'_, A, T> {
    fn drop(&mut self) {
        self.unwind(&mut |_| {});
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

// SAFETY: MmInner is safely Send if the AllocInner user type is Send.
unsafe impl<A: Send + AllocInner<T>, T> Send for MmInner<A, T> {}

#[macros::kunit_tests(rust_drm_mm)]
mod tests {
    use super::*;

    const K: u64 = 0x1000;

    /// Four 2K nodes, tagged 0 to 3, fill an 8K allocator.
    fn full() -> Result<(Allocator<(), u32>, KVec<Node<(), u32>>)> {
        let mut mm = Allocator::new(0, 8 * K, ())?;
        let mut nodes = KVec::new();
        for tag in 0..4 {
            nodes.push(mm.reserve_node(tag, u64::from(tag) * 2 * K, 2 * K, 0)?, GFP_KERNEL)?;
        }
        Ok((mm, nodes))
    }

    fn tags(scan: &Scan<'_, (), u32>) -> Result<KVec<u32>> {
        let mut tags = KVec::new();
        for node in scan.nodes()? {
            tags.push(**node, GFP_KERNEL)?;
        }
        Ok(tags)
    }

    #[test]
    fn scan_names_the_nodes_a_hole_takes() -> Result {
        let (mut mm, mut nodes) = full()?;
        let scan = mm.scan(3 * K, K, 0, 0..8 * K, InsertMode::Evict)?;
        assert_eq!(&tags(&scan)?[..], &[0, 1, 2, 3]);
        let listed = scan.nodes()?;
        // Taken in this order, 3 and then 1 leave 2K holes; 2 joins 1 to 3 for 6K.
        assert!(!scan.add(listed[3])?);
        assert!(!scan.add(listed[1])?);
        assert_eq!(scan.nodes().err(), Some(EBUSY));
        assert!(scan.add(listed[2])?);
        assert_eq!(scan.add(listed[2]).err(), Some(EINVAL));
        drop(listed);
        let mut evicted = KVec::new();
        // The hole starts at 2K: it takes 1 and 2, not 3.
        scan.finish(|node| evicted.push(**node, GFP_KERNEL).unwrap());
        assert_eq!(&evicted[..], &[2, 1]);
        // Removing them lets an eviction insert place the node there.
        drop(nodes.remove(2)?);
        drop(nodes.remove(1)?);
        let placed = mm.insert_node_in_range(9, 3 * K, K, 0, 0, 8 * K, InsertMode::Evict)?;
        assert_eq!(placed.start(), 2 * K);
        Ok(())
    }

    #[test]
    fn a_dropped_scan_leaves_every_node_in_place() -> Result {
        let (mut mm, _nodes) = full()?;
        {
            let scan = mm.scan(2 * K, K, 0, 0..8 * K, InsertMode::Low)?;
            let listed = scan.nodes()?;
            assert!(scan.add(listed[0])?);
        }
        let scan = mm.scan(2 * K, K, 0, 0..8 * K, InsertMode::Low)?;
        assert_eq!(&tags(&scan)?[..], &[0, 1, 2, 3]);
        drop(scan);
        assert!(mm.insert_node(9, K).is_err());
        Ok(())
    }

    #[test]
    fn a_ranged_scan_takes_only_the_range() -> Result {
        let (mm, _nodes) = full()?;
        // A hole of 2K below 8K and above 6K needs node 3 however the others go.
        let scan = mm.scan(2 * K, K, 0, 6 * K..8 * K, InsertMode::Evict)?;
        let listed = scan.nodes()?;
        assert!(!scan.add(listed[0])?);
        assert!(!scan.add(listed[1])?);
        assert!(scan.add(listed[3])?);
        drop(listed);
        let mut evicted = KVec::new();
        scan.finish(|node| evicted.push(**node, GFP_KERNEL).unwrap());
        assert_eq!(&evicted[..], &[3]);
        assert_eq!(mm.scan(9 * K, K, 0, 0..8 * K, InsertMode::Evict).err(), Some(EINVAL));
        Ok(())
    }
}
