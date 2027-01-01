// SPDX-License-Identifier: GPL-2.0-only OR MIT
//! Bounded FIFO for context operations that need no sensor lease.

use crate::{key_request::Input, key_request::Request, SepData};
use kernel::alloc::flags::GFP_KERNEL_ACCOUNT;
use kernel::prelude::*;
use kernel::sync::{
    atomic::{Acquire, Relaxed, Release},
    Arc,
};

pub(crate) const MAX_COMMANDS: usize = 32;

#[derive(Debug, PartialEq, Eq)]
enum QueueWait {
    Return(Result),
    Sleep,
}

fn context_command_start(
    shutting_down: bool,
    suspending: bool,
    live: Result,
    begin_capture: impl FnOnce() -> bool,
) -> Result {
    if shutting_down || suspending {
        return Err(ENODEV);
    }
    live?;
    if !begin_capture() {
        return Err(ENODEV);
    }
    Ok(())
}

fn queue_key_step(
    result: Result,
    waited_ms: u32,
    shutting_down: bool,
    suspending: bool,
    live: Result,
    signal_pending: bool,
    capture_ending: impl FnOnce() -> bool,
) -> QueueWait {
    if !matches!(result, Err(error) if error == EBUSY) {
        return QueueWait::Return(result);
    }
    if shutting_down {
        return QueueWait::Return(Err(ENODEV));
    }
    if suspending {
        return QueueWait::Return(Err(EBUSY));
    }
    if let Err(error) = live {
        return QueueWait::Return(Err(error));
    }
    if signal_pending {
        return QueueWait::Return(Err(EINTR));
    }
    if waited_ms < crate::WORKER_EXIT_WAIT_MS && capture_ending() {
        QueueWait::Sleep
    } else {
        QueueWait::Return(Err(EBUSY))
    }
}

fn execute_key_auth<C>(
    check_live: impl FnOnce() -> Result,
    check_domain: impl FnOnce() -> Result,
    capture_begin: impl FnOnce() -> bool,
    authorize: impl FnOnce() -> Result<C>,
    finish_key: impl FnOnce(),
    finish_auth: impl FnOnce(Result<C>),
    capture_end: impl FnOnce(),
    retire: impl FnOnce(),
) {
    let mut capture_active = false;
    let result = (|| {
        check_live()?;
        check_domain()?;
        if !capture_begin() {
            return Err(ENODEV);
        }
        capture_active = true;
        authorize()
    })();
    // Release sensor ownership before publishing completion so an immediate
    // /dev/sep-bio open or follow-up auth sees the sensor idle, while keeping
    // the suspend-drain capture count active across finish_auth() until any
    // provisional credential has been transferred and cleanup queued.
    finish_key();
    finish_auth(result);
    if capture_active {
        capture_end();
    }
    retire();
}

pub(crate) struct State {
    requests: KVec<Arc<Request>>,
}

impl State {
    pub(crate) fn new() -> Self {
        Self {
            requests: KVec::new(),
        }
    }

    fn admit(&mut self, request: Arc<Request>) -> Result {
        if self.requests.len() >= MAX_COMMANDS {
            return Err(EBUSY);
        }
        self.requests.push(request, GFP_KERNEL_ACCOUNT)?;
        Ok(())
    }

    fn finish(&mut self, request: &Arc<Request>) {
        self.requests.retain(|active| !Arc::ptr_eq(active, request));
    }

    pub(crate) fn cancel(&self, reason: Error) {
        for request in &self.requests {
            let _ = request.cancel(reason);
        }
    }
}

/// Marks the real frame wait, not merely an accepted authentication request.
/// The exclusive capture owner makes this a single sensor-wide interval.
pub(crate) struct SensorWait<'a>(&'a SepData);
impl<'a> SensorWait<'a> {
    pub(crate) fn new(sep: &'a SepData) -> Self {
        sep.key_sensor_waiting.store(true, Release);
        Self(sep)
    }
}
impl Drop for SensorWait<'_> {
    fn drop(&mut self) {
        self.0.key_sensor_waiting.store(false, Release);
    }
}

impl SepData {
    pub(crate) fn queue_context_command(this: Arc<Self>, request: Arc<Request>) -> Result {
        if !matches!(
            request.data.input,
            Input::ContextSign(_, _) | Input::ContextDecrypt(_, _)
        ) {
            return Err(EINVAL);
        }
        // Remove/PM set their admission flag, then take this same lock to join
        // every enqueue. FIFO dispatch and cleanup share one ordered queue.
        let mut commands = this.key_commands.lock();
        if this.shutting_down.load(Relaxed) {
            return Err(ENODEV);
        }
        if this.suspending.load(Relaxed) {
            return Err(EBUSY);
        }
        commands.admit(request.clone())?;
        let sep = this.clone();
        let work = request.clone();
        if let Err(error) = this
            .key_context_queue
            .try_spawn(GFP_KERNEL_ACCOUNT, move || {
                sep.run_context_command(&work);
            })
        {
            commands.finish(&request);
            return Err(error.into());
        }
        Ok(())
    }

    fn run_context_command(&self, work: &Arc<Request>) {
        match context_command_start(
            self.shutting_down.load(Relaxed),
            self.suspending.load(Relaxed),
            work.check_live(),
            || self.capture_begin(),
        ) {
            Ok(()) => {
                // Identity operations already serialize inside the upstream
                // key-bag helpers; they do not wait on the sensor owner.
                let result = (|| {
                    work.check_live()?;
                    let (context, decrypt) = match &work.data.input {
                        Input::ContextSign(context, _) => (context, false),
                        Input::ContextDecrypt(context, _) => (context, true),
                        _ => return Err(EINVAL),
                    };
                    let lease = context.acquire()?;
                    let blob = &work.data.blob;
                    let acm = Some(lease.handle());
                    let result = match (&work.data.input, context.bag) {
                        (Input::ContextSign(_, digest), None) => {
                            self.user_key_sign(blob, digest, acm)
                        }
                        (Input::ContextDecrypt(_, sealed), None) => {
                            self.user_key_unseal(blob, sealed, acm)
                        }
                        (Input::ContextSign(_, digest), Some(uid)) => crate::key::bag_user(uid)
                            .and_then(|u| self.user_key_sign_in_bag(u, blob, digest, acm)),
                        (Input::ContextDecrypt(_, sealed), Some(uid)) => crate::key::bag_user(uid)
                            .and_then(|u| self.user_key_unseal_in_bag(u, blob, sealed, acm)),
                        _ => Err(EINVAL),
                    }
                    .map(crate::Secret);
                    drop(lease);
                    if self.key_context_failed.load(Relaxed) {
                        return Err(EIO);
                    }
                    result.map(|value| {
                        if decrypt {
                            crate::key_request::Output::Plaintext(value)
                        } else {
                            crate::key_request::Output::Signature(value)
                        }
                    })
                })();
                if matches!(result, Err(error) if error == EIO) {
                    if let Input::ContextSign(context, _) | Input::ContextDecrypt(context, _) =
                        &work.data.input
                    {
                        context.revoke(EIO);
                    }
                }
                work.complete(result);
                self.capture_end();
            }
            Err(error) => {
                work.complete(Err(error));
            }
        }
        self.key_commands.lock().finish(work);
        work.retire();
    }

    pub(crate) fn cancel_context_commands(&self, reason: Error) {
        self.key_commands.lock().cancel(reason);
    }

    pub(crate) fn context_sensor_waiting(
        &self,
        context: &Arc<crate::key_context::Context>,
    ) -> bool {
        if !self.key_sensor_waiting.load(Acquire) {
            return false;
        }
        let Some(request) = self.capture.lock().key() else {
            return false;
        };
        request.is_live()
            && matches!(&request.data.input,
                Input::Authenticate(active) if Arc::ptr_eq(active, context))
    }
}

impl SepData {
    /// Starts `request`'s authentication. A request that has ended (cancel,
    /// deadline) keeps the capture until its worker has cleaned up; a new
    /// one waits for that, for at most `WORKER_EXIT_WAIT_MS`, rather than
    /// fail with EBUSY, which the caller cannot tell from a sensor in use.
    pub(crate) fn queue_key(this: Arc<Self>, request: Arc<Request>) -> Result {
        let mut waited: u32 = 0;
        loop {
            let result = Self::try_queue_key(this.clone(), request.clone());
            match queue_key_step(
                result,
                waited,
                this.shutting_down.load(Relaxed),
                this.suspending.load(Relaxed),
                request.check_live(),
                kernel::current!().signal_pending(),
                || this.key_capture_ending(),
            ) {
                QueueWait::Sleep => {
                    kernel::time::delay::fsleep(kernel::time::Delta::from_millis(10));
                    waited += 10;
                }
                QueueWait::Return(result) => return result,
            }
        }
    }

    /// The capture is held by a key request that has already ended.
    fn key_capture_ending(&self) -> bool {
        self.capture
            .lock()
            .key()
            .is_some_and(|active| !active.is_live())
    }

    /// Whether a key touch's capture is still wanted: false once the context
    /// request that owns it has ended. Other key touches end only by fault.
    pub(crate) fn key_capture_wanted(&self) -> bool {
        self.capture
            .lock()
            .key()
            .map_or(true, |active| active.is_live())
    }

    fn try_queue_key(this: Arc<Self>, request: Arc<Request>) -> Result {
        let Input::Authenticate(context) = &request.data.input else {
            return Err(EINVAL);
        };
        let mut capture = this.capture.lock();
        if this.shutting_down.load(Relaxed) {
            return Err(ENODEV);
        }
        if this.suspending.load(Relaxed) {
            return Err(EBUSY);
        }
        if this.key_context_failed.load(Relaxed) {
            return Err(EIO);
        }
        request.check_live()?;
        capture.start_key(request.clone())?;
        if let Err(error) = context.authenticate(request.id, &request.completion) {
            capture.finish_key(&request);
            return Err(error);
        }
        let sep = this.clone();
        let work = request.clone();
        if let Err(_error) = this.key_auth_queue.try_spawn(GFP_KERNEL_ACCOUNT, move || {
            sep.run_key_authentication(&work);
        }) {
            capture.finish_key(&request);
            drop(capture);
            context.finish_auth(&request.completion, Err(EIO));
            context.forget(&request.completion);
            request.retire();
            return match request.completion.claim() {
                Err(error) => Err(error),
                Ok(_) => Err(EIO),
            };
        }
        Ok(())
    }

    fn run_key_authentication(&self, request: &Arc<Request>) {
        let Input::Authenticate(context) = &request.data.input else {
            return;
        };
        execute_key_auth(
            || request.check_live(),
            || context.check_domain(),
            || self.capture_begin(),
            || self.key_authorize(request.clone()),
            || self.capture.lock().finish_key(request),
            |result| {
                context.finish_auth(
                    &request.completion,
                    result.map(|credential| (credential, Ok(()))),
                );
            },
            || self.capture_end(),
            || request.retire(),
        );
    }

    pub(crate) fn cancel_key(&self, reason: Error) {
        if let Some(request) = self.capture.lock().key() {
            let _ = request.cancel(reason);
        }
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_key_command)]
mod tests {
    use super::*;
    use core::cell::Cell;

    #[test]
    fn queue_key_step_stops_on_suspend_shutdown_cancel_timeout_and_signal() {
        let ending_called = Cell::new(false);
        let check_ending = || {
            ending_called.set(true);
            true
        };

        // Suspending with an ending capture must not spin for WORKER_EXIT_WAIT_MS.
        assert_eq!(
            queue_key_step(Err(EBUSY), 0, false, true, Ok(()), false, check_ending),
            QueueWait::Return(Err(EBUSY))
        );
        assert!(!ending_called.get());

        // Shutdown returns ENODEV immediately.
        assert_eq!(
            queue_key_step(Err(EBUSY), 0, true, false, Ok(()), false, check_ending),
            QueueWait::Return(Err(ENODEV))
        );
        assert!(!ending_called.get());

        // Expired or cancelled incoming request stops immediately with its reason.
        for reason in [ETIMEDOUT, ECANCELED, ENODEV, EKEYREVOKED] {
            assert_eq!(
                queue_key_step(
                    Err(EBUSY),
                    0,
                    false,
                    false,
                    Err(reason),
                    false,
                    check_ending,
                ),
                QueueWait::Return(Err(reason))
            );
        }
        assert!(!ending_called.get());

        // Pending signal interrupts the wait with EINTR.
        assert_eq!(
            queue_key_step(Err(EBUSY), 0, false, false, Ok(()), true, check_ending),
            QueueWait::Return(Err(EINTR))
        );
        assert!(!ending_called.get());

        // Non-EBUSY results pass through untouched.
        assert_eq!(
            queue_key_step(Ok(()), 0, false, true, Ok(()), true, check_ending),
            QueueWait::Return(Ok(()))
        );
        assert_eq!(
            queue_key_step(Err(EIO), 0, false, false, Ok(()), false, check_ending),
            QueueWait::Return(Err(EIO))
        );
    }

    #[test]
    fn queue_key_step_waits_only_while_prior_capture_is_ending() {
        assert_eq!(
            queue_key_step(Err(EBUSY), 0, false, false, Ok(()), false, || true),
            QueueWait::Sleep
        );
        assert_eq!(
            queue_key_step(Err(EBUSY), 0, false, false, Ok(()), false, || false),
            QueueWait::Return(Err(EBUSY))
        );
        assert_eq!(
            queue_key_step(
                Err(EBUSY),
                crate::WORKER_EXIT_WAIT_MS,
                false,
                false,
                Ok(()),
                false,
                || true,
            ),
            QueueWait::Return(Err(EBUSY))
        );
    }

    #[test]
    fn context_command_start_returns_enodev_on_suspend_and_keeps_live_reason() {
        let began = Cell::new(false);
        assert_eq!(
            context_command_start(false, true, Ok(()), || {
                began.set(true);
                true
            }),
            Err(ENODEV)
        );
        assert!(!began.get());

        assert_eq!(
            context_command_start(true, false, Ok(()), || {
                began.set(true);
                true
            }),
            Err(ENODEV)
        );
        assert!(!began.get());

        // Suspend race between check and capture_begin() still returns ENODEV.
        assert_eq!(
            context_command_start(false, false, Ok(()), || false),
            Err(ENODEV)
        );

        // Pre-existing request cancellation/expiry reason is preserved.
        for reason in [ETIMEDOUT, ECANCELED, EKEYREVOKED, EKEYEXPIRED, ENODEV] {
            assert_eq!(
                context_command_start(false, false, Err(reason), || {
                    began.set(true);
                    true
                }),
                Err(reason)
            );
        }
        assert!(!began.get());

        assert_eq!(
            context_command_start(false, false, Ok(()), || {
                began.set(true);
                true
            }),
            Ok(())
        );
        assert!(began.get());
    }

    #[test]
    fn execute_key_auth_orders_finish_key_finish_auth_capture_end_and_retire() {
        // Success path: begin -> authorize -> finish_key -> finish_auth(Ok) -> end -> retire.
        let seq = Cell::new(0u64);
        let push = |tag: u64| seq.set(seq.get() * 10 + tag);
        let auth_res: Cell<Option<Result<u32>>> = Cell::new(None);
        execute_key_auth(
            || Ok(()),
            || Ok(()),
            || {
                push(1);
                true
            },
            || {
                push(2);
                Ok(42u32)
            },
            || push(3),
            |res| {
                push(4);
                auth_res.set(Some(res));
            },
            || push(5),
            || push(6),
        );
        assert_eq!(seq.get(), 123456);
        assert_eq!(auth_res.get(), Some(Ok(42)));

        // Failed authorize keeps the exact same release ordering.
        seq.set(0);
        auth_res.set(None);
        execute_key_auth(
            || Ok(()),
            || Ok(()),
            || {
                push(1);
                true
            },
            || {
                push(2);
                Err::<u32, _>(EACCES)
            },
            || push(3),
            |res| {
                push(4);
                auth_res.set(Some(res));
            },
            || push(5),
            || push(6),
        );
        assert_eq!(seq.get(), 123456);
        assert_eq!(auth_res.get(), Some(Err(EACCES)));

        // Suspend race at capture_begin() skips authorize and capture_end().
        seq.set(0);
        auth_res.set(None);
        execute_key_auth(
            || Ok(()),
            || Ok(()),
            || {
                push(1);
                false
            },
            || {
                push(2);
                Ok(7u32)
            },
            || push(3),
            |res| {
                push(4);
                auth_res.set(Some(res));
            },
            || push(5),
            || push(6),
        );
        assert_eq!(seq.get(), 1346);
        assert_eq!(auth_res.get(), Some(Err(ENODEV)));

        // Already-cancelled request preserves reason without touching capture_begin/end.
        seq.set(0);
        auth_res.set(None);
        execute_key_auth(
            || Err(EKEYREVOKED),
            || Ok(()),
            || {
                push(1);
                true
            },
            || {
                push(2);
                Ok(7u32)
            },
            || push(3),
            |res| {
                push(4);
                auth_res.set(Some(res));
            },
            || push(5),
            || push(6),
        );
        assert_eq!(seq.get(), 346);
        assert_eq!(auth_res.get(), Some(Err(EKEYREVOKED)));
    }
}
