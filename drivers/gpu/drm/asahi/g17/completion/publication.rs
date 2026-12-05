// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Host-only ordering of timestamp writes, independent of scheduler credits.
//!
//! Links point from earlier logical ordinals to later ones. They retain
//! only public output state, never a packet, physical render lease or VM job pin.
//! All link storage is allocated before acceptance. Completion neither allocates
//! nor waits for another command; the last prerequisite publishes a ready result.

use super::Output;
use crate::g17::{dependency::PRODUCER_FAILED, status::VmStatus};
use core::sync::atomic::{AtomicU8, AtomicU64, Ordering};
use kernel::{new_mutex, prelude::*, sync::{Arc, Mutex}};

type Links = Option<KBox<Link>>;

/// Lockless publication phase stored in a single `AtomicU8` so lockless readers
/// (`is_pending()`, `link_deferred()`, `failed_after_release()`) never observe
/// conflicting combinations across multiple atomics.
const PHASE_PENDING: u8 = 0;
/// Published `Ok` or released upstream cleanly without outputs. In-order
/// successors bypass locking the predecessor in `link_deferred()`.
const PHASE_SETTLED_CLEAN: u8 = 1;
/// Claimed `Err` from `PHASE_PENDING`; `publish(Err)` is in flight off-lock.
const PHASE_FAILING_PENDING: u8 = 2;
/// Published `Err` from `PHASE_FAILING_PENDING` (error fence already signalled).
const PHASE_FAILED_PENDING: u8 = 3;
/// Claimed `Err` after `PHASE_SETTLED_CLEAN`; `publish(Err)` is in flight
/// off-lock. Reports `is_pending() == true` and `failed_after_release() == false`
/// until the error fence signals and `state.published` is recorded.
const PHASE_FAILING_AFTER_SETTLE: u8 = 4;
/// Published `Err` after `PHASE_SETTLED_CLEAN` (error fence already signalled).
/// Reports `is_pending() == false` (its fence already carries `< 0`) and
/// `failed_after_release() == true` so probes consume the link without looping.
const PHASE_FAILED_AFTER_SETTLE: u8 = 5;

/// One step of `Publication::pending_within()`, taken under the state lock and finished off it.
enum Probe {
    /// A failed predecessor's link, consumed.
    Consumed((Arc<Publication>, KBox<Link>)),
    /// Settled clean: the dropped predecessor links and the successors to release.
    Settled(KVec<(Arc<Publication>, KBox<Link>)>, Links),
    /// Ask this unsettled timestamp-free predecessor.
    Next(Arc<Publication>),
}

/// How many unsettled timestamp-free predecessors deep `Publication::is_pending()` follows
/// before it answers pending. The bound keeps the probe off the stack, and a probe that
/// stops early only leaves settlement to the deferred links.
const PENDING_PROBE_DEPTH: usize = 4;

struct Link {
    // Populated only when attached to a predecessor's successor list so
    // `deferred_links` held on the target itself never forms a self-Arc cycle.
    target: Option<Arc<Publication>>,
    result: Result,
    next: Links,
    // Reuse an already-consumed link as a traversal frame instead of recursing
    // or allocating when publication unlocks a long chain of ready successors.
    resume: Links,
    /// One unit of the queue budget ([`Prepared::with_charges`]), given back with the link's
    /// memory: delivered, dropped unused, or freed with a queue.
    charge: Option<crate::g17::queue::budget::Charge>,
}

struct State {
    // Pre-allocated predecessor links kept on the successor until `finish()`
    // runs, a waiter subscribes it, or `is_pending()` observes all predecessors
    // settled cleanly. Always drained before attaching so no Arc cycle forms.
    deferred_links: KVec<(Arc<Publication>, KBox<Link>)>,
    remaining: usize,
    result: Option<Result<[u64; 4]>>,
    predecessor_error: Option<Error>,
    claimed: bool,
    published: Option<Result>,
    // All predecessors published cleanly while this timestamp-free publication
    // still has no result of its own; successors have already been released.
    upstream_released: bool,
    successors: Links,
    // Queued once for `Publication::subscribe()`, and the next publication on that stack.
    subscribe_queued: bool,
    subscribe_next: Option<Arc<Publication>>,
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
    // Single-atomic phase (`PHASE_*`), written only under `state` with Release
    // ordering and read locklessly with Acquire ordering.
    phase: AtomicU8,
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
                phase: AtomicU8::new(PHASE_PENDING),
                reach: [AtomicU64::new(0), AtomicU64::new(0)],
                state <- new_mutex!(State {
                    deferred_links: KVec::new(),
                    // Acceptance installs deferred links before releasing this sentinel.
                    remaining: 1,
                    result: None,
                    predecessor_error: None,
                    claimed: false,
                    published: None,
                    upstream_released: false,
                    successors: None,
                    subscribe_queued: false,
                    subscribe_next: None,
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

    fn is_settled_clean(&self) -> bool {
        self.phase.load(Ordering::Acquire) == PHASE_SETTLED_CLEAN
    }

    /// Published a failure after signalling its error fence off-lock.
    #[cfg(CONFIG_KUNIT = "y")]
    fn failed_after_release(&self) -> bool {
        matches!(
            self.phase.load(Ordering::Acquire),
            PHASE_FAILED_PENDING | PHASE_FAILED_AFTER_SETTLE
        )
    }

    /// Whether this publication still has an unpublished host timestamp write
    /// or an unresolved or failed predecessor chain.
    pub(crate) fn is_pending(&self) -> bool {
        self.pending_within(PENDING_PROBE_DEPTH)
    }

    fn pending_within(&self, depth: usize) -> bool {
        match self.phase.load(Ordering::Acquire) {
            PHASE_SETTLED_CLEAN | PHASE_FAILED_AFTER_SETTLE => return false,
            PHASE_FAILING_PENDING | PHASE_FAILED_PENDING | PHASE_FAILING_AFTER_SETTLE => {
                return true;
            }
            _ => {}
        }
        if self.has_outputs {
            return true;
        }
        loop {
            let step = {
                let mut state = self.state.lock();
                match self.phase.load(Ordering::Acquire) {
                    PHASE_SETTLED_CLEAN | PHASE_FAILED_AFTER_SETTLE => return false,
                    PHASE_FAILING_PENDING | PHASE_FAILED_PENDING | PHASE_FAILING_AFTER_SETTLE => {
                        return true;
                    }
                    _ => {}
                }
                if state.published.is_some()
                    || state.claimed
                    || state.deferred_links.is_empty()
                {
                    return true;
                }
                let first_unclean = state
                    .deferred_links
                    .iter()
                    .enumerate()
                    .find_map(|(index, (pred, _))| {
                        let phase = pred.phase.load(Ordering::Acquire);
                        (phase != PHASE_SETTLED_CLEAN).then_some((index, phase))
                    });
                match first_unclean {
                    Some((index, PHASE_FAILED_PENDING | PHASE_FAILED_AFTER_SETTLE)) => {
                        // Terminal and settles nothing: consume the link and keep the failure for
                        // `finish()`, so the probe never retries this predecessor.
                        if state.predecessor_error.is_none() {
                            state.predecessor_error = Some(PRODUCER_FAILED);
                        }
                        Probe::Consumed(state.deferred_links.swap_remove(index))
                    }
                    Some((index, _)) => {
                        let pred = &state.deferred_links[index].0;
                        if !pred.has_outputs {
                            Probe::Next(pred.clone())
                        } else {
                            return true;
                        }
                    }
                    None if state.predecessor_error.is_none() => {
                        let old = core::mem::take(&mut state.deferred_links);
                        state.upstream_released = true;
                        self.phase.store(PHASE_SETTLED_CLEAN, Ordering::Release);
                        Probe::Settled(old, state.successors.take())
                    }
                    // Pending until `finish()` publishes the consumed failure.
                    None => return true,
                }
            };
            match step {
                Probe::Consumed(link) => drop(link),
                Probe::Settled(old, successors) => {
                    drop(old);
                    // Successors that attached before this settlement are released here, as
                    // `predecessors_done_ok()` releases them.
                    Self::drain(Self::released_ok(successors));
                    return false;
                }
                Probe::Next(pred) => {
                    if depth == 0 || pred.pending_within(depth - 1) {
                        return true;
                    }
                }
            }
        }
    }

    /// Mark successor links released by a clean upstream settlement.
    fn released_ok(mut links: Links) -> Links {
        let mut next = links.as_mut();
        while let Some(link) = next {
            link.result = Ok(());
            next = link.next.as_mut();
        }
        links
    }

    fn claim_locked(&self, state: &mut State) -> Option<Result<[u64; 4]>> {
        let ready = state.claim()?;
        if ready.is_err() {
            // Atomically revoke clean settlement before `publish()` signals the
            // error fence off-lock so late attachments queue on `state.successors`
            // until `state.published` is recorded, while probes keep waiting until
            // `publish(Err)` transitions to `PHASE_FAILED_*`.
            //
            // A timestamp-free publication whose predecessors all settled cleanly
            // (`predecessor_error.is_none()`) had already cleared its upstream
            // timestamp dependency even if no probe ran yet, so once its own
            // error fence has signalled it clears `is_pending()` like eager
            // settlement (`PHASE_FAILED_AFTER_SETTLE`).
            let was_clean_upstream = self.phase.load(Ordering::Relaxed) == PHASE_SETTLED_CLEAN
                || (!self.has_outputs && state.predecessor_error.is_none());
            state.upstream_released = false;
            self.phase.store(
                if was_clean_upstream {
                    PHASE_FAILING_AFTER_SETTLE
                } else {
                    PHASE_FAILING_PENDING
                },
                Ordering::Release,
            );
        }
        Some(ready)
    }

    /// One terminal result, offered separately from its physical-retirement proof.
    pub(crate) fn finish(self: &Arc<Self>, result: Result<[u64; 4]>) {
        let (ready, to_attach) = {
            let mut state = self.state.lock();
            if state.claimed || state.result.is_some() {
                return;
            }
            state.result = Some(result);
            let deferred = core::mem::take(&mut state.deferred_links);
            if deferred.is_empty() {
                (self.claim_locked(&mut state), deferred)
            } else {
                // Hold a sentinel (+1) while checking/attaching predecessors
                // off-lock so `remaining` cannot reach 0 prematurely.
                state.remaining += 1 + deferred.len();
                (None, deferred)
            }
        };
        if let Some(result) = ready {
            Self::drain(self.publish(result));
            return;
        }
        if !to_attach.is_empty() {
            self.attach_deferred(to_attach);
        }
    }

    /// Link this publication to its deferred predecessors; the caller holds one sentinel in
    /// `remaining` for this.
    fn attach_deferred(self: &Arc<Self>, deferred: KVec<(Arc<Publication>, KBox<Link>)>) {
        let mut stack = None;
        self.link_deferred(deferred, &mut stack);
        Self::subscribe(stack);
    }

    /// [`Self::attach_deferred`], pushing each deferred predecessor that a link now waits on
    /// onto `stack` for [`Self::subscribe`].
    fn link_deferred(
        self: &Arc<Self>,
        deferred: KVec<(Arc<Publication>, KBox<Link>)>,
        stack: &mut Option<Arc<Publication>>,
    ) {
        let mut fast_ok = 0usize;
        for (predecessor, mut link) in deferred {
            if predecessor.is_settled_clean() {
                fast_ok += 1;
                drop(link);
            } else {
                link.target = Some(self.clone());
                if predecessor.add_successor(link) {
                    predecessor.state.lock().subscribe_next = stack.take();
                    *stack = Some(predecessor);
                }
            }
        }
        Self::drain(self.predecessors_done_ok(1 + fast_ok));
    }

    /// Link every publication on `stack`, and every deferred one it reaches in turn, to its
    /// predecessors, so the writer's completion alone settles a waiter's whole chain however
    /// deep the unretired pipeline is. The stack is threaded through `State::subscribe_next`,
    /// so this neither recurses nor allocates.
    fn subscribe(mut stack: Option<Arc<Publication>>) {
        while let Some(node) = stack.take() {
            let deferred = {
                let mut state = node.state.lock();
                stack = state.subscribe_next.take();
                if state.result.is_some()
                    || state.claimed
                    || state.published.is_some()
                    || state.upstream_released
                    || state.deferred_links.is_empty()
                {
                    // `finish()` or a probe linked or settled it meanwhile.
                    continue;
                }
                let deferred = core::mem::take(&mut state.deferred_links);
                // Hold a sentinel (+1) while linking off-lock, as `finish()` does.
                state.remaining += 1 + deferred.len();
                deferred
            };
            node.link_deferred(deferred, &mut stack);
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
        let mut links = {
            let mut state = self.state.lock();
            // A late link is acknowledged only after timestamp writes, the public
            // fence and aggregate membership have all been published off this lock.
            state.published = Some(result);
            let next_phase = if result.is_ok() {
                PHASE_SETTLED_CLEAN
            } else if self.phase.load(Ordering::Relaxed) == PHASE_FAILING_AFTER_SETTLE {
                PHASE_FAILED_AFTER_SETTLE
            } else {
                PHASE_FAILED_PENDING
            };
            self.phase.store(next_phase, Ordering::Release);
            state.successors.take()
        };
        let mut next = links.as_mut();
        while let Some(link) = next {
            link.result = result;
            next = link.next.as_mut();
        }
        links
    }

    fn predecessors_done_ok(&self, count: usize) -> Links {
        let (ready, settled) = {
            let mut state = self.state.lock();
            debug_assert!(state.remaining >= count);
            state.remaining -= count;
            if let Some(ready) = self.claim_locked(&mut state) {
                (Some(ready), None)
            } else if state.remaining == 0
                && !self.has_outputs
                && state.predecessor_error.is_none()
                && !state.upstream_released
                && !state.claimed
            {
                // Every predecessor published cleanly and this command writes
                // no host timestamps, so downstream commands need not wait on
                // or chain behind its GPU execution.
                state.upstream_released = true;
                self.phase.store(PHASE_SETTLED_CLEAN, Ordering::Release);
                (None, state.successors.take())
            } else {
                (None, None)
            }
        };
        if let Some(result) = ready {
            return self.publish(result);
        }
        Self::released_ok(settled)
    }

    fn predecessor_done(&self, result: Result) -> Links {
        if result.is_ok() {
            return self.predecessors_done_ok(1);
        }
        let ready = {
            let mut state = self.state.lock();
            debug_assert!(state.remaining != 0);
            if state.predecessor_error.is_none() {
                state.predecessor_error = Some(PRODUCER_FAILED);
            }
            state.remaining -= 1;
            self.claim_locked(&mut state)
        };
        if let Some(result) = ready {
            return self.publish(result);
        }
        None
    }

    /// Deliver `link` now if this publication has settled, or queue it until it does.
    ///
    /// Returns whether this publication must now be subscribed to its predecessors
    /// ([`Self::subscribe`]): an unfinished timestamp-free publication keeps them deferred
    /// until its own `finish()`, and the queued waiter must not wait for that.
    fn add_successor(&self, mut link: KBox<Link>) -> bool {
        let mut state = self.state.lock();
        let immediate = if let Some(result) = state.published {
            Some(result)
        } else if state.upstream_released {
            Some(Ok(()))
        } else {
            None
        };
        if let Some(result) = immediate {
            drop(state);
            if let Some(target) = link.target.take() {
                Self::drain(target.predecessor_done(result));
            }
            return false;
        }
        link.next = state.successors.take();
        state.successors = Some(link);
        let subscribe = !self.has_outputs
            && !state.subscribe_queued
            && !state.claimed
            && state.result.is_none()
            && !state.deferred_links.is_empty();
        state.subscribe_queued |= subscribe;
        subscribe
    }

    /// Iterative depth-first notification, O(nodes + links), with no stack growth.
    fn drain(mut pending: Links) {
        let mut frames: Links = None;
        loop {
            if let Some(mut link) = pending.take() {
                pending = link.next.take();
                let children = link
                    .target
                    .take()
                    .map_or(None, |target| target.predecessor_done(link.result));
                if children.is_some() {
                    link.resume = pending.take();
                    link.next = frames.take();
                    frames = Some(link);
                    pending = children;
                }
            } else if let Some(mut frame) = frames.take() {
                frames = frame.next.take();
                pending = frame.resume.take();
            } else {
                break;
            }
        }
    }
}

/// Pre-allocated predecessor links held until acceptance. While deferred on the
/// successor, each link keeps `target: None` so no Arc cycle can form; once
/// attached to a predecessor on out-of-order completion, the predecessor owns
/// the link and the successor has already dropped its predecessor references.
pub(crate) struct Prepared {
    target: Arc<Publication>,
    links: KVec<(Arc<Publication>, KBox<Link>)>,
}

impl Prepared {
    pub(crate) fn new<'a>(
        target: Arc<Publication>,
        predecessors: impl Iterator<Item = &'a Arc<Publication>> + Clone,
    ) -> Result<Self> {
        let mut links = KVec::with_capacity(predecessors.clone().count(), GFP_KERNEL)?;
        for predecessor in predecessors {
            let link = KBox::new(Link {
                target: None,
                result: Ok(()),
                next: None,
                resume: None,
                charge: None,
            }, GFP_KERNEL)?;
            links.push((predecessor.clone(), link), GFP_KERNEL)?;
        }
        Ok(Self { target, links })
    }

    /// Charges each link one unit of `budget`, given back when the link is freed (delivered or
    /// dropped unused), not when the publication goes: its queue's frontier keeps that until the
    /// next submission, which may be waiting for these units.
    pub(crate) fn with_charges(mut self, budget: &Arc<crate::g17::queue::budget::Budget>) -> Self {
        for (_, link) in self.links.iter_mut() {
            link.charge = Some(budget.charge(1));
        }
        self
    }

    /// Called after all fallible scheduler setup and before any GPU publication.
    pub(crate) fn activate(self) {
        let attach_now = {
            let mut state = self.target.state.lock();
            debug_assert!(state.remaining == 1 && !state.claimed);
            state.remaining -= 1;
            if state.result.is_some() {
                if self.links.is_empty() {
                    let ready = self.target.claim_locked(&mut state);
                    drop(state);
                    if let Some(result) = ready {
                        Publication::drain(self.target.publish(result));
                    }
                    return;
                }
                state.remaining += 1 + self.links.len();
                Some(self.links)
            } else {
                if self.links.is_empty() && !self.target.has_outputs {
                    state.upstream_released = true;
                    self.target.phase.store(PHASE_SETTLED_CLEAN, Ordering::Release);
                } else {
                    state.deferred_links = self.links;
                }
                None
            }
        };
        if let Some(links) = attach_now {
            self.target.attach_deferred(links);
        }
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
    fn link_units_come_back_once_the_links_are_freed() {
        let contexts = FenceContexts::new(1, c_str!("asahi_pub_charge"), KEY).unwrap();
        let status = Arc::pin_init(VmStatus::new(), GFP_KERNEL).unwrap();
        let budget = crate::g17::queue::budget::Budget::with_limit(1).unwrap();
        let pair = || {
            let (producer, _) = make_pub(&contexts, &status, true);
            let (consumer, _) = make_pub(&contexts, &status, false);
            Prepared::new(producer.clone(), core::iter::empty()).unwrap().activate();
            Prepared::new(consumer.clone(), core::iter::once(&producer))
                .unwrap()
                .with_charges(&budget)
                .activate();
            (producer, consumer)
        };
        // Delivered: the consumer finishes first, so its link waits in the producer's successor
        // list until the producer publishes. The units come back while `consumer` still holds the
        // publication, as its queue's frontier does until the next submission.
        let (producer, consumer) = pair();
        assert!(budget.full());
        consumer.finish(Ok([1, 2, 3, 4]));
        assert!(budget.full());
        producer.finish(Ok([5, 6, 0, 0]));
        assert_eq!(budget.used(), 0);
        // Dropped unused: the producer has published when the consumer finishes.
        let (producer, consumer2) = pair();
        assert!(budget.full());
        producer.finish(Ok([5, 6, 0, 0]));
        consumer2.finish(Ok([1, 2, 3, 4]));
        assert_eq!(budget.used(), 0);
        drop((consumer, consumer2));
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
        assert!(!consumer.is_pending());

        early.finish(Ok([3, 4, 0, 0]));
        assert!(fence_status(&early_fence) > 0);

        let (late, late_fence) = make_pub(&contexts, &status, false);
        Prepared::new(late.clone(), core::iter::once(&consumer)).unwrap().activate();
        late.finish(Ok([5, 6, 0, 0]));
        assert_eq!(fence_status(&late_fence), PRODUCER_FAILED.to_errno());
    }

    #[test]
    fn in_order_writer_finish_drains_zero_deferred_links() {
        let contexts = FenceContexts::new(1, c_str!("asahi_pub_lazy"), KEY).unwrap();
        let status = Arc::pin_init(VmStatus::new(), GFP_KERNEL).unwrap();
        let (producer, prod_fence) = make_pub(&contexts, &status, true);
        Prepared::new(producer.clone(), core::iter::empty()).unwrap().activate();

        let mut consumers = KVec::with_capacity(16, GFP_KERNEL).unwrap();
        for _ in 0..16 {
            let (cons, fence) = make_pub(&contexts, &status, false);
            Prepared::new(cons.clone(), core::iter::once(&producer))
                .unwrap()
                .activate();
            consumers.push((cons, fence), GFP_KERNEL).unwrap();
        }
        // Deferred links stay on each successor; producer has zero eager successors.
        assert!(producer.state.lock().successors.is_none());

        producer.finish(Ok([1, 2, 0, 0]));
        assert!(fence_status(&prod_fence) > 0);
        assert!(producer.is_settled_clean());

        for (cons, fence) in consumers {
            cons.finish(Ok([3, 4, 0, 0]));
            assert!(fence_status(&fence) > 0);
        }
    }

    #[test]
    fn deep_deferred_chain_releases_waiter_when_writer_finishes() {
        let contexts = FenceContexts::new(1, c_str!("asahi_pub_sub"), KEY).unwrap();
        let status = Arc::pin_init(VmStatus::new(), GFP_KERNEL).unwrap();
        let (writer, _) = make_pub(&contexts, &status, true);
        Prepared::new(writer.clone(), core::iter::empty()).unwrap().activate();

        let mut prev = writer.clone();
        let mut nodes = KVec::with_capacity(PENDING_PROBE_DEPTH + 2, GFP_KERNEL).unwrap();
        for _ in 0..(PENDING_PROBE_DEPTH + 2) {
            let (node, _) = make_pub(&contexts, &status, false);
            Prepared::new(node.clone(), core::iter::once(&prev))
                .unwrap()
                .activate();
            prev = node.clone();
            nodes.push(node, GFP_KERNEL).unwrap();
        }
        let (waiter, waiter_fence) = make_pub(&contexts, &status, true);
        Prepared::new(waiter.clone(), core::iter::once(&prev))
            .unwrap()
            .activate();

        waiter.finish(Ok([5, 6, 0, 0]));
        assert_eq!(fence_status(&waiter_fence), 0);
        writer.finish(Ok([1, 2, 0, 0]));
        assert!(fence_status(&waiter_fence) > 0);

        for node in nodes {
            node.finish(Ok([3, 4, 0, 0]));
        }
    }

    #[test]
    fn late_attachment_while_error_publish_in_flight_waits_for_error() {
        let contexts = FenceContexts::new(1, c_str!("asahi_pub_err_win"), KEY).unwrap();
        let status = Arc::pin_init(VmStatus::new(), GFP_KERNEL).unwrap();
        let (producer, _) = make_pub(&contexts, &status, true);
        let (consumer, cons_fence) = make_pub(&contexts, &status, false);
        let (early, early_fence) = make_pub(&contexts, &status, false);
        let (late, late_fence) = make_pub(&contexts, &status, false);

        Prepared::new(producer.clone(), core::iter::empty()).unwrap().activate();
        Prepared::new(consumer.clone(), core::iter::once(&producer)).unwrap().activate();
        Prepared::new(early.clone(), core::iter::once(&consumer)).unwrap().activate();
        Prepared::new(late.clone(), core::iter::once(&consumer)).unwrap().activate();

        producer.finish(Ok([1, 2, 0, 0]));
        assert!(!consumer.is_pending());
        assert!(!early.is_pending());

        // Consumer claims Err(EIO) before `publish()` runs off-lock.
        let claimed = {
            let mut state = consumer.state.lock();
            state.result = Some(Err(EIO));
            consumer.claim_locked(&mut state).unwrap()
        };
        assert_eq!(
            consumer.phase.load(Ordering::Acquire),
            PHASE_FAILING_AFTER_SETTLE
        );
        assert!(consumer.is_pending());
        assert!(!consumer.is_settled_clean());
        assert!(!consumer.failed_after_release());
        assert!(!consumer.state.lock().upstream_released);

        // A probing successor must keep its link until `consumer`'s error fence
        // actually signals, and a late attachment must wait on `state.successors`
        // instead of acknowledging success, while the already-released early
        // successor keeps its clean result.
        assert!(late.is_pending());
        late.finish(Ok([5, 6, 0, 0]));
        assert_eq!(fence_status(&late_fence), 0);
        early.finish(Ok([3, 4, 0, 0]));
        assert!(fence_status(&early_fence) > 0);

        Publication::drain(consumer.publish(claimed));
        assert_eq!(
            consumer.phase.load(Ordering::Acquire),
            PHASE_FAILED_AFTER_SETTLE
        );
        assert!(!consumer.is_pending());
        assert!(consumer.failed_after_release());
        assert_eq!(fence_status(&cons_fence), EIO.to_errno());
        assert_eq!(fence_status(&late_fence), PRODUCER_FAILED.to_errno());
        assert!(fence_status(&early_fence) > 0);
    }

    #[test]
    fn timestamp_free_failing_after_clean_producer_without_probe_clears_pending() {
        let contexts = FenceContexts::new(1, c_str!("asahi_pub_noprobe"), KEY).unwrap();
        let status = Arc::pin_init(VmStatus::new(), GFP_KERNEL).unwrap();
        let (producer, _) = make_pub(&contexts, &status, true);
        let (consumer, cons_fence) = make_pub(&contexts, &status, false);

        Prepared::new(producer.clone(), core::iter::empty()).unwrap().activate();
        Prepared::new(consumer.clone(), core::iter::once(&producer)).unwrap().activate();

        // Producer succeeds; consumer fails without any intervening `is_pending()` probe.
        producer.finish(Ok([1, 2, 0, 0]));
        consumer.finish(Err(ECANCELED));
        assert_eq!(fence_status(&cons_fence), ECANCELED.to_errno());
        assert_eq!(
            consumer.phase.load(Ordering::Acquire),
            PHASE_FAILED_AFTER_SETTLE
        );
        assert!(!consumer.is_pending());
        assert!(consumer.failed_after_release());
    }
}
