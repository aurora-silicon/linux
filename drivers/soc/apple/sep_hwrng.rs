// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! Linux `hw_random` leaf integration for the Apple SEP entropy source:
//! request/reply exchange, suspend drain, readiness survey, and hwrng core
//! read trampoline.

use kernel::{
    prelude::*,
    soc::apple::mailbox::Message,
    sync::{atomic::Relaxed, Arc, CondVarTimeoutResult},
    time,
};

use crate::{boottime_ms, control, diag, hwrng, proto, SepData};

const RNG_SURVEY_ATTEMPTS: u32 = 5;
const RNG_MAX_WORDS_PER_READ: usize = 16;

// How long going to sleep waits for an entropy request in flight: the
// mailbox's 500 ms wait for room, then the wait for the reply. Only a request
// already being written can still go out once the sleep has begun; see
// `send_entropy_request()`.
const RNG_SLEEP_DRAIN_MS: u32 = proto::CONTROL_TIMEOUT_MS + 1000;

impl SepData {
    fn get_entropy_word(&self) -> Result<u32> {
        let op = proto::op_get_entropy();
        if !op.uses_reserved_tag() {
            return Err(EINVAL);
        }

        self.control.lock().entropy_begin(boottime_ms())?;

        let msg = proto::encode_control(&op, proto::TAG_ENTROPY);
        if let Err(e) = self.send_entropy_request(msg) {
            self.control
                .lock()
                .entropy_end(control::EntropyEnd::not_sent(e), boottime_ms());
            return Err(e);
        }

        let mut remaining = time::msecs_to_jiffies(op.timeout_ms());
        let mut guard = self.control.lock();
        let (result, end) = loop {
            if let Some(value) = guard.entropy_take() {
                break (Ok(value), control::EntropyEnd::Answered);
            }
            if self.rng_shutdown.load(Relaxed) {
                break (Err(ECANCELED), control::EntropyEnd::Abandoned);
            }
            if remaining == 0 {
                self.left_unanswered.store(true, Relaxed);
                break (Err(ETIMEDOUT), control::EntropyEnd::TimedOut);
            }
            // A reply wait sleeps uninterruptibly: with a signal pending an
            // interruptible wait returns at once with the time left unchanged,
            // so this loop would spin until the reply came, or forever.
            match self.control_wq.wait_timeout(&mut guard, remaining) {
                CondVarTimeoutResult::Woken { jiffies } => remaining = jiffies,
                CondVarTimeoutResult::Signal { .. } => remaining = 0,
                CondVarTimeoutResult::Timeout => remaining = 0,
            }
        };
        guard.entropy_end(end, boottime_ms());
        result
    }

    /// As [`Self::get_entropy_word`], for a reader that blocks. While requests
    /// are held back, wait for that to end, for as long as a request waits
    /// for its reply, rather than fail at once. EAGAIN if it does not end
    /// in that time, ERESTARTSYS if a signal comes.
    fn get_entropy_word_blocking(&self) -> Result<u32> {
        let limit = u64::from(proto::CONTROL_TIMEOUT_MS);
        let deadline = boottime_ms().saturating_add(limit);
        loop {
            // As `hwrng_fill()` checks before each word: a removal wakes the
            // wait below, and no request may go out after it.
            if self.rng_shutdown.load(Relaxed) {
                return Err(ENODEV);
            }
            match self.get_entropy_word() {
                Err(e) if e == EAGAIN => {}
                done => return done,
            }
            let mut guard = self.control.lock();
            let now = boottime_ms();
            let left = deadline.saturating_sub(now);
            match guard.entropy_held_ms(now, left) {
                // It ended since; ask now.
                None if left > 0 => continue,
                None | Some(0) => return Err(EAGAIN),
                Some(ms) => {
                    if self.rng_shutdown.load(Relaxed) {
                        return Err(ENODEV);
                    }
                    let ms = u32::try_from(ms).unwrap_or(proto::CONTROL_TIMEOUT_MS);
                    if let CondVarTimeoutResult::Signal { .. } = self
                        .control_wq
                        .wait_interruptible_timeout(&mut guard, time::msecs_to_jiffies(ms))
                    {
                        return Err(ERESTARTSYS);
                    }
                }
            }
        }
    }

    /// Sends an entropy request claimed by `entropy_begin()`, or EAGAIN if
    /// the system has begun going to sleep since. The check is made with the
    /// mailbox lock held. A sender can wait for that lock behind others, such
    /// as a Touch ID capture still running, for longer than the drain on the
    /// way to sleep waits for it. It must not then write its request into
    /// the suspend. Lock order: mailbox, then control.
    fn send_entropy_request(&self, msg: Message) -> Result<()> {
        if self.shutting_down.load(Relaxed) {
            return Err(ENODEV);
        }
        let mbox = self.mbox.lock();
        let mbox = mbox.as_ref().ok_or(ENODEV)?;
        if !self.sleep_gate().may_request() || !self.control.lock().entropy_may_send() {
            return Err(EAGAIN);
        }
        Self::ring(mbox, msg)
    }

    /// The system is about to suspend: send no entropy request until it has
    /// resumed, and let one already sent be answered while the enclave can
    /// still answer it. On a T6000 a request sent while devices were
    /// suspended was never answered, and the enclave did not read its mailbox
    /// again after the resume.
    pub(crate) fn rng_sleep_prepare(&self) {
        if !self.control.lock().entropy_sleep() {
            return;
        }
        let idle = control::wait_idle(
            RNG_SLEEP_DRAIN_MS,
            10,
            || self.control.lock().entropy_busy(),
            |ms| kernel::time::delay::fsleep(kernel::time::Delta::from_millis(i64::from(ms))),
        );
        if !idle {
            dev_warn_ratelimited!(
                self.dev,
                "hwrng: a request was still in flight after {} ms; suspending anyway\n",
                RNG_SLEEP_DRAIN_MS
            );
        }
    }

    /// The system has resumed, or the suspend was aborted.
    pub(crate) fn rng_sleep_finished(&self) {
        self.control.lock().entropy_wake();
        // A blocking hwrng reader may be waiting for this.
        self.control_wq.notify_all();
    }

    fn survey_hwrng(&self) -> Result<()> {
        // Successful transport is not proof of entropy: J313/13.5 has returned
        // four zero words here. Do not advertise that source to the RNG core.
        // This is a minimal sanity check, not a complete RNG health test.
        let mut any_bits = 0u32;
        for _ in 0..4 {
            any_bits |= self.get_entropy_word()?;
        }
        if any_bits == 0 {
            return Err(EIO);
        }
        self.register_hwrng()
    }

    pub(crate) fn tick_ready(this: &Arc<SepData>) {
        if this.rng.lock().is_some() {
            return;
        }
        let used = this.rng_survey_attempts.load(Relaxed);
        let Some((attempt, next)) =
            control::survey_step(used, RNG_SURVEY_ATTEMPTS, || this.survey_hwrng())
        else {
            return;
        };
        this.rng_survey_attempts.store(attempt, Relaxed);
        match next {
            control::Survey::Registered => {
                diag::hwrng(true);
                dev_dbg!(
                    this.dev,
                    "hwrng: registered after ready-phase survey (attempt {})\n",
                    attempt
                )
            }
            // Asleep, or holding back after a request that went unanswered:
            // this attempt did not ask the enclave anything.
            control::Survey::Held => Self::arm_settle(this),
            control::Survey::Retry(e) => {
                dev_warn_ratelimited!(
                    this.dev,
                    "hwrng: survey attempt {} failed ({:?}); retrying\n",
                    attempt,
                    e
                );
                Self::arm_settle(this);
            }
            control::Survey::GiveUp(e) => {
                diag::hwrng(false);
                dev_err_ratelimited!(
                    this.dev,
                    "hwrng: survey failed after {} attempts ({:?})\n",
                    attempt,
                    e
                )
            }
        }
    }

    fn hwrng_fill(&self, buf: *mut u8, max: usize, wait: bool) -> c_int {
        if !wait {
            return 0;
        }

        let words = core::cmp::min(max / 4, RNG_MAX_WORDS_PER_READ);
        let mut written: usize = 0;
        let mut failure: Option<Error> = None;

        for i in 0..words {
            if self.rng_shutdown.load(Relaxed) {
                failure = Some(ENODEV);
                break;
            }
            // Only a read that has nothing yet waits while requests are held.
            let word = if written == 0 {
                self.get_entropy_word_blocking()
            } else {
                self.get_entropy_word()
            };
            match word {
                Ok(value) => {
                    // SAFETY: the core guarantees `buf` is valid for `max`
                    // bytes and aligned for any type, and `i < max / 4`.
                    unsafe { buf.add(i * 4).cast::<u32>().write_unaligned(value) };
                    written += 4;
                }
                Err(e) => {
                    failure = Some(e);
                    break;
                }
            }
        }

        let e = match control::read_end(written, failure) {
            control::ReadEnd::Bytes(n) => return n as c_int,
            // Held back for as long as the read could wait, or interrupted.
            control::ReadEnd::Held(e) => return e.to_errno(),
            control::ReadEnd::Failed(e) => e,
        };
        let n = self.rng_failures.load(Relaxed).wrapping_add(1);
        self.rng_failures.store(n, Relaxed);
        if n == 1 {
            dev_err_ratelimited!(
                self.dev,
                "hwrng: read produced nothing ({:?}); further failures will not be logged\n",
                e
            );
        }
        e.to_errno()
    }

    fn register_hwrng(&self) -> Result<()> {
        let mut guard = self.rng.lock();
        if guard.is_some()
            || self.shutting_down.load(Relaxed)
            || self.rng_shutdown.load(Relaxed)
        {
            return Ok(());
        }

        let mut handle = hwrng::HwRngHandle::new()?;
        let ctx = core::ptr::from_ref(self).cast_mut().cast::<c_void>();

        // SAFETY: `ctx` is this `SepData`, which is kept alive by the `Arc` held
        // in the driver's private data. `remove()` sets `rng_shutdown`, wakes
        // any blocked draw, and unregisters, and `hwrng_unregister()` blocks
        // until the core has finished with the device, all before that `Arc`
        // can be dropped. So the pointer cannot outlive the registration.
        unsafe { handle.register(ctx, hwrng_read_trampoline) }?;

        *guard = Some(handle);
        Ok(())
    }
}

/// # Safety
///
/// Only ever called by the hwrng core, through `hwrng_shim.c`. `ctx` is the
/// `*const SepData` handed to `HwRngHandle::register`, which stays valid for
/// the whole registered window (see the ordering note in `remove()`), and
/// `data` is valid for `max` bytes.
unsafe extern "C" fn hwrng_read_trampoline(
    ctx: *mut c_void,
    data: *mut c_void,
    max: usize,
    wait: bool,
) -> c_int {
    // SAFETY: per the contract above.
    let this = unsafe { &*ctx.cast::<SepData>() };
    this.hwrng_fill(data.cast::<u8>(), max, wait)
}
