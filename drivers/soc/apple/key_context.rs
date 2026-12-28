// SPDX-License-Identifier: GPL-2.0-only OR MIT
//! Kernel-owned authorization, hardware leases and asynchronous disposal.

use crate::{
    key_context_state::{Cleanup, Phase, State},
    key_request as keys,
    key_request::Completion,
    key_wait::Event,
    scrd, SepData,
};
use kernel::alloc::flags::GFP_KERNEL_ACCOUNT;
use kernel::prelude::*;
use kernel::sync::{atomic::Relaxed, Arc, Mutex};
use kernel::workqueue::{impl_has_work, new_work, Work, WorkItem};

pub(crate) const MAX_CONTEXTS: usize = 16;
pub(crate) const MAX_REQUESTS: usize = 32;

/// Owned provisional credential while the capture worker finishes retiring.
/// If publication loses to cancellation, this owner still disposes it once.
pub(crate) struct Credential {
    sep: Arc<SepData>,
    handle: [u8; scrd::SCRD_ACM_HANDLE_LEN],
    transferred: bool,
}

impl Credential {
    pub(crate) fn new(sep: Arc<SepData>, handle: [u8; scrd::SCRD_ACM_HANDLE_LEN]) -> Self {
        Self {
            sep,
            handle,
            transferred: false,
        }
    }

    fn into_handle(mut self) -> [u8; scrd::SCRD_ACM_HANDLE_LEN] {
        self.transferred = true;
        let handle = self.handle;
        crate::image::wipe(&mut self.handle);
        handle
    }
}

impl Drop for Credential {
    fn drop(&mut self) {
        if !self.transferred {
            // A grant that may still authorize keys: a failed delete stops
            // /dev/sep-key until reboot (`delete_context`).
            let _ = crate::key::ContextDelete::delete_context(&*self.sep, &self.handle);
        }
        crate::image::wipe(&mut self.handle);
    }
}

/// `Context::bind` operations: what a bound context may run on its key.
/// Whether a BIND may set the scope: only once, and only before the first
/// AUTH starts. Once authentication has begun (or the context ended) the
/// grant was asked for without that scope, so narrowing it later is
/// refused rather than taken to cover what is already authorized.
fn bind_admitted(phase: Phase, bound: bool) -> Result {
    if phase != Phase::New || bound {
        return Err(EBUSY);
    }
    Ok(())
}

/// Whether `caller` (an effective uid) may use a context `owner` made: only
/// the same effective uid, root included. Root may make a context for any
/// user, but cannot use one another uid made.
fn owner_admits(owner: u32, caller: u32) -> Result {
    if owner == caller {
        Ok(())
    } else {
        Err(EPERM)
    }
}

/// The longest a context's one authentication lasts (`SEP_KEY_CTX_LIFETIME_MAX`).
pub(crate) const LIFETIME_MAX_S: u32 = 12 * 3600;

/// A context's lifetime in nanoseconds: 1 s up to `LIFETIME_MAX_S`. A zero
/// lifetime is refused rather than read as "no expiry", so the ceiling
/// always holds.
pub(crate) fn lifetime_ns(lifetime_s: u32) -> Result<u64> {
    if !(1..=LIFETIME_MAX_S).contains(&lifetime_s) {
        return Err(EINVAL);
    }
    Ok(u64::from(lifetime_s) * 1_000_000_000)
}

pub(crate) const SCOPE_SIGN: u32 = 1;
pub(crate) const SCOPE_DECRYPT: u32 = 2;

/// The one key a bound context may use, and how. A vault session bound to
/// its item key for decryption cannot then decrypt a passkey's secret or sign
/// with another key, however long it lives.
struct Scope {
    record: KVec<u8>,
    ops: u32,
}

impl Scope {
    fn new(record: KVec<u8>, ops: u32) -> Result<Self> {
        if ops == 0 || ops & !(SCOPE_SIGN | SCOPE_DECRYPT) != 0 {
            return Err(EINVAL);
        }
        Ok(Self { record, ops })
    }

    /// Whether `op` on the key `record` is within this scope.
    fn allows(&self, record: &[u8], op: u32) -> bool {
        self.record.as_slice() == record && self.ops & op != 0
    }
}

/// Whether `(record, op)` is allowed by `scope` in `phase`.
///
/// While `phase == Phase::New` and `scope` is still unset, `Context::bind()`
/// may still narrow the context concurrently before authentication starts.
/// Refusing `(Phase::New, None)` with `denial` (`EKEYREVOKED`) closes the
/// bind/execute TOCTOU window while preserving `EPERM` for out-of-scope bound
/// requests and leaving post-`New` lifecycle checks to `register()`/`acquire()`.
fn scope_admits(
    phase: Phase,
    scope: Option<&Scope>,
    denial: Error,
    record: &[u8],
    op: u32,
) -> Result {
    match scope {
        Some(scope) if !scope.allows(record, op) => Err(EPERM),
        Some(_) => Ok(()),
        None if phase == Phase::New => Err(denial),
        None => Ok(()),
    }
}

/// Whether a context's device domain is still live: driver not shutting down,
/// not suspending, and still on the generation the context was created under.
fn domain_admits(
    shutting_down: bool,
    suspending: bool,
    generation: u64,
    current_generation: u64,
) -> Result {
    if shutting_down || suspending || generation != current_generation {
        return Err(ENODEV);
    }
    Ok(())
}

/// Outcome of checking whether an authorized context may admit or deliver work.
/// When `Expired`, the context was transitioned to `Phase::Revoking` with
/// `EKEYEXPIRED` and the caller must wake waiters and schedule cleanup after
/// dropping `inner`.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum ActiveCheck {
    Active,
    Denied(Error),
    Expired,
}

struct Grant([u8; scrd::SCRD_ACM_HANDLE_LEN]);
impl Drop for Grant {
    fn drop(&mut self) {
        crate::image::wipe(&mut self.0);
    }
}

struct Inner {
    life: State,
    grant: Option<Grant>,
    deliveries: KVec<Arc<Completion>>,
    ids: keys::RequestIds,
    closing: bool,
    /// When the matched grant stops authorizing (monotonic ns); 0 never.
    expires_ns: u64,
    scope: Option<Scope>,
}

impl Inner {
    fn new() -> Self {
        Self {
            life: State::new(),
            grant: None,
            deliveries: KVec::new(),
            ids: keys::RequestIds::new(),
            closing: false,
            expires_ns: 0,
            scope: None,
        }
    }

    fn denial_reason(&self) -> Error {
        self.life.reason.unwrap_or(EKEYREVOKED)
    }

    fn is_expired(&self, now_ns: u64) -> bool {
        self.expires_ns != 0 && now_ns >= self.expires_ns
    }

    fn mark_revoke(&mut self, reason: Error) {
        self.life.revoke(reason);
        for delivery in &self.deliveries {
            let _ = delivery.cancel(reason);
        }
    }

    fn finish_auth(
        &mut self,
        result: Result<(Grant, Result)>,
        domain: Result,
        failed: bool,
        is_live: impl FnOnce() -> bool,
        now_ns: u64,
        lifetime_ns: u64,
        complete: impl FnOnce(Result<keys::Output>) -> bool,
    ) {
        let status = match result {
            Ok((grant, status)) => {
                self.grant = Some(grant);
                if let Err(error) = domain {
                    Err(error)
                } else if failed {
                    Err(EIO)
                } else if is_live() {
                    status
                } else {
                    Err(ECANCELED)
                }
            }
            Err(error) => Err(error),
        };
        if self.life.authenticated(status) {
            self.expires_ns = now_ns.saturating_add(lifetime_ns);
            if !complete(Ok(keys::Output::Authenticated)) {
                self.life.revoke(ECANCELED);
            }
        } else {
            complete(Err(status
                .err()
                .or(self.life.reason)
                .unwrap_or(EKEYREVOKED)));
        }
    }

    fn check_active(&mut self, domain: Result, failed: bool, now_ns: u64) -> ActiveCheck {
        if let Err(error) = domain {
            return ActiveCheck::Denied(error);
        }
        if failed {
            return ActiveCheck::Denied(EIO);
        }
        if !self.life.claim_allowed() {
            return ActiveCheck::Denied(self.denial_reason());
        }
        if self.is_expired(now_ns) {
            self.mark_revoke(EKEYEXPIRED);
            return ActiveCheck::Expired;
        }
        ActiveCheck::Active
    }

    fn claim_delivery<T>(
        &mut self,
        domain: Result,
        failed: bool,
        now_ns: u64,
        finish: impl FnOnce(Option<Error>) -> Result<T>,
    ) -> (Result<T>, bool) {
        let (veto, expired) = match self.check_active(domain, failed, now_ns) {
            ActiveCheck::Active => (None, false),
            ActiveCheck::Denied(error) => (Some(error), false),
            ActiveCheck::Expired => (Some(EKEYEXPIRED), true),
        };
        (finish(veto), expired)
    }
}

#[pin_data]
pub(crate) struct Context {
    pub(crate) sep: Arc<SepData>,
    generation: u64,
    /// The user whose bag this context authorizes keys under: its match runs
    /// in that user's domain, and the bag's lock revokes it. None for the
    /// identity bag's biometric keys.
    pub(crate) bag: Option<u32>,
    /// The effective uid that made the context (`SEP_KEY_CTX_NEW`). Every
    /// request on it, or naming it, from another effective uid is refused
    /// (`check_owner`): its descriptor passed or inherited across users
    /// authorizes nothing.
    owner_euid: u32,
    /// How long one authentication authorizes, from that authentication.
    lifetime_ns: u64,
    #[pin]
    inner: Mutex<Inner>,
    changed: Event,
    #[pin]
    work: Work<Context>,
}

impl_has_work! { impl HasWork<Self> for Context { self.work } }

/// Only a running hardware use retains this lease; user copying never does.
pub(crate) struct Lease<'a> {
    context: &'a Arc<Context>,
    grant: Grant,
}
impl Lease<'_> {
    pub(crate) fn handle(&self) -> &[u8; scrd::SCRD_ACM_HANDLE_LEN] {
        &self.grant.0
    }
}
impl Drop for Lease<'_> {
    fn drop(&mut self) {
        self.context.inner.lock().life.release();
        self.context.changed.wake();
        self.context.schedule();
    }
}

impl Context {
    pub(crate) fn new(
        sep: Arc<SepData>,
        expected_generation: u64,
        bag: Option<u32>,
        owner_euid: u32,
        lifetime_s: u32,
    ) -> Result<Arc<Self>> {
        let mut contexts = sep.key_contexts.lock();
        if sep.shutting_down.load(Relaxed) || sep.suspending.load(Relaxed) {
            return Err(ENODEV);
        }
        if expected_generation != sep.key_context_generation.load(Relaxed) {
            return Err(ENODEV);
        }
        if contexts.len() >= MAX_CONTEXTS {
            return Err(ENOSPC);
        }
        let lifetime_ns = lifetime_ns(lifetime_s)?;
        let owner = sep.clone();
        let context = Arc::pin_init(
            try_pin_init!(Self {
                sep: owner,
                generation: expected_generation,
                bag,
                owner_euid,
                lifetime_ns,
                inner <- kernel::new_mutex!(Inner::new()),
                changed: Event::new()?,
                work <- new_work!("sep_context_cleanup"),
            }),
            GFP_KERNEL_ACCOUNT,
        )?;
        contexts.push(context.clone(), GFP_KERNEL_ACCOUNT)?;
        Ok(context)
    }

    pub(crate) fn check_domain(&self) -> Result {
        domain_admits(
            self.sep.shutting_down.load(Relaxed),
            self.sep.suspending.load(Relaxed),
            self.generation,
            self.sep.key_context_generation.load(Relaxed),
        )
    }

    fn schedule(self: &Arc<Self>) {
        // Shutdown takes this same registry lock before draining the queue.
        let _contexts = self.sep.key_contexts.lock();
        if self.sep.shutting_down.load(Relaxed) {
            return;
        }
        {
            let inner = self.inner.lock();
            if inner.life.phase != Phase::Revoking && !inner.closing {
                return;
            }
        }
        let _ = self.sep.key_context_queue.enqueue(self.clone());
    }

    /// Limits the context to one key record and the `SCOPE_*` operations in
    /// `ops`. Only once, and only before it is authenticated: a scope cannot
    /// widen what an existing authorization covers.
    pub(crate) fn bind(&self, record: KVec<u8>, ops: u32) -> Result {
        let scope = Scope::new(record, ops)?;
        let mut inner = self.inner.lock();
        bind_admitted(inner.life.phase, inner.scope.is_some())?;
        inner.scope = Some(scope);
        Ok(())
    }

    /// Refuses a caller whose effective uid did not make the context.
    pub(crate) fn check_owner(&self) -> Result {
        owner_admits(self.owner_euid, crate::shim::current_euid())
    }

    /// Refuses a key or an operation outside a bound context's scope, and
    /// refuses an unbound context while still in `Phase::New` (before `bind()`
    /// is closed by authentication).
    pub(crate) fn in_scope(&self, record: &[u8], op: u32) -> Result {
        let inner = self.inner.lock();
        scope_admits(
            inner.life.phase,
            inner.scope.as_ref(),
            inner.denial_reason(),
            record,
            op,
        )
    }

    pub(crate) fn authenticate(&self, id: u64, completion: &Arc<Completion>) -> Result {
        let mut inner = self.inner.lock();
        inner.ids.check(id)?;
        inner
            .deliveries
            .push(completion.clone(), GFP_KERNEL_ACCOUNT)?;
        if let Err(error) = inner.life.authenticate() {
            inner.deliveries.pop();
            return Err(error);
        }
        inner.ids.admit(id)
    }

    pub(crate) fn finish_auth(
        self: &Arc<Self>,
        completion: &Completion,
        result: Result<(Credential, Result)>,
    ) {
        let mut inner = self.inner.lock();
        let result = result.map(|(credential, status)| (Grant(credential.into_handle()), status));
        inner.finish_auth(
            result,
            self.check_domain(),
            self.sep.key_context_failed.load(Relaxed),
            || completion.is_live(),
            crate::shim::monotonic_ns(),
            self.lifetime_ns,
            |out| completion.complete(out),
        );
        drop(inner);
        self.changed.wake();
        self.schedule();
    }

    pub(crate) fn register(self: &Arc<Self>, completion: &Arc<Completion>) -> Result {
        let mut inner = self.inner.lock();
        match inner.check_active(
            self.check_domain(),
            self.sep.key_context_failed.load(Relaxed),
            crate::shim::monotonic_ns(),
        ) {
            ActiveCheck::Active => {}
            ActiveCheck::Denied(error) => return Err(error),
            ActiveCheck::Expired => {
                drop(inner);
                self.changed.wake();
                self.schedule();
                return Err(EKEYEXPIRED);
            }
        }
        if inner.deliveries.len() >= MAX_REQUESTS {
            return Err(EBUSY);
        }
        inner
            .deliveries
            .push(completion.clone(), GFP_KERNEL_ACCOUNT)?;
        Ok(())
    }

    pub(crate) fn forget(&self, completion: &Arc<Completion>) {
        self.inner
            .lock()
            .deliveries
            .retain(|active| !Arc::ptr_eq(active, completion));
    }

    pub(crate) fn acquire(self: &Arc<Self>) -> Result<Lease<'_>> {
        let mut inner = self.inner.lock();
        match inner.check_active(
            self.check_domain(),
            self.sep.key_context_failed.load(Relaxed),
            crate::shim::monotonic_ns(),
        ) {
            ActiveCheck::Active => {}
            ActiveCheck::Denied(error) => return Err(error),
            ActiveCheck::Expired => {
                drop(inner);
                self.changed.wake();
                self.schedule();
                return Err(EKEYEXPIRED);
            }
        }
        let grant = Grant(inner.grant.as_ref().ok_or(EKEYREVOKED)?.0);
        inner.life.acquire()?;
        Ok(Lease {
            context: self,
            grant,
        })
    }

    pub(crate) fn claim(self: &Arc<Self>, completion: &Arc<Completion>) -> Result<keys::Output> {
        let mut inner = self.inner.lock();
        // Lock order is context then delivery. Nothing holds either at copyout.
        let (result, expired) = inner.claim_delivery(
            self.check_domain(),
            self.sep.key_context_failed.load(Relaxed),
            crate::shim::monotonic_ns(),
            |veto| {
                if let Some(reason) = veto {
                    let _ = completion.cancel(reason);
                }
                completion.claim()
            },
        );
        inner
            .deliveries
            .retain(|active| !Arc::ptr_eq(active, completion));
        drop(inner);
        if expired {
            self.changed.wake();
            self.schedule();
        }
        result
    }

    pub(crate) fn mark_revoke(&self, reason: Error) {
        {
            let mut inner = self.inner.lock();
            inner.mark_revoke(reason);
        }
        self.changed.wake();
    }

    pub(crate) fn revoke(self: &Arc<Self>, reason: Error) {
        self.mark_revoke(reason);
        self.schedule();
    }

    pub(crate) fn wait_revoke(&self, deadline_ns: u64) -> Result {
        loop {
            let sequence = self.changed.sequence();
            if let Some(result) = self.inner.lock().life.revocation_result() {
                return result;
            }
            if crate::shim::monotonic_ns() >= deadline_ns {
                return Err(ETIMEDOUT);
            }
            self.changed.wait(sequence, deadline_ns)?;
        }
    }

    pub(crate) fn cancel(self: &Arc<Self>, id: u64) -> Result {
        let mut inner = self.inner.lock();
        if inner.ids.cancel_ahead(id)? {
            return Ok(());
        }
        if id != inner.ids.last() {
            return Err(ENOENT);
        }
        if inner.life.phase == Phase::Authorized {
            return Err(EALREADY);
        }
        if inner.life.phase != Phase::Authenticating {
            return Err(ENOENT);
        }
        // Publish authorization and cancel under the same context -> delivery
        // lock order. Cancel cannot report success after a grant was published.
        inner.deliveries.first().ok_or(ENOENT)?.cancel(ECANCELED)?;
        inner.life.revoke(ECANCELED);
        for delivery in &inner.deliveries {
            let _ = delivery.cancel(ECANCELED);
        }
        drop(inner);
        self.changed.wake();
        self.schedule();
        Ok(())
    }

    pub(crate) fn query(&self) -> (u32, u32, i32) {
        let inner = self.inner.lock();
        (
            inner.life.phase as u32,
            inner.life.cleanup as u32,
            inner.life.reason.map_or(0, Error::to_errno),
        )
    }

    pub(crate) fn close(self: &Arc<Self>) {
        self.inner.lock().closing = true;
        self.revoke(EKEYREVOKED);
    }

    fn cleanup(&self) {
        let grant = {
            let mut inner = self.inner.lock();
            if !inner.life.claim_cleanup() {
                return;
            }
            inner.grant.take()
        };
        let result = if let Some(grant) = grant {
            // Cleanup shares the ordered command lane; SCRD serializes packets.
            // A failed delete latches /dev/sep-key off (`delete_context`).
            crate::key::ContextDelete::delete_context(&*self.sep, &grant.0)
        } else if self.sep.key_context_failed.load(Relaxed) {
            Err(EIO)
        } else {
            Ok(())
        };
        self.inner.lock().life.disposed(result);
        self.changed.wake();
    }
}

impl WorkItem for Context {
    type Pointer = Arc<Self>;
    fn run(this: Arc<Self>) {
        this.cleanup();
        // Lock order: registry then context. Remove only after disposal; NEW
        // and closing contexts both count against the per-provider bound.
        let mut contexts = this.sep.key_contexts.lock();
        let inner = this.inner.lock();
        if inner.closing && inner.life.phase == Phase::Dead && inner.life.cleanup != Cleanup::Failed
        {
            contexts.retain(|context| !Arc::ptr_eq(context, &this));
        }
    }
}

impl SepData {
    fn context_snapshot(&self) -> [Option<Arc<Context>>; MAX_CONTEXTS] {
        let contexts = self.key_contexts.lock();
        let mut snapshot = core::array::from_fn(|_| None);
        for (slot, context) in snapshot.iter_mut().zip(contexts.iter()) {
            *slot = Some(context.clone());
        }
        snapshot
    }

    /// The bag of `uid` locked: its contexts stop authorizing at once.
    pub(crate) fn revoke_bag_contexts(&self, uid: u32) {
        for context in self.context_snapshot().into_iter().flatten() {
            if context.bag == Some(uid) {
                context.revoke(EKEYREVOKED);
            }
        }
    }

    /// A suspend: every context ends (EKEYREVOKED), as when its bag locks.
    /// Files stay usable: NEW refuses while `suspending` is set, under the
    /// registry lock this snapshot takes, so none can start unrevoked.
    pub(crate) fn revoke_contexts_for_sleep(&self) {
        for context in self.context_snapshot().into_iter().flatten() {
            context.revoke(EKEYREVOKED);
        }
    }

    /// The driver stops: every context ends, and every file open now refuses
    /// context requests (ENODEV).
    pub(crate) fn revoke_key_contexts(&self, reason: Error) {
        self.key_context_generation.fetch_add(1, Relaxed);
        for context in self.context_snapshot().into_iter().flatten() {
            context.revoke(reason);
        }
    }

    pub(crate) fn drain_key_contexts(&self, deadline_ns: u64) -> Result {
        for context in self.context_snapshot().into_iter().flatten() {
            // Disposal failure poisons a physically idle provider. It does not
            // justify preventing sleep once every command/user has drained.
            match context.wait_revoke(deadline_ns) {
                Err(error) if error == EIO => {}
                result => result?,
            }
        }
        Ok(())
    }

    pub(crate) fn remove_key_contexts(&self) {
        // Shutdown has stopped every producer and the key worker was flushed.
        // Queue the final disposals before draining this dedicated queue.
        for context in self.context_snapshot().into_iter().flatten() {
            context.mark_revoke(ENODEV);
            let _ = self.key_context_queue.enqueue(context);
        }
        self.key_context_queue.drain();
        self.key_contexts.lock().clear();
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_key_context_scope)]
mod tests {
    use super::*;

    fn record(bytes: &[u8]) -> KVec<u8> {
        let mut out = KVec::new();
        out.extend_from_slice(bytes, GFP_KERNEL).unwrap();
        out
    }

    #[test]
    fn bind_comes_once_and_before_auth() {
        assert!(bind_admitted(Phase::New, false).is_ok());
        assert_eq!(bind_admitted(Phase::New, true), Err(EBUSY));
        for phase in [
            Phase::Authenticating,
            Phase::Authorized,
            Phase::Revoking,
            Phase::Dead,
        ] {
            assert_eq!(bind_admitted(phase, false), Err(EBUSY));
        }
    }

    #[test]
    fn only_the_creator_uses_a_context() {
        assert!(owner_admits(1001, 1001).is_ok());
        assert_eq!(owner_admits(1001, 1000), Err(EPERM));
        // Root made it: another user may not use it, and root may not use
        // a user's.
        assert_eq!(owner_admits(0, 1001), Err(EPERM));
        assert_eq!(owner_admits(1001, 0), Err(EPERM));
    }

    #[test]
    fn a_lifetime_is_bounded_and_never_zero() {
        assert!(lifetime_ns(0).is_err());
        assert_eq!(lifetime_ns(1).unwrap(), 1_000_000_000);
        assert_eq!(
            lifetime_ns(LIFETIME_MAX_S).unwrap(),
            u64::from(LIFETIME_MAX_S) * 1_000_000_000
        );
        assert!(lifetime_ns(LIFETIME_MAX_S + 1).is_err());
    }

    #[test]
    fn a_scope_names_known_operations() {
        assert!(Scope::new(record(b"key"), 0).is_err());
        assert!(Scope::new(record(b"key"), 4).is_err());
        assert!(Scope::new(record(b"key"), SCOPE_SIGN | 4).is_err());
        assert!(Scope::new(record(b"key"), SCOPE_SIGN | SCOPE_DECRYPT).is_ok());
    }

    #[test]
    fn a_scope_allows_only_its_key_and_operations() {
        let scope = Scope::new(record(b"vault key"), SCOPE_DECRYPT).unwrap();
        assert!(scope.allows(b"vault key", SCOPE_DECRYPT));
        assert!(!scope.allows(b"vault key", SCOPE_SIGN));
        assert!(!scope.allows(b"passkey key", SCOPE_DECRYPT));
        assert!(!scope.allows(b"vault ke", SCOPE_DECRYPT));
        let both = Scope::new(record(b"k"), SCOPE_SIGN | SCOPE_DECRYPT).unwrap();
        assert!(both.allows(b"k", SCOPE_SIGN) && both.allows(b"k", SCOPE_DECRYPT));
    }

    #[test]
    fn scope_admits_rejects_unbound_phase_new_and_enforces_bound_scope() {
        let inner = Inner::new();
        assert_eq!(
            scope_admits(
                inner.life.phase,
                inner.scope.as_ref(),
                inner.denial_reason(),
                b"unauthorized key",
                SCOPE_DECRYPT,
            ),
            Err(EKEYREVOKED)
        );

        // Once phase leaves Phase::New, bind() is permanently closed so an
        // unbound context passes scope_admits and defers to check_active().
        for phase in [
            Phase::Authenticating,
            Phase::Authorized,
            Phase::Revoking,
            Phase::Dead,
        ] {
            assert_eq!(
                scope_admits(phase, None, EKEYREVOKED, b"any key", SCOPE_SIGN),
                Ok(())
            );
        }

        // A bound scope enforces exact key record and op across all phases.
        let scope = Scope::new(record(b"key_a"), SCOPE_DECRYPT).unwrap();
        for phase in [
            Phase::New,
            Phase::Authenticating,
            Phase::Authorized,
            Phase::Revoking,
            Phase::Dead,
        ] {
            assert_eq!(
                scope_admits(phase, Some(&scope), EKEYREVOKED, b"key_a", SCOPE_DECRYPT),
                Ok(())
            );
            assert_eq!(
                scope_admits(phase, Some(&scope), EKEYREVOKED, b"key_a", SCOPE_SIGN),
                Err(EPERM)
            );
            assert_eq!(
                scope_admits(phase, Some(&scope), EKEYREVOKED, b"key_b", SCOPE_DECRYPT),
                Err(EPERM)
            );
        }
    }

    fn fake_grant() -> Grant {
        Grant([0x5a; scrd::SCRD_ACM_HANDLE_LEN])
    }

    fn authorized_inner(now_ns: u64, lifetime_s: u32) -> Inner {
        let mut inner = Inner::new();
        assert_eq!(inner.life.authenticate(), Ok(()));
        let mut delivered = None;
        inner.finish_auth(
            Ok((fake_grant(), Ok(()))),
            Ok(()),
            false,
            || true,
            now_ns,
            lifetime_ns(lifetime_s).unwrap(),
            |out| {
                delivered = Some(out);
                true
            },
        );
        assert!(matches!(delivered, Some(Ok(keys::Output::Authenticated))));
        assert!(inner.life.phase == Phase::Authorized);
        inner
    }

    #[test]
    fn domain_admits_only_live_matching_generation() {
        assert_eq!(domain_admits(false, false, 3, 3), Ok(()));
        assert_eq!(domain_admits(true, false, 3, 3), Err(ENODEV));
        assert_eq!(domain_admits(false, true, 3, 3), Err(ENODEV));
        assert_eq!(domain_admits(false, false, 3, 4), Err(ENODEV));
    }

    #[test]
    fn finish_auth_refuses_dead_domain_failed_latch_and_revoked_context() {
        // Domain invalidation during auth retains the grant for async cleanup,
        // revokes with ENODEV, and never transitions to Authorized.
        let mut inner = Inner::new();
        assert_eq!(inner.life.authenticate(), Ok(()));
        let mut live_checked = false;
        let mut out = None;
        inner.finish_auth(
            Ok((fake_grant(), Ok(()))),
            Err(ENODEV),
            false,
            || {
                live_checked = true;
                true
            },
            1_000,
            1_000_000_000,
            |res| {
                out = Some(res);
                true
            },
        );
        assert!(!live_checked);
        assert!(inner.grant.is_some());
        assert!(inner.life.phase == Phase::Revoking);
        assert_eq!(inner.life.reason, Some(ENODEV));
        assert_eq!(inner.expires_ns, 0);
        assert_eq!(out.unwrap().err(), Some(ENODEV));

        // Latched key_context_failed revokes with EIO.
        let mut inner = Inner::new();
        assert_eq!(inner.life.authenticate(), Ok(()));
        let mut out = None;
        inner.finish_auth(
            Ok((fake_grant(), Ok(()))),
            Ok(()),
            true,
            || true,
            1_000,
            1_000_000_000,
            |res| {
                out = Some(res);
                true
            },
        );
        assert!(inner.grant.is_some());
        assert!(inner.life.phase == Phase::Revoking);
        assert_eq!(inner.life.reason, Some(EIO));
        assert_eq!(inner.expires_ns, 0);
        assert_eq!(out.unwrap().err(), Some(EIO));

        // Context revoked mid-auth preserves its original revocation reason
        // while keeping the grant for disposal.
        let mut inner = Inner::new();
        assert_eq!(inner.life.authenticate(), Ok(()));
        inner.life.revoke(ENODEV);
        let mut out = None;
        inner.finish_auth(
            Ok((fake_grant(), Ok(()))),
            Ok(()),
            false,
            || true,
            1_000,
            1_000_000_000,
            |res| {
                out = Some(res);
                true
            },
        );
        assert!(inner.grant.is_some());
        assert!(inner.life.phase == Phase::Revoking);
        assert_eq!(inner.life.reason, Some(ENODEV));
        assert_eq!(inner.expires_ns, 0);
        assert_eq!(out.unwrap().err(), Some(ENODEV));

        // Completion rejection on publish revokes the context with ECANCELED.
        let mut inner = Inner::new();
        assert_eq!(inner.life.authenticate(), Ok(()));
        inner.finish_auth(
            Ok((fake_grant(), Ok(()))),
            Ok(()),
            false,
            || true,
            1_000,
            1_000_000_000,
            |_| false,
        );
        assert!(inner.grant.is_some());
        assert!(inner.life.phase == Phase::Revoking);
        assert_eq!(inner.life.reason, Some(ECANCELED));
    }

    #[test]
    fn active_check_enforces_domain_failed_expiry_and_revocation_reason() {
        let mut fresh = Inner::new();
        assert_eq!(
            fresh.check_active(Ok(()), false, 100),
            ActiveCheck::Denied(EKEYREVOKED)
        );
        assert_eq!(fresh.life.authenticate(), Ok(()));
        assert_eq!(
            fresh.check_active(Ok(()), false, 100),
            ActiveCheck::Denied(EKEYREVOKED)
        );

        let start = 10_000;
        let expiry = start + lifetime_ns(1).unwrap();
        let mut inner = authorized_inner(start, 1);
        assert_eq!(inner.expires_ns, expiry);

        // Active right up to the nanosecond before expiry.
        assert_eq!(
            inner.check_active(Ok(()), false, expiry - 1),
            ActiveCheck::Active
        );
        // Domain and latch checks fail closed without mutating lifecycle state.
        assert_eq!(
            inner.check_active(Err(ENODEV), false, expiry - 1),
            ActiveCheck::Denied(ENODEV)
        );
        assert_eq!(
            inner.check_active(Ok(()), true, expiry - 1),
            ActiveCheck::Denied(EIO)
        );
        assert!(inner.life.phase == Phase::Authorized);

        // At the expiry boundary, transitions to Revoking(EKEYEXPIRED).
        assert_eq!(
            inner.check_active(Ok(()), false, expiry),
            ActiveCheck::Expired
        );
        assert!(inner.life.phase == Phase::Revoking);
        assert_eq!(inner.life.reason, Some(EKEYEXPIRED));

        // Subsequent checks keep EKEYEXPIRED rather than falling back to
        // EKEYREVOKED, both while Revoking and once Dead.
        assert_eq!(
            inner.check_active(Ok(()), false, expiry + 1),
            ActiveCheck::Denied(EKEYEXPIRED)
        );
        assert!(inner.life.claim_cleanup());
        inner.life.disposed(Ok(()));
        assert!(inner.life.phase == Phase::Dead);
        assert_eq!(
            inner.check_active(Ok(()), false, expiry + 2),
            ActiveCheck::Denied(EKEYEXPIRED)
        );

        // A context revoked before expiry keeps its original reason even after
        // its expiry timestamp passes.
        let mut revoked = authorized_inner(start, 1);
        revoked.mark_revoke(EIO);
        assert_eq!(
            revoked.check_active(Ok(()), false, expiry + 500),
            ActiveCheck::Denied(EIO)
        );
        assert_eq!(revoked.life.reason, Some(EIO));
    }

    fn claim_state(
        inner: &mut Inner,
        res: &mut crate::key_result::State,
        domain: Result,
        failed: bool,
        now_ns: u64,
    ) -> (Result<keys::Output>, bool) {
        inner.claim_delivery(domain, failed, now_ns, |veto| {
            if let Some(reason) = veto {
                let _ = res.cancel(reason);
            }
            res.claim()
        })
    }

    #[test]
    fn claim_delivery_enforces_expiry_reason_domain_and_failed_latch() {
        let start = 50_000;
        let expiry = start + lifetime_ns(1).unwrap();

        // Active before expiry delivers the completed result.
        let mut active = authorized_inner(start, 1);
        let mut res = crate::key_result::State::Pending;
        assert!(res.complete(Ok(keys::Output::Authenticated), false));
        let (out, expired) = claim_state(&mut active, &mut res, Ok(()), false, expiry - 1);
        assert!(!expired);
        assert!(matches!(out, Ok(keys::Output::Authenticated)));

        // Claiming at/after expiry revokes with EKEYEXPIRED and blocks output.
        let mut expiring = authorized_inner(start, 1);
        let mut res = crate::key_result::State::Pending;
        assert!(res.complete(Ok(keys::Output::Authenticated), false));
        let (out, expired) = claim_state(&mut expiring, &mut res, Ok(()), false, expiry);
        assert!(expired);
        assert_eq!(out.err(), Some(EKEYEXPIRED));
        assert!(expiring.life.phase == Phase::Revoking);
        assert_eq!(expiring.life.reason, Some(EKEYEXPIRED));

        // Already-revoked context preserves its reason on claim veto.
        for reason in [EKEYEXPIRED, ECANCELED, EIO, ENODEV, EKEYREVOKED] {
            let mut revoked = authorized_inner(start, 1);
            revoked.mark_revoke(reason);
            let mut res = crate::key_result::State::Pending;
            assert!(res.complete(Ok(keys::Output::Authenticated), false));
            let (out, expired) = claim_state(&mut revoked, &mut res, Ok(()), false, start + 1);
            assert!(!expired);
            assert_eq!(out.err(), Some(reason));
        }

        // An existing terminal error on the completion is never overwritten.
        let mut revoked = authorized_inner(start, 1);
        revoked.mark_revoke(EKEYREVOKED);
        let mut res = crate::key_result::State::Pending;
        assert!(res.complete(Err(EACCES), false));
        let (out, expired) = claim_state(&mut revoked, &mut res, Ok(()), false, start + 1);
        assert!(!expired);
        assert_eq!(out.err(), Some(EACCES));

        // Domain loss and failed latch veto delivery without marking expired.
        let mut live = authorized_inner(start, 1);
        let mut res = crate::key_result::State::Pending;
        assert!(res.complete(Ok(keys::Output::Authenticated), false));
        let (out, expired) = claim_state(&mut live, &mut res, Err(ENODEV), false, start + 1);
        assert!(!expired);
        assert_eq!(out.err(), Some(ENODEV));
        assert!(live.life.phase == Phase::Authorized);

        let mut res = crate::key_result::State::Pending;
        assert!(res.complete(Ok(keys::Output::Authenticated), false));
        let (out, expired) = claim_state(&mut live, &mut res, Ok(()), true, start + 1);
        assert!(!expired);
        assert_eq!(out.err(), Some(EIO));
        assert!(live.life.phase == Phase::Authorized);
    }
}
