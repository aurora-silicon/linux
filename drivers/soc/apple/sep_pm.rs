// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! SEP sleep-gate accessors, mailbox drain polling, and the at-suspend sleep /
//! wake path (for platforms without a sleep-core commit, such as T6041).
//!
//! The platform-commit sleep hooks (`sleep_enter`, `sleep_leave_for_commit`,
//! `sleep_hold_rx`, `sleep_release_rx`, `sleep_exit`, `sleep_kick`) stay in
//! `sep.rs`.

use kernel::{
    bindings,
    prelude::*,
    sync::atomic::{Acquire, Relaxed, Release},
};

use crate::{control, pm, proto, SepData, PHASE_READY};

/// How long a full mailbox may take to drain before a sleep is refused.
const MAILBOX_DRAIN_MS: u32 = 100;

impl SepData {
    pub(crate) fn sleep_gate(&self) -> pm::SleepGate {
        pm::SleepGate::from_u32(self.sleep_gate.load(Acquire))
    }

    /// Under the mailbox lock, so that a sender holding it finishes first.
    pub(crate) fn set_sleep_gate(&self, gate: pm::SleepGate) {
        let _mbox = self.mbox.lock();
        self.sleep_gate.store(gate as u32, Release);
    }

    /// Without a sleep core commit (T6041): tell the enclave at device suspend, seconds before
    /// the platform's commit, which answers, saves its state and gates its own domain (waited
    /// for in suspend_noirq). A deep sleep commits only over an enclave that is asleep.
    pub(crate) fn sleep_enter_at_suspend(&self) -> Result<()> {
        if self.sleep_unanswered.load(Relaxed) {
            dev_err_ratelimited!(
                self.dev,
                "deep sleep refused: the enclave did not answer a sleep request or wake earlier this boot\n"
            );
            return Err(EBUSY);
        }
        match self.sleep_gate() {
            // Gated already at an earlier, refused sleep: it stays asleep until a real wake.
            pm::SleepGate::Lost if self.sleep_at_suspend.load(Relaxed) => return Ok(()),
            pm::SleepGate::Lost => {
                dev_err_ratelimited!(
                    self.dev,
                    "deep sleep refused: the enclave did not come back from a sleep earlier this boot\n"
                );
                return Err(EBUSY);
            }
            pm::SleepGate::Open => {}
            _ => return Err(EBUSY),
        }
        // One that didn't come up still runs: a commit over it resets the SoC.
        if self.phase.load(Acquire) != PHASE_READY || !self.endpoint_present(proto::EP_CONTROL) {
            dev_err_ratelimited!(
                self.dev,
                "deep sleep refused: the enclave did not finish coming up, so it can't be put to sleep\n"
            );
            return Err(EBUSY);
        }
        if !self.mailbox_drains() {
            dev_err_ratelimited!(
                self.dev,
                "deep sleep refused: the enclave isn't taking messages (its mailbox stays full)\n"
            );
            return Err(EBUSY);
        }

        self.set_sleep_gate(pm::SleepGate::Draining);
        let idle = control::wait_idle(
            proto::CONTROL_TIMEOUT_MS,
            10,
            || self.control.lock().requests_in_flight(),
            |ms| kernel::time::delay::fsleep(kernel::time::Delta::from_millis(i64::from(ms))),
        );
        if !idle {
            dev_err_ratelimited!(
                self.dev,
                "sleep refused: a request is still waiting for its reply\n"
            );
            self.set_sleep_gate(pm::SleepGate::Open);
            return Err(EBUSY);
        }

        if let Err(e) = pm::dart_prepare(&self.dev) {
            dev_err_ratelimited!(
                self.dev,
                "sleep refused: its DART could not be saved ({:?})\n",
                e
            );
            self.set_sleep_gate(pm::SleepGate::Open);
            return Err(e);
        }

        self.sleep_at_suspend.store(true, Relaxed);
        match self.sleep_request() {
            Ok(()) => {
                if let Some(mbox) = self.mbox.lock().as_ref() {
                    mbox.set_recv_enabled(false);
                }
                self.sleep_hold_rx();
                self.set_sleep_gate(pm::SleepGate::Told);
                dev_dbg!(self.dev, "the enclave answered the sleep request\n");
                Ok(())
            }
            Err(e) => {
                dev_err_ratelimited!(
                    self.dev,
                    "sleep refused: no answer to the sleep request ({:?})\n",
                    e
                );
                self.sleep_unanswered.store(true, Relaxed);
                // A request that timed out may still have been taken.
                self.set_sleep_gate(pm::SleepGate::Told);
                self.sleep_exit();
                Err(e)
            }
        }
    }

    /// Asks the enclave to go to sleep (told at suspend). The request is sent past the gate.
    fn sleep_request(&self) -> Result<()> {
        // A hibernation uses the hibernation sleep-type, so the enclave saves
        // for a resume from a cold boot rather than staying resident. The
        // reply correlates on the tag and reply type, not the sleep-type.
        let op = if self.hibernating.load(Relaxed) {
            proto::op_hibernate()
        } else {
            proto::op_sleep()
        };
        let tag = proto::TAG_SLEEP;
        let idx = self.control.lock().alloc_sleep()?;
        let msg = proto::encode_control(&op, tag);

        let sent = match self.mbox.lock().as_ref() {
            Some(mbox) => Self::ring(mbox, msg),
            None => Err(ENODEV),
        };
        if let Err(e) = sent {
            self.control.lock().abandon(idx);
            return Err(e);
        }
        match self.control_wait(&op, idx, tag)? {
            Some(_) => Ok(()),
            None => Err(ETIMEDOUT),
        }
    }

    /// The wake of an enclave told at suspend: a real wake starts it, a refused sleep finds
    /// it gated (it stays asleep until the next real sleep) or asks whether it still answers.
    pub(crate) fn sleep_exit_at_suspend(&self) -> bool {
        let gate = self.sleep_gate();
        if gate == pm::SleepGate::Draining {
            self.set_sleep_gate(pm::SleepGate::Open);
            return false;
        }
        if !gate.needs_wake() {
            return false;
        }
        // SAFETY: only reads a flag.
        let real = unsafe { bindings::pm_resume_via_firmware() };
        if !real && gate == pm::SleepGate::Lost {
            return false;
        }
        let answered = if real {
            self.sleep_kick()
        } else if pm::wait_gated(&self.dev) {
            self.sleep_hold_rx();
            self.set_sleep_gate(pm::SleepGate::Lost);
            dev_warn_ratelimited!(
                self.dev,
                "the enclave stays asleep until the next real sleep or a reboot\n"
            );
            return false;
        } else {
            dev_warn_ratelimited!(self.dev, "the enclave never gated its power domain\n");
            self.sleep_probe()
        };
        match answered {
            Ok(()) => {
                self.sleep_at_suspend.store(false, Relaxed);
                self.set_sleep_gate(pm::SleepGate::Open);
                // One line per sleep it was told of: nothing else says it came back.
                dev_info_ratelimited!(self.dev, "the enclave is back from its sleep request\n");
                true
            }
            Err(e) => {
                dev_err_ratelimited!(
                    self.dev,
                    "the enclave did not come back ({:?}); it stays unused\n",
                    e
                );
                self.sleep_unanswered.store(true, Relaxed);
                self.sleep_hold_rx();
                self.set_sleep_gate(pm::SleepGate::Lost);
                false
            }
        }
    }

    /// Whether an enclave that was told and never gated still answers.
    fn sleep_probe(&self) -> Result<()> {
        pm::dart_restore(&self.dev);
        self.sleep_release_rx();
        let op = proto::op_nop(0);
        let (idx, tag) = self.control.lock().alloc()?;
        let msg = proto::encode_control(&op, tag);
        let sent = match self.mbox.lock().as_ref() {
            Some(mbox) => {
                mbox.set_recv_enabled(true);
                Self::ring(mbox, msg)
            }
            None => Err(ENODEV),
        };
        if let Err(e) = sent {
            self.control.lock().abandon(idx);
            return Err(e);
        }
        match self.control_wait(&op, idx, tag)? {
            Some(_) => Ok(()),
            None => Err(ETIMEDOUT),
        }
    }

    /// Before a deep sleep, with nothing suspended yet: whether the enclave
    /// cannot accept a deep-sleep request right now or stopped answering.
    pub(crate) fn deep_sleep_vetoed(&self) -> bool {
        let state = pm::DeepSleepState {
            shutting_down: self.shutting_down.load(Relaxed),
            registered: self.registered.load(Acquire),
            ready_phase: self.phase.load(Acquire) == PHASE_READY,
            has_control: self.endpoint_present(proto::EP_CONTROL),
            platform_commit: pm::platform_commit(),
            sleep_at_suspend: self.sleep_at_suspend.load(Relaxed),
            sleep_unanswered: self.sleep_unanswered.load(Relaxed),
            gate: self.sleep_gate(),
        };
        if let Some(reason) = pm::deep_sleep_unready(state) {
            dev_info_ratelimited!(
                self.dev,
                "deep sleep vetoed: {}; suspending to idle\n",
                reason
            );
            return true;
        }
        self.silent_before_sleep()
    }

    /// Before a deep sleep, with nothing suspended yet: whether the enclave stopped answering.
    pub(crate) fn silent_before_sleep(&self) -> bool {
        let service = pm::silent_service(
            self.left_unanswered.load(Relaxed),
            self.nop_answered.load(Relaxed),
            self.sleep_gate(),
            || !pm::unanswered(&self.control_request(&proto::op_nop(0))),
            || self.pnon_silent_before_sleep(),
            // Even GET_CAPABILITIES overwrites the buffers of the unanswered request.
            // Only its matching late reply releases them.
            || self.sks_wedged.load(Acquire) != 0,
        );
        if let Some(name) = service {
            dev_warn_ratelimited!(
                self.dev,
                "enclave {} did not reply, falling back to light sleep\n",
                name
            );
        }
        service.is_some()
    }

    /// Whether the enclave takes messages: its receive FIFO drains within `MAILBOX_DRAIN_MS`. A
    /// FIFO that stays full means it stopped reading, and a sleep request would only time out.
    pub(crate) fn mailbox_drains(&self) -> bool {
        for _ in 0..MAILBOX_DRAIN_MS / 5 {
            match self.mbox.lock().as_ref() {
                Some(mbox) if mbox.send_ready() => return true,
                Some(_) => {}
                None => return false,
            }
            kernel::time::delay::fsleep(kernel::time::Delta::from_millis(5));
        }
        false
    }
}
