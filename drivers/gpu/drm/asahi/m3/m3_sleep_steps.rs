// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Step tracking for the M3 firmware-driven deep-sleep stop.
//!
//! `.suspend()` stops the GPU in order: detach the RTKit mailbox, stop the ASC, release the PMP
//! GPU power vote, lower PS_GFX. Any of these can fail after earlier ones have completed, and
//! the PM core then unwinds through `.complete()`. Each completed step is recorded here, and
//! [`complete`] undoes exactly the recorded ones, so firmware is restarted before submission
//! reopens whenever any part of the stop ran.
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

/// Runs the firmware stop, recording each step in `steps` as it completes. On an error the
/// steps already recorded stay set for [`complete`] to undo.
pub(crate) fn stop<O: StopOps>(ops: &mut O, steps: &Steps) -> Result<(), O::Error> {
    ops.mailbox_off();
    steps.mark(MAILBOX_OFF);
    ops.stop_asc()?;
    steps.mark(ASC_STOPPED);
    ops.release_pmp()?;
    steps.mark(PMP_RELEASED);
    Ok(())
}

/// What `.complete()` must undo for a set of completed steps.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Plan {
    /// Raise PS_GFX and hand it back from apple-sleep.
    pub(crate) raise_ps: bool,
    /// Take the PMP GPU power vote again.
    pub(crate) acquire_pmp: bool,
    /// Warm-restart the coprocessor and RTKit.
    pub(crate) restart: bool,
}

/// Every step stops or detaches the firmware, so any completed step needs a restart; power is
/// restored only for the steps that removed it.
pub(crate) fn plan(steps: u32) -> Plan {
    Plan {
        raise_ps: steps & PS_LOWERED != 0,
        acquire_pmp: steps & PMP_RELEASED != 0,
        restart: steps & (MAILBOX_OFF | ASC_STOPPED | PMP_RELEASED | PS_LOWERED) != 0,
    }
}

/// The resume-time undo, one call per step.
pub(crate) trait RestartOps {
    type Error;
    fn raise_ps(&mut self) -> Result<(), Self::Error>;
    fn acquire_pmp(&mut self) -> Result<(), Self::Error>;
    fn warm_restart(&mut self) -> Result<(), Self::Error>;
}

/// Undoes the steps in `plan`, in reverse order of the stop: power first, then the firmware.
/// Returns `Ok(false)` when nothing ran and the firmware was never touched.
pub(crate) fn complete<O: RestartOps>(ops: &mut O, plan: Plan) -> Result<bool, O::Error> {
    if !plan.restart {
        return Ok(false);
    }
    if plan.raise_ps {
        ops.raise_ps()?;
    }
    if plan.acquire_pmp {
        ops.acquire_pmp()?;
    }
    ops.warm_restart()?;
    Ok(true)
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A GPU model: firmware runs only with the mailbox attached, the ASC running and the PMP
    /// vote held; submission may reopen only when firmware runs.
    #[derive(Default)]
    struct Gpu {
        mailbox: bool,
        asc: bool,
        pmp: bool,
        ps: bool,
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
            self.mailbox = true;
            self.asc = true;
            Ok(())
        }
    }

    /// The `.suspend()` tail after a successful stop.
    fn lower_ps(gpu: &mut Gpu, steps: &Steps) {
        gpu.ps = false;
        steps.mark(PS_LOWERED);
    }

    #[test]
    fn pmp_release_failure_after_asc_stop_restarts_firmware() {
        let mut gpu = Gpu { fail_release: true, ..Gpu::running() };
        let steps = Steps::new();
        assert_eq!(stop(&mut gpu, &steps), Err(-5));
        assert!(!gpu.asc && !gpu.mailbox && gpu.pmp, "ASC stopped, vote still held");
        assert_eq!(steps.get(), MAILBOX_OFF | ASC_STOPPED);

        let plan = plan(steps.take());
        assert_eq!(plan, Plan { raise_ps: false, acquire_pmp: false, restart: true });
        assert_eq!(complete(&mut gpu, plan), Ok(true));
        assert!(gpu.firmware_running(), "submission must not reopen on a stopped ASC");
        assert_eq!(gpu.calls, ["mailbox_off", "stop_asc", "release_pmp", "warm_restart"]);
        assert_eq!(steps.get(), 0);
    }

    #[test]
    fn asc_stop_failure_after_mailbox_off_restarts_firmware() {
        let mut gpu = Gpu { fail_stop_asc: true, ..Gpu::running() };
        let steps = Steps::new();
        assert_eq!(stop(&mut gpu, &steps), Err(-110));
        assert_eq!(steps.get(), MAILBOX_OFF);
        assert_eq!(complete(&mut gpu, plan(steps.take())), Ok(true));
        assert!(gpu.firmware_running());
        assert!(!gpu.calls.contains(&"acquire_pmp"));
    }

    #[test]
    fn full_stop_restores_power_before_restart() {
        let mut gpu = Gpu::running();
        let steps = Steps::new();
        assert_eq!(stop(&mut gpu, &steps), Ok(()));
        lower_ps(&mut gpu, &steps);
        assert!(!gpu.firmware_running());
        let plan = plan(steps.take());
        assert_eq!(plan, Plan { raise_ps: true, acquire_pmp: true, restart: true });
        assert_eq!(complete(&mut gpu, plan), Ok(true));
        assert!(gpu.firmware_running());
        assert_eq!(&gpu.calls[3..], ["raise_ps", "acquire_pmp", "warm_restart"]);
    }

    #[test]
    fn no_step_leaves_firmware_alone() {
        let mut gpu = Gpu::running();
        assert_eq!(complete(&mut gpu, plan(0)), Ok(false));
        assert!(gpu.calls.is_empty());
        assert!(gpu.firmware_running());
    }

    #[test]
    fn failed_reacquire_reports_error_without_restart() {
        let mut gpu = Gpu { fail_acquire: true, ..Gpu::running() };
        let steps = Steps::new();
        stop(&mut gpu, &steps).unwrap();
        lower_ps(&mut gpu, &steps);
        assert_eq!(complete(&mut gpu, plan(steps.take())), Err(-5));
        assert!(!gpu.calls.contains(&"warm_restart"));
        assert!(!gpu.firmware_running());
    }
}
