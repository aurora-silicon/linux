// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Host-only ordering of timestamp writes, independent of scheduler credits.
//!
//! Links point from earlier logical ordinals to later ones. They retain
//! only public output state, never a packet, physical render lease or VM job pin.
//! All link storage is allocated before acceptance. Completion neither allocates
//! nor waits for another command; the last prerequisite publishes a ready result.

use super::Output;
use crate::g17::{dependency::PRODUCER_FAILED, status::VmStatus};
use core::{
    cell::UnsafeCell,
    ptr::NonNull,
    sync::atomic::{AtomicBool, AtomicU64, Ordering},
};
use kernel::{new_mutex, prelude::*, sync::{Arc, Mutex}};

type Links = Option<NonNull<Link>>;

/// One wait of a successor on a predecessor. All of a successor's links live in one
/// [`LinkBlock`] that its publication owns; a predecessor's list only points into it.
struct Link {
    /// The successor, held from setup until the link has been consumed, so that the block the
    /// link lives in stays allocated while a list or a traversal can reach it.
    target: Option<Arc<Publication>>,
    /// The predecessor to install in, held only between setup and activation.
    predecessor: Option<Arc<Publication>>,
    result: Result,
    next: Links,
    // Reuse an already-consumed link as a traversal frame instead of recursing
    // or allocating when publication unlocks a long chain of ready successors.
    resume: Links,
}

/// Releases a consumed link's hold on its successor.
///
/// # Safety
///
/// `link` must be reachable from no list and no traversal any more. It may be freed on return.
unsafe fn release(link: NonNull<Link>) {
    // SAFETY: Per the contract the caller is its only user, and the held successor keeps its
    // block allocated until this drop.
    drop(unsafe { (*link.as_ptr()).target.take() });
}

/// The flags of a successor's link block: per-job state sized by the commands it covers, so
/// charged to the client like the job's fence vectors.
const LINK_FLAGS: kernel::alloc::Flags = GFP_KERNEL_ACCOUNT;

#[cfg(CONFIG_KUNIT = "y")]
static BLOCKS: [core::sync::atomic::AtomicUsize; 2] =
    [core::sync::atomic::AtomicUsize::new(0), core::sync::atomic::AtomicUsize::new(0)];

/// Counts link blocks allocated (`false`) and freed (`true`) for KUnit.
#[cfg(CONFIG_KUNIT = "y")]
fn note_block(freed: bool) {
    BLOCKS[usize::from(freed)].fetch_add(1, Ordering::Relaxed);
}
#[cfg(not(CONFIG_KUNIT = "y"))]
fn note_block(_freed: bool) {}

/// One successor's links, in a single allocation.
struct LinkBlock(KVVec<UnsafeCell<Link>>);

// SAFETY: A link is reached through exactly one predecessor list, under that predecessor's
// lock, or through the one traversal that detached it, so no two threads use it at once.
unsafe impl Send for LinkBlock {}

impl Drop for LinkBlock {
    fn drop(&mut self) {
        if self.0.capacity() != 0 {
            // A large block may come from vmalloc, and vfree() may sleep: every place that can
            // drop the last reference to a publication must be able to.
            kernel::task::might_sleep();
            note_block(true);
        }
    }
}

struct State {
    remaining: usize,
    result: Option<Result<[u64; 4]>>,
    predecessor_error: Option<Error>,
    claimed: bool,
    published: Option<Result>,
    // All predecessors published cleanly while this timestamp-free publication
    // still has no result of its own; successors have already been released.
    upstream_released: bool,
    successors: Links,
    /// This publication's own links, owned from activation on.
    block: Option<LinkBlock>,
}

// SAFETY: See `LinkBlock`: the links in `successors` are used only under this lock or by the
// traversal that took them out of it.
unsafe impl Send for State {}

impl Drop for State {
    /// A publication dropped before it published releases the links still waiting on it.
    fn drop(&mut self) {
        let mut next = self.successors.take();
        while let Some(link) = next {
            // SAFETY: The list owned these links; each is released after its successor is read.
            unsafe {
                next = (*link.as_ptr()).next.take();
                release(link);
            }
        }
    }
}

impl State {
    fn claim(&mut self) -> Option<Result<[u64; 4]>> {
        if self.remaining != 0 || self.claimed {
            return None;
        }
        let result = self.result.take()?;
        self.claimed = true;
        Some(match (result, self.predecessor_error) {
            (Ok(_), Some(error)) => Err(error),
            (result, _) => result,
        })
    }
}

#[pin_data]
pub(crate) struct Publication {
    output: Output,
    status: Arc<VmStatus>,
    has_outputs: bool,
    // True while this publication may still write host timestamps or deliver a
    // deferred predecessor error. Cleared only once no host write or error
    // remains, and never set again.
    pending: AtomicBool,
    /// For each engine (`Engine::index`), how far this publication's ancestors reach: every
    /// publication of that engine up to this sequence which a later command could still link to
    /// (unfinished, publication pending) when this one was accepted is an ancestor of this one
    /// ([`Self::set_reach`]). Written once, before activation, under the queue's lock, and read
    /// under it.
    reach: [AtomicU64; 2],
    #[pin]
    state: Mutex<State>,
}

impl Publication {
    pub(super) fn new(
        output: Output,
        status: Arc<VmStatus>,
        has_outputs: bool,
    ) -> Result<Arc<Self>> {
        Arc::pin_init(
            pin_init!(Self {
                output,
                status,
                has_outputs,
                pending: AtomicBool::new(true),
                reach: [AtomicU64::new(0), AtomicU64::new(0)],
                state <- new_mutex!(State {
                    // Acceptance installs all links before releasing this sentinel.
                    remaining: 1,
                    result: None,
                    predecessor_error: None,
                    claimed: false,
                    published: None,
                    upstream_released: false,
                    successors: None,
                    block: None,
                }, "G17 host timestamp publication"),
            }),
            GFP_KERNEL,
        )
    }

    pub(super) fn output(&self) -> &Output {
        &self.output
    }

    /// How far this publication's ancestors reach on `engine` (`Engine::index`), see `reach`.
    pub(crate) fn reach(&self, engine: usize) -> u64 {
        self.reach[engine].load(Ordering::Relaxed)
    }

    /// Records how far this publication's ancestors reach, once its links are chosen.
    pub(crate) fn set_reach(&self, reach: [u64; 2]) {
        for (slot, value) in self.reach.iter().zip(reach) {
            slot.store(value, Ordering::Relaxed);
        }
    }

    /// Whether this command itself writes host timestamps.
    pub(crate) fn has_outputs(&self) -> bool {
        self.has_outputs
    }

    /// Whether this publication still has an unpublished host timestamp write
    /// or an unresolved or failed predecessor chain.
    pub(crate) fn is_pending(&self) -> bool {
        self.pending.load(Ordering::Acquire)
    }

    /// One terminal result, offered separately from its physical-retirement proof.
    pub(crate) fn finish(&self, result: Result<[u64; 4]>) {
        let ready = {
            let mut state = self.state.lock();
            if state.claimed || state.result.is_some() {
                return;
            }
            state.result = Some(result);
            state.claim()
        };
        if let Some(result) = ready {
            Self::drain(self.publish(result));
        }
    }

    fn publish(&self, result: Result<[u64; 4]>) -> Links {
        if let Err(error) = result {
            // Inherited failure is visible to the client without inventing a
            // permanent admission failure in this command's VM.
            if error != ECANCELED {
                self.status.report_failure(error);
            }
        }
        self.output.publish(result, &self.status);
        let result = result.map(|_| ());
        let links = {
            let mut state = self.state.lock();
            // A late link is acknowledged only after timestamp writes, the public
            // fence and aggregate membership have all been published off this lock.
            state.published = Some(result);
            if result.is_ok() {
                self.pending.store(false, Ordering::Release);
            }
            state.successors.take()
        };
        let mut next = links;
        while let Some(link) = next {
            // SAFETY: These links were taken out of the list and belong to this caller.
            unsafe {
                (*link.as_ptr()).result = result;
                next = (*link.as_ptr()).next;
            }
        }
        links
    }

    fn predecessor_done(&self, result: Result) -> Links {
        let (ready, settled) = {
            let mut state = self.state.lock();
            debug_assert!(state.remaining != 0);
            if result.is_err() && state.predecessor_error.is_none() {
                state.predecessor_error = Some(PRODUCER_FAILED);
            }
            state.remaining -= 1;
            if let Some(ready) = state.claim() {
                (Some(ready), None)
            } else if state.remaining == 0
                && !self.has_outputs
                && state.predecessor_error.is_none()
                && !state.upstream_released
            {
                // Every predecessor published cleanly and this command writes
                // no host timestamps, so downstream commands need not wait on
                // or chain behind its GPU execution.
                state.upstream_released = true;
                self.pending.store(false, Ordering::Release);
                (None, state.successors.take())
            } else {
                (None, None)
            }
        };
        if let Some(result) = ready {
            return self.publish(result);
        }
        let links = settled;
        let mut next = links;
        while let Some(link) = next {
            // SAFETY: These links were taken out of the list and belong to this caller.
            unsafe {
                (*link.as_ptr()).result = Ok(());
                next = (*link.as_ptr()).next;
            }
        }
        links
    }

    /// # Safety
    ///
    /// `link` must be a set-up link that no list or traversal reaches yet.
    unsafe fn add_successor(&self, link: NonNull<Link>) {
        let immediate = {
            let mut state = self.state.lock();
            if let Some(result) = state.published {
                result
            } else if state.upstream_released {
                Ok(())
            } else {
                // SAFETY: The caller still owns the link; the list owns it from here.
                unsafe { (*link.as_ptr()).next = state.successors.take() };
                state.successors = Some(link);
                return;
            }
        };
        // SAFETY: The caller still owns the link, whose successor is held.
        let children = unsafe { link.as_ref() }
            .target
            .as_ref()
            .and_then(|target| target.predecessor_done(immediate));
        // SAFETY: Nothing else reaches the link.
        unsafe { release(link) };
        Self::drain(children);
    }

    /// Iterative depth-first notification, O(nodes + links), with no stack growth.
    fn drain(mut pending: Links) {
        let mut frames: Links = None;
        loop {
            if let Some(link) = pending.take() {
                // SAFETY: This traversal owns every link in `pending` and `frames`; a link's
                // held successor keeps its block allocated until `release()`.
                let node = unsafe { &mut *link.as_ptr() };
                pending = node.next.take();
                let children = node.target.as_ref().and_then(|t| t.predecessor_done(node.result));
                if children.is_some() {
                    node.resume = pending.take();
                    node.next = frames.take();
                    frames = Some(link);
                    pending = children;
                } else {
                    // SAFETY: Done with: no list or frame holds it.
                    unsafe { release(link) };
                }
            } else if let Some(frame) = frames.take() {
                // SAFETY: As above.
                let node = unsafe { &mut *frame.as_ptr() };
                frames = node.next.take();
                pending = node.resume.take();
                // SAFETY: Popped: no list or frame holds it.
                unsafe { release(frame) };
            } else {
                break;
            }
        }
    }
}

/// A successor's links between setup and activation. Each link holds the successor, and
/// until activation its predecessor. Installed links point back into the successor's own
/// block, so the only reference cycle, successor -> block -> link -> successor, ends when the
/// predecessor publishes, settles or is dropped (`State::drop`).
pub(crate) struct Prepared {
    target: Arc<Publication>,
    block: LinkBlock,
}

impl Prepared {
    pub(crate) fn new<'a>(
        target: Arc<Publication>,
        predecessors: impl Iterator<Item = &'a Arc<Publication>> + Clone,
    ) -> Result<Self> {
        // One link per covered unfinished predecessor, all in one allocation that the target
        // owns once active: it publishes only after every predecessor has consumed its link,
        // so the block outlives each of them, and one charge per job keeps memcg's per-object
        // hooks off the submit and event paths.
        let count = predecessors.clone().count();
        let mut block = LinkBlock(KVVec::with_capacity(count, LINK_FLAGS)?);
        if count != 0 {
            note_block(false);
        }
        for predecessor in predecessors {
            block
                .0
                .push_within_capacity(UnsafeCell::new(Link {
                    target: Some(target.clone()),
                    predecessor: Some(predecessor.clone()),
                    result: Ok(()),
                    next: None,
                    resume: None,
                }))
                .map_err(|_| ENOMEM)?;
        }
        Ok(Self { target, block })
    }

    /// Called after all fallible scheduler setup and before any GPU publication.
    pub(crate) fn activate(self) {
        let Self { target, mut block } = self;
        let count = block.0.len();
        let links = block.0.as_mut_ptr();
        {
            let mut state = target.state.lock();
            debug_assert!(state.remaining == 1 && !state.claimed && state.block.is_none());
            // The fully allocated link block bounds this count below usize::MAX.
            state.remaining += count;
            // Moving the vector leaves its buffer, and so every link, in place.
            state.block = Some(block);
        }
        for index in 0..count {
            // SAFETY: `index` is within the block that `target`, held here, now owns, and
            // setup has handed no link out yet.
            let link = unsafe { NonNull::new_unchecked(UnsafeCell::raw_get(links.add(index))) };
            // SAFETY: As above; the link is still this caller's alone.
            if let Some(predecessor) = unsafe { (*link.as_ptr()).predecessor.take() } {
                // SAFETY: A set-up link that nothing else reaches.
                unsafe { predecessor.add_successor(link) };
            }
        }
        Publication::drain(target.predecessor_done(Ok(())));
    }
}

#[cfg(CONFIG_KUNIT = "y")]
impl Publication {
    pub(crate) fn test_pair(
        contexts: &kernel::dma_fence::FenceContexts,
        status: &Arc<VmStatus>,
        has_outputs: bool,
    ) -> Result<(Arc<Self>, kernel::dma_fence::Fence)> {
        let fence = crate::g17::fence::independent(contexts)?;
        let handle = kernel::dma_fence::Fence::from_fence(&fence);
        let output = Output {
            fence,
            failure_log: (crate::g17::dependency::FailureLog::new()?, 1),
            open_failure: AtomicU64::new(0),
            member: crate::g17::fence::Aggregate::test_member(contexts)?,
            destinations: super::Destinations::empty(),
        };
        Ok((Self::new(output, status.clone(), has_outputs)?, handle))
    }
}

#[kunit_tests(asahi_g17_publication_order)]
mod tests {
    use super::*;
    use crate::g17::{
        completion::Destinations,
        fence::{independent, Aggregate},
        job::fence_status,
    };
    use kernel::{c_str, dma_fence::{Fence, FenceContexts}, sync::LockClassKey};

    static KEY: Pin<&LockClassKey> = kernel::static_lock_class!();

    fn make_pub(
        contexts: &FenceContexts,
        status: &Arc<VmStatus>,
        has_outputs: bool,
    ) -> (Arc<Publication>, Fence) {
        let fence = independent(contexts).unwrap();
        let handle = Fence::from_fence(&fence);
        let output = Output {
            fence,
            failure_log: (crate::g17::dependency::FailureLog::new().unwrap(), 1),
            open_failure: AtomicU64::new(0),
            member: Aggregate::test_member(contexts).unwrap(),
            destinations: Destinations::empty(),
        };
        (Publication::new(output, status.clone(), has_outputs).unwrap(), handle)
    }

    #[test]
    fn consumer_retiring_before_delayed_producer_failure_inherits_error() {
        let contexts = FenceContexts::new(1, c_str!("asahi_pub_test"), KEY).unwrap();
        let status = Arc::pin_init(VmStatus::new(), GFP_KERNEL).unwrap();
        let (producer, prod_fence) = make_pub(&contexts, &status, true);
        let (consumer, cons_fence) = make_pub(&contexts, &status, false);
        let (downstream, down_fence) = make_pub(&contexts, &status, false);

        Prepared::new(producer.clone(), core::iter::empty()).unwrap().activate();
        Prepared::new(consumer.clone(), core::iter::once(&producer)).unwrap().activate();
        Prepared::new(downstream.clone(), core::iter::once(&consumer)).unwrap().activate();

        // Consumer and its transitive successor retire before the producer's
        // deferred failure runs: neither may signal success early.
        consumer.finish(Ok([1, 2, 0, 0]));
        downstream.finish(Ok([3, 4, 0, 0]));
        assert_eq!(fence_status(&prod_fence), 0);
        assert_eq!(fence_status(&cons_fence), 0);
        assert_eq!(fence_status(&down_fence), 0);

        let (log, sequence) = &consumer.output.failure_log;
        let since = log.since();
        assert!(!log.failed(since, Some(*sequence)));
        producer.finish(Err(EIO));
        assert!(log.failed(since, Some(*sequence)));
        assert_eq!(log.since(), since + 1);
        assert_eq!(fence_status(&prod_fence), EIO.to_errno());
        assert_eq!(fence_status(&cons_fence), PRODUCER_FAILED.to_errno());
        assert_eq!(fence_status(&down_fence), PRODUCER_FAILED.to_errno());
        assert!(producer.is_pending());
        assert!(consumer.is_pending());
        assert!(downstream.is_pending());
    }

    #[test]
    fn clean_producer_settles_timestamp_free_chain_while_in_flight() {
        let contexts = FenceContexts::new(1, c_str!("asahi_pub_settle"), KEY).unwrap();
        let status = Arc::pin_init(VmStatus::new(), GFP_KERNEL).unwrap();
        let (producer, prod_fence) = make_pub(&contexts, &status, true);
        let (consumer, cons_fence) = make_pub(&contexts, &status, false);
        let (downstream, down_fence) = make_pub(&contexts, &status, false);

        Prepared::new(producer.clone(), core::iter::empty()).unwrap().activate();
        Prepared::new(consumer.clone(), core::iter::once(&producer)).unwrap().activate();
        Prepared::new(downstream.clone(), core::iter::once(&consumer)).unwrap().activate();

        assert!(producer.is_pending());
        assert!(consumer.is_pending());
        assert!(downstream.is_pending());

        // Producer completes cleanly while consumer and downstream are still
        // executing on the GPU: both timestamp-free publications settle at once
        // without signalling their own completion fences early.
        producer.finish(Ok([1, 2, 0, 0]));
        assert!(fence_status(&prod_fence) > 0);
        assert!(!producer.is_pending());
        assert!(!consumer.is_pending());
        assert!(!downstream.is_pending());
        assert_eq!(fence_status(&cons_fence), 0);
        assert_eq!(fence_status(&down_fence), 0);

        // Downstream finishing before consumer still publishes immediately.
        downstream.finish(Ok([5, 6, 0, 0]));
        assert!(fence_status(&down_fence) > 0);
        assert_eq!(fence_status(&cons_fence), 0);

        consumer.finish(Ok([3, 4, 0, 0]));
        assert!(fence_status(&cons_fence) > 0);
    }

    #[test]
    fn settled_publication_failing_later_delivers_error_to_late_successor() {
        let contexts = FenceContexts::new(1, c_str!("asahi_pub_settle_err"), KEY).unwrap();
        let status = Arc::pin_init(VmStatus::new(), GFP_KERNEL).unwrap();
        let (producer, _) = make_pub(&contexts, &status, true);
        let (consumer, cons_fence) = make_pub(&contexts, &status, false);
        let (early, early_fence) = make_pub(&contexts, &status, false);

        Prepared::new(producer.clone(), core::iter::empty()).unwrap().activate();
        Prepared::new(consumer.clone(), core::iter::once(&producer)).unwrap().activate();
        Prepared::new(early.clone(), core::iter::once(&consumer)).unwrap().activate();

        producer.finish(Ok([1, 2, 0, 0]));
        assert!(!consumer.is_pending());
        assert!(!early.is_pending());

        // Consumer's own GPU execution later fails: early successor was already
        // released at settlement, while a late successor added after publish
        // observes consumer's error.
        consumer.finish(Err(EIO));
        assert_eq!(fence_status(&cons_fence), EIO.to_errno());

        early.finish(Ok([3, 4, 0, 0]));
        assert!(fence_status(&early_fence) > 0);

        let (late, late_fence) = make_pub(&contexts, &status, false);
        Prepared::new(late.clone(), core::iter::once(&consumer)).unwrap().activate();
        late.finish(Ok([5, 6, 0, 0]));
        assert_eq!(fence_status(&late_fence), PRODUCER_FAILED.to_errno());
    }

    fn blocks() -> (usize, usize) {
        (BLOCKS[0].load(Ordering::Relaxed), BLOCKS[1].load(Ordering::Relaxed))
    }

    #[test]
    fn consumer_links_are_one_charged_allocation() {
        assert!(LINK_FLAGS.contains(GFP_KERNEL_ACCOUNT));
        let contexts = FenceContexts::new(1, c_str!("asahi_pub_block"), KEY).unwrap();
        let status = Arc::pin_init(VmStatus::new(), GFP_KERNEL).unwrap();
        let (a, _) = make_pub(&contexts, &status, true);
        let (b, _) = make_pub(&contexts, &status, true);
        let (c, _) = make_pub(&contexts, &status, true);
        for producer in [&a, &b, &c] {
            Prepared::new(producer.clone(), core::iter::empty()).unwrap().activate();
        }
        let (consumer, cons_fence) = make_pub(&contexts, &status, false);
        let start = blocks();
        Prepared::new(consumer.clone(), [&a, &b, &c].into_iter()).unwrap().activate();
        assert_eq!(blocks().0 - start.0, 1);

        // Error in the middle of the prefix: the consumer still waits for the last
        // producer, then inherits the failure.
        a.finish(Ok([1, 2, 0, 0]));
        b.finish(Err(EIO));
        consumer.finish(Ok([7, 8, 0, 0]));
        assert_eq!(fence_status(&cons_fence), 0);
        c.finish(Ok([3, 4, 0, 0]));
        assert_eq!(fence_status(&cons_fence), PRODUCER_FAILED.to_errno());

        assert_eq!(blocks().1 - start.1, 0);
        drop(consumer);
        assert_eq!(blocks(), (start.0 + 1, start.1 + 1));
    }

    #[test]
    fn link_block_is_freed_once_on_release_and_drop_paths() {
        let contexts = FenceContexts::new(1, c_str!("asahi_pub_block_free"), KEY).unwrap();
        let status = Arc::pin_init(VmStatus::new(), GFP_KERNEL).unwrap();

        // Release: timestamp-free consumer settles when both producers publish cleanly.
        let (a, _) = make_pub(&contexts, &status, true);
        let (b, _) = make_pub(&contexts, &status, true);
        Prepared::new(a.clone(), core::iter::empty()).unwrap().activate();
        Prepared::new(b.clone(), core::iter::empty()).unwrap().activate();
        let (consumer, cons_fence) = make_pub(&contexts, &status, false);
        let start = blocks();
        Prepared::new(consumer.clone(), [&a, &b].into_iter()).unwrap().activate();
        a.finish(Ok([1, 2, 0, 0]));
        assert!(consumer.is_pending());
        b.finish(Ok([3, 4, 0, 0]));
        assert!(!consumer.is_pending());
        consumer.finish(Ok([5, 6, 0, 0]));
        assert!(fence_status(&cons_fence) > 0);
        drop(consumer);
        assert_eq!(blocks(), (start.0 + 1, start.1 + 1));

        // Setup that fails before activation drops its block unused.
        let (late, _) = make_pub(&contexts, &status, false);
        let start = blocks();
        drop(Prepared::new(late.clone(), [&a, &b].into_iter()).unwrap());
        assert_eq!(blocks(), (start.0 + 1, start.1 + 1));

        // A predecessor dropped before it publishes releases the links installed in it.
        let (stuck, _) = make_pub(&contexts, &status, true);
        Prepared::new(stuck.clone(), core::iter::empty()).unwrap().activate();
        let (waiter, _) = make_pub(&contexts, &status, false);
        let start = blocks();
        Prepared::new(waiter.clone(), core::iter::once(&stuck)).unwrap().activate();
        drop(stuck);
        assert_eq!(blocks().1 - start.1, 0);
        drop(waiter);
        assert_eq!(blocks(), (start.0 + 1, start.1 + 1));

        // No predecessors: no block at all.
        let (alone, _) = make_pub(&contexts, &status, false);
        let start = blocks();
        Prepared::new(alone.clone(), core::iter::empty()).unwrap().activate();
        assert_eq!(blocks(), start);
    }
}
