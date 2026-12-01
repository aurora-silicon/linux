// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Step tracking for the M3 firmware-driven deep-sleep stop.
//!
//! `.suspend()` stops the GPU in order: detach the RTKit mailbox, stop the ASC, release the PMP
//! GPU power vote, lower PS_GFX. Any of these can fail after earlier ones have completed, or a
//! later device can abort the suspend, and the PM core then unwinds through `.complete()`.
//!
//! Like G16 and G17, once the M3 GPU firmware has idled it does not answer a warm RTKit handshake
//! or retained wake without iBoot's firmware wake path. Only a real firmware wake (`real_wake`)
//! restarts the firmware; a sleep aborted after any stop step keeps submission closed and retains
//! the completed steps (re-raising PS_GFX if it was lowered) until the next real deep sleep
//! completes any remaining stop steps and restarts the firmware on wake.
//!
//! The module has no kernel dependencies so the same code runs in the host tests
//! (`tools/asahi/m3-sleep-steps-tests.py`).

use core::sync::atomic::{AtomicU32, Ordering};

/// The RTKit mailbox was detached from the coprocessor.
pub(crate) const MAILBOX_OFF: u32 = 1 << 0;
/// The ASC was stopped.
pub(crate) const ASC_STOPPED: u32 = 1 << 1;
/// The PMP GPU power vote was released.
pub(crate) const PMP_RELEASED: u32 = 1 << 2;
/// PS_GFX was handed to apple-sleep and lowered.
pub(crate) const PS_LOWERED: u32 = 1 << 3;

/// Steps of the suspend-time stop that have completed and not yet been undone.
pub(crate) struct Steps(AtomicU32);

impl Steps {
    pub(crate) const fn new() -> Self {
        Self(AtomicU32::new(0))
    }

    /// Records that `step` completed.
    pub(crate) fn mark(&self, step: u32) {
        self.0.fetch_or(step, Ordering::AcqRel);
    }

    /// Clears `step` once it has been undone.
    pub(crate) fn clear(&self, step: u32) {
        self.0.fetch_and(!step, Ordering::AcqRel);
    }

    /// Returns the completed steps and clears them.
    pub(crate) fn take(&self) -> u32 {
        self.0.swap(0, Ordering::AcqRel)
    }

    pub(crate) fn get(&self) -> u32 {
        self.0.load(Ordering::Acquire)
    }
}

/// The suspend-time stop, one call per step.
pub(crate) trait StopOps {
    type Error;
    fn mailbox_off(&mut self);
    fn stop_asc(&mut self) -> Result<(), Self::Error>;
    fn release_pmp(&mut self) -> Result<(), Self::Error>;
}

/// Runs any remaining steps of the firmware stop, recording each step in `steps` as it completes.
/// Steps already recorded from an earlier aborted suspend are skipped, and on an error the
/// completed steps stay set for `.complete()` and the next deep sleep.
pub(crate) fn stop<O: StopOps>(ops: &mut O, steps: &Steps) -> Result<(), O::Error> {
    if steps.get() & MAILBOX_OFF == 0 {
        ops.mailbox_off();
        steps.mark(MAILBOX_OFF);
    }
    if steps.get() & ASC_STOPPED == 0 {
        ops.stop_asc()?;
        steps.mark(ASC_STOPPED);
    }
    if steps.get() & PMP_RELEASED == 0 {
        ops.release_pmp()?;
        steps.mark(PMP_RELEASED);
    }
    Ok(())
}

/// What `.complete()` must do for a set of completed stop steps and wake type.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Plan {
    /// No stop step ran; firmware is still running and submission can reopen directly.
    Reopen,
    /// Sleep aborted after the firmware stopped (`!real_wake`). Keep submission closed and
    /// preserve the remaining recorded steps until the next real deep sleep restarts the
    /// firmware, raising PS_GFX first if it had been lowered.
    Hold { raise_ps: bool },
    /// Real firmware wake (`real_wake`): restore power and warm-restart the firmware before
    /// reopening submission.
    Restart { raise_ps: bool, acquire_pmp: bool },
}

/// Decides `.complete()` recovery from the recorded stop steps and whether the wake came through
/// firmware (`pm_resume_via_firmware()`).
pub(crate) fn plan(steps: u32, real_wake: bool) -> Plan {
    let ps_lowered = steps & PS_LOWERED != 0;
    let any = steps & (MAILBOX_OFF | ASC_STOPPED | PMP_RELEASED | PS_LOWERED) != 0;
    if !any {
        return Plan::Reopen;
    }
    if !real_wake {
        return Plan::Hold { raise_ps: ps_lowered };
    }
    Plan::Restart {
        raise_ps: ps_lowered,
        acquire_pmp: steps & PMP_RELEASED != 0,
    }
}

/// The resume-time undo, one call per step.
pub(crate) trait RestartOps {
    type Error;
    fn raise_ps(&mut self) -> Result<(), Self::Error>;
    fn acquire_pmp(&mut self) -> Result<(), Self::Error>;
    fn warm_restart(&mut self) -> Result<(), Self::Error>;
}

/// Executes a `Plan::Restart` plan in reverse order of the stop: power first, then the firmware.
/// Returns `Ok(false)` for `Plan::Reopen` and `Plan::Hold` (caller handles reopening or holding).
pub(crate) fn complete<O: RestartOps>(ops: &mut O, plan: Plan) -> Result<bool, O::Error> {
    let Plan::Restart { raise_ps, acquire_pmp } = plan else {
        return Ok(false);
    };
    if raise_ps {
        ops.raise_ps()?;
    }
    if acquire_pmp {
        ops.acquire_pmp()?;
    }
    ops.warm_restart()?;
    Ok(true)
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Hardware-accurate M3 GPU model: once stopped, warm_restart only succeeds after a real
    /// firmware wake (`real_wake`); without a firmware wake it times out (-62).
    #[derive(Default)]
    struct Gpu {
        mailbox: bool,
        asc: bool,
        pmp: bool,
        ps: bool,
        real_wake: bool,
        fail_stop_asc: bool,
        fail_release: bool,
        fail_acquire: bool,
        calls: Vec<&'static str>,
    }

    impl Gpu {
        fn running() -> Self {
            Self { mailbox: true, asc: true, pmp: true, ps: true, ..Self::default() }
        }
        fn firmware_running(&self) -> bool {
            self.mailbox && self.asc && self.pmp && self.ps
        }
    }

    impl StopOps for Gpu {
        type Error = i32;
        fn mailbox_off(&mut self) {
            self.calls.push("mailbox_off");
            self.mailbox = false;
            self.real_wake = false;
        }
        fn stop_asc(&mut self) -> Result<(), i32> {
            self.calls.push("stop_asc");
            if self.fail_stop_asc {
                return Err(-110);
            }
            self.asc = false;
            Ok(())
        }
        fn release_pmp(&mut self) -> Result<(), i32> {
            self.calls.push("release_pmp");
            if self.fail_release {
                return Err(-5);
            }
            self.pmp = false;
            Ok(())
        }
    }

    impl RestartOps for Gpu {
        type Error = i32;
        fn raise_ps(&mut self) -> Result<(), i32> {
            self.calls.push("raise_ps");
            self.ps = true;
            Ok(())
        }
        fn acquire_pmp(&mut self) -> Result<(), i32> {
            self.calls.push("acquire_pmp");
            if self.fail_acquire {
                return Err(-5);
            }
            self.pmp = true;
            Ok(())
        }
        fn warm_restart(&mut self) -> Result<(), i32> {
            self.calls.push("warm_restart");
            if !self.pmp || !self.ps {
                return Err(-5);
            }
            if !self.real_wake {
                return Err(-62);
            }
            self.mailbox = true;
            self.asc = true;
            Ok(())
        }
    }

    /// The `.suspend()` tail after a successful stop.
    fn lower_ps(gpu: &mut Gpu, steps: &Steps) {
        if steps.get() & PS_LOWERED == 0 {
            gpu.ps = false;
            steps.mark(PS_LOWERED);
        }
    }

    #[test]
    fn pmp_release_failure_holds_stopped_then_next_deep_sleep_recovers() {
        let mut gpu = Gpu { fail_release: true, ..Gpu::running() };
        let steps = Steps::new();

        // Cycle 1: stop fails at PMP release after stopping ASC.
        assert_eq!(stop(&mut gpu, &steps), Err(-5));
        assert!(!gpu.asc && !gpu.mailbox && gpu.pmp && gpu.ps);
        assert_eq!(steps.get(), MAILBOX_OFF | ASC_STOPPED);

        // Aborted unwind (!real_wake): must hold stopped, NOT reopen and NOT attempt restart.
        let p1 = plan(steps.get(), false);
        assert_eq!(p1, Plan::Hold { raise_ps: false });
        assert_eq!(complete(&mut gpu, p1), Ok(false));
        assert!(!gpu.firmware_running());
        assert_eq!(steps.get(), MAILBOX_OFF | ASC_STOPPED);

        // Cycle 2: PMP release now succeeds; stop skips already-done mailbox_off and stop_asc.
        gpu.fail_release = false;
        assert_eq!(stop(&mut gpu, &steps), Ok(()));
        lower_ps(&mut gpu, &steps);
        assert_eq!(steps.get(), MAILBOX_OFF | ASC_STOPPED | PMP_RELEASED | PS_LOWERED);

        // Real firmware wake: raises PS_GFX, acquires PMP, warm-restarts cleanly.
        gpu.real_wake = true;
        let p2 = plan(steps.take(), true);
        assert_eq!(p2, Plan::Restart { raise_ps: true, acquire_pmp: true });
        assert_eq!(complete(&mut gpu, p2), Ok(true));
        assert!(gpu.firmware_running());
        assert_eq!(steps.get(), 0);
        assert_eq!(
            gpu.calls,
            [
                "mailbox_off",
                "stop_asc",
                "release_pmp",
                "release_pmp",
                "raise_ps",
                "acquire_pmp",
                "warm_restart",
            ]
        );
    }

    #[test]
    fn abort_after_ps_lowered_raises_ps_and_holds_until_next_deep_sleep() {
        let mut gpu = Gpu::running();
        let steps = Steps::new();
        assert_eq!(stop(&mut gpu, &steps), Ok(()));
        lower_ps(&mut gpu, &steps);

        // A later device aborts suspend before firmware sleep (!real_wake).
        let p1 = plan(steps.get(), false);
        assert_eq!(p1, Plan::Hold { raise_ps: true });
        gpu.raise_ps().unwrap();
        steps.clear(PS_LOWERED);
        assert!(gpu.ps && !gpu.pmp && !gpu.asc);
        assert_eq!(steps.get(), MAILBOX_OFF | ASC_STOPPED | PMP_RELEASED);

        // Next deep sleep only lowers PS_GFX again, then real wake restores everything.
        assert_eq!(stop(&mut gpu, &steps), Ok(()));
        lower_ps(&mut gpu, &steps);
        gpu.real_wake = true;
        let p2 = plan(steps.take(), true);
        assert_eq!(p2, Plan::Restart { raise_ps: true, acquire_pmp: true });
        assert_eq!(complete(&mut gpu, p2), Ok(true));
        assert!(gpu.firmware_running());
        assert_eq!(
            gpu.calls,
            [
                "mailbox_off",
                "stop_asc",
                "release_pmp",
                "raise_ps",
                "raise_ps",
                "acquire_pmp",
                "warm_restart",
            ]
        );
    }

    #[test]
    fn asc_stop_failure_holds_and_retries_from_stop_asc() {
        let mut gpu = Gpu { fail_stop_asc: true, ..Gpu::running() };
        let steps = Steps::new();
        assert_eq!(stop(&mut gpu, &steps), Err(-110));
        assert_eq!(steps.get(), MAILBOX_OFF);
        assert_eq!(plan(steps.get(), false), Plan::Hold { raise_ps: false });

        gpu.fail_stop_asc = false;
        assert_eq!(stop(&mut gpu, &steps), Ok(()));
        lower_ps(&mut gpu, &steps);
        gpu.real_wake = true;
        assert_eq!(complete(&mut gpu, plan(steps.take(), true)), Ok(true));
        assert!(gpu.firmware_running());
        assert_eq!(
            gpu.calls,
            [
                "mailbox_off",
                "stop_asc",
                "stop_asc",
                "release_pmp",
                "raise_ps",
                "acquire_pmp",
                "warm_restart",
            ]
        );
    }

    #[test]
    fn no_step_reopens_without_touching_firmware() {
        let mut gpu = Gpu::running();
        assert_eq!(plan(0, false), Plan::Reopen);
        assert_eq!(complete(&mut gpu, plan(0, false)), Ok(false));
        assert!(gpu.calls.is_empty());
        assert!(gpu.firmware_running());
    }

    #[test]
    fn failed_reacquire_reports_error_without_restart() {
        let mut gpu = Gpu { fail_acquire: true, ..Gpu::running() };
        let steps = Steps::new();
        stop(&mut gpu, &steps).unwrap();
        lower_ps(&mut gpu, &steps);
        gpu.real_wake = true;
        assert_eq!(complete(&mut gpu, plan(steps.take(), true)), Err(-5));
        assert!(!gpu.calls.contains(&"warm_restart"));
        assert!(!gpu.firmware_running());
    }
}
